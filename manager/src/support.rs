use std::fs::{self, File};
use std::io::{self, Write};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use zip::write::SimpleFileOptions;
use zip::{CompressionMethod, ZipWriter};

use crate::constants::{
    APP_NAME, APP_VERSION, CRASH_DUMP_FILE_NAME, CRASH_LOG_FILE_NAME, DLL_BF2_OPENAL, DLL_D3D9,
    DLL_D3D9_CHAIN, DLL_MEMORY, DLL_PR_OPTI, DLL_PR_QOL, INI_FILE_NAME, LOADER_LOG_FILE_NAME,
    LOG_FILE_NAME, QOL_INI_FILE_NAME, QOL_LOG_FILE_NAME, STATE_FILE_NAME,
};
use crate::detect::find_file_ci;
use crate::installer::InstallReport;
use crate::wine::check_d3d9_override;

const MAX_DUMP_BYTES: u64 = 16 * 1024 * 1024; // 16 MiB cap for minidumps

#[derive(Debug, Clone)]
pub struct ResolvedLog {
    pub path: PathBuf,
    pub from_fallback: bool,
}

#[derive(Debug, Clone)]
pub struct SupportBundleSummary {
    pub dest: PathBuf,
    pub included_files: Vec<String>,
    pub has_crash_report: bool,
}

/// Returns the fallback runtime log directory (`%LOCALAPPDATA%\PROpti\logs` on Windows).
pub fn fallback_log_dir() -> Option<PathBuf> {
    dirs::data_local_dir().map(|d| d.join("PROpti").join("logs"))
}

/// Resolves a runtime log or crash file, checking `game_dir` first and then the fallback directory.
pub fn resolve_runtime_log(game_dir: &Path, filename: &str) -> Option<ResolvedLog> {
    if let Some(p) = find_file_ci(game_dir, filename) {
        return Some(ResolvedLog {
            path: p,
            from_fallback: false,
        });
    }
    if let Some(fb_dir) = fallback_log_dir() {
        if let Some(p) = find_file_ci(&fb_dir, filename) {
            return Some(ResolvedLog {
                path: p,
                from_fallback: true,
            });
        }
    }
    None
}

/// Reads a runtime log file in full (lossy UTF-8 so non-UTF8 Windows paths/drivers never fail).
pub fn read_runtime_log(game_dir: &Path, filename: &str) -> Option<(ResolvedLog, String)> {
    let resolved = resolve_runtime_log(game_dir, filename)?;
    let bytes = fs::read(&resolved.path).ok()?;
    let text = String::from_utf8_lossy(&bytes).into_owned();
    Some((resolved, text))
}

/// Formats an I/O error with a clear Windows UAC / Administrator hint when permission is denied.
pub fn format_io_error_with_uac_hint(action: &str, path: &Path, err: &io::Error) -> String {
    let is_perm = err.kind() == io::ErrorKind::PermissionDenied || err.raw_os_error() == Some(5);
    if is_perm {
        format!(
            "{} {}: {} — Access denied. If PR:BF2 is installed under a protected folder (such as Program Files), close the game and run {} as Administrator.",
            action,
            path.display(),
            err,
            APP_NAME
        )
    } else {
        format!("{} {}: {}", action, path.display(), err)
    }
}

/// Best-effort username scrubbing for diagnostic summaries before users share them publicly.
pub fn sanitize_path_for_report(path: &Path) -> String {
    let mut s = path.display().to_string();
    for env_key in ["USERNAME", "USER"] {
        if let Ok(user) = std::env::var(env_key) {
            let trimmed = user.trim();
            if trimmed.len() >= 2 {
                s = s.replace(&format!("\\Users\\{}", trimmed), "\\Users\\<USER>");
                s = s.replace(&format!("/home/{}", trimmed), "/home/<USER>");
            }
        }
    }
    s
}

/// Exports a single self-contained `.zip` support bundle containing all runtime logs, previous-session
/// logs, crash reports/minidumps, `.ini` configs, manager state, binary SHA-256 verification table,
/// and Linux/Wine override status.
pub fn export_support_bundle(
    game_dir: &Path,
    wine_prefix: Option<&Path>,
    report: Option<&InstallReport>,
    activity_log: &[String],
    dest_zip: &Path,
) -> Result<SupportBundleSummary, String> {
    let file = File::create(dest_zip)
        .map_err(|e| format_io_error_with_uac_hint("Failed creating support bundle", dest_zip, &e))?;
    let mut zip = ZipWriter::new(file);
    let opts = SimpleFileOptions::default()
        .compression_method(CompressionMethod::Deflated)
        .compression_level(Some(6));

    let mut included = Vec::new();
    let mut has_crash_report = false;

    // 1. Collect runtime logs & crash artifacts (from game_dir or fallback dir)
    let log_candidates = [
        LOG_FILE_NAME,
        "pr_opti.prev.log",
        QOL_LOG_FILE_NAME,
        "pr_qol.prev.log",
        LOADER_LOG_FILE_NAME,
        "d3d9_loader.prev.log",
        CRASH_LOG_FILE_NAME,
        CRASH_DUMP_FILE_NAME,
    ];

    let mut log_locations = Vec::new();
    for name in log_candidates {
        if let Some(res) = resolve_runtime_log(game_dir, name) {
            if let Ok(meta) = fs::metadata(&res.path) {
                if name == CRASH_DUMP_FILE_NAME && meta.len() > MAX_DUMP_BYTES {
                    log_locations.push(format!(
                        "{}: skipped (size {} bytes exceeds {} MiB bundle cap)",
                        name,
                        meta.len(),
                        MAX_DUMP_BYTES / (1024 * 1024)
                    ));
                    continue;
                }
            }
            if let Ok(bytes) = fs::read(&res.path) {
                let arc_name = format!("logs/{}", name);
                zip.start_file(&arc_name, opts)
                    .map_err(|e| format!("ZIP error adding {}: {}", arc_name, e))?;
                zip.write_all(&bytes)
                    .map_err(|e| format!("ZIP write error on {}: {}", arc_name, e))?;
                if name == CRASH_LOG_FILE_NAME || name == CRASH_DUMP_FILE_NAME {
                    has_crash_report = true;
                }
                log_locations.push(format!(
                    "{}: included ({} bytes, source={})",
                    name,
                    bytes.len(),
                    if res.from_fallback {
                        "fallback_localappdata"
                    } else {
                        "game_dir"
                    }
                ));
                included.push(arc_name);
            }
        }
    }

    // 2. Collect config files and manager state from game_dir
    for name in [INI_FILE_NAME, QOL_INI_FILE_NAME, STATE_FILE_NAME] {
        if let Some(p) = find_file_ci(game_dir, name) {
            if let Ok(bytes) = fs::read(&p) {
                let arc_name = format!("config/{}", name);
                zip.start_file(&arc_name, opts)
                    .map_err(|e| format!("ZIP error adding {}: {}", arc_name, e))?;
                zip.write_all(&bytes)
                    .map_err(|e| format!("ZIP write error on {}: {}", arc_name, e))?;
                included.push(arc_name);
            }
        }
    }

    // 3. Generate diagnostics_summary.txt
    let now_unix = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);

    let mut summary = String::new();
    summary.push_str("=== PR Opti Support Bundle Diagnostics ===\n");
    summary.push_str(&format!("Manager:       {} v{}\n", APP_NAME, APP_VERSION));
    summary.push_str(&format!(
        "Host OS/Arch:  {} / {}\n",
        std::env::consts::OS,
        std::env::consts::ARCH
    ));
    summary.push_str(&format!("Generated UTC: unix={}\n", now_unix));
    summary.push_str(&format!(
        "Game Folder:   {}\n",
        sanitize_path_for_report(game_dir)
    ));
    if let Some(fb) = fallback_log_dir() {
        summary.push_str(&format!(
            "Fallback Logs: {}\n",
            sanitize_path_for_report(&fb)
        ));
    }

    if let Some(rep) = report {
        summary.push_str("\n--- Install Health ---\n");
        summary.push_str(&format!(
            "Target Match:  {}\n",
            rep.check
                .matched_version_label
                .as_deref()
                .unwrap_or(if rep.check.valid_dir {
                    "UNVERIFIED BINARY"
                } else {
                    "INVALID DIRECTORY"
                })
        ));
        summary.push_str(&format!("PR Opti:       {:?}\n", rep.opti_health));
        summary.push_str(&format!("PR QoL:        {:?}\n", rep.qol_health));
        summary.push_str(&format!("OpenAL Soft:   {:?}\n", rep.openal_health));
        summary.push_str(&format!("Overall:       {:?}\n", rep.health));

        summary.push_str("\n--- Binary SHA-256 Fingerprints ---\n");
        let rows: [(&str, Option<&str>); 7] = [
            ("PRBF2.exe", rep.check.prbf2_exe_sha256.as_deref()),
            ("RendDX9.dll", rep.check.renddx9_sha256.as_deref()),
            (DLL_MEMORY, rep.check.memory_dll_sha256.as_deref()),
            (DLL_BF2_OPENAL, rep.check.bf2openal_dll_sha256.as_deref()),
            (DLL_PR_OPTI, rep.check.pr_opti_dll_sha256.as_deref()),
            (DLL_PR_QOL, rep.check.pr_qol_dll_sha256.as_deref()),
            (DLL_D3D9, rep.check.d3d9_dll_sha256.as_deref()),
        ];
        for (name, hash) in rows {
            summary.push_str(&format!(
                "  {:<15} {}\n",
                name,
                hash.unwrap_or("(not present)")
            ));
        }
        summary.push_str(&format!(
            "  flags: stock_memory={} stock_openal={} openal_soft={} propti_d3d9={} {}_present={}\n",
            rep.check.is_stock_memory_dll,
            rep.check.is_stock_bf2openal_dll,
            rep.check.bf2openal_is_openal_soft,
            rep.check.d3d9_is_propti_loader,
            DLL_D3D9_CHAIN,
            rep.check.d3d9_chain_present
        ));
    }

    if let Some(pfx) = wine_prefix {
        if !pfx.as_os_str().is_empty() {
            summary.push_str("\n--- Wine / Proton Prefix ---\n");
            summary.push_str(&format!("Prefix:        {}\n", sanitize_path_for_report(pfx)));
            summary.push_str(&format!(
                "d3d9 override: {:?}\n",
                check_d3d9_override(pfx)
            ));
        }
    }

    summary.push_str("\n--- Collected Logs ---\n");
    if log_locations.is_empty() {
        summary.push_str("  (no runtime log files found yet)\n");
    } else {
        for line in &log_locations {
            summary.push_str(&format!("  {}\n", line));
        }
    }

    if !activity_log.is_empty() {
        summary.push_str("\n--- Manager Activity Log ---\n");
        for line in activity_log {
            summary.push_str(&format!("  {}\n", line));
        }
    }

    zip.start_file("diagnostics_summary.txt", opts)
        .map_err(|e| format!("ZIP error adding diagnostics_summary.txt: {}", e))?;
    zip.write_all(summary.as_bytes())
        .map_err(|e| format!("ZIP write error on diagnostics_summary.txt: {}", e))?;
    included.push("diagnostics_summary.txt".to_string());

    zip.finish()
        .map_err(|e| format!("Failed finalizing support bundle ZIP: {}", e))?;

    Ok(SupportBundleSummary {
        dest: dest_zip.to_path_buf(),
        included_files: included,
        has_crash_report,
    })
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::installer::inspect_install;

    #[test]
    fn exports_support_bundle_with_logs_and_configs() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!("pr_opti_support_test_{}", nanos));
        fs::create_dir_all(&dir).unwrap();
        fs::write(dir.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir.join("RendDX9.dll"), b"fake-rend").unwrap();
        fs::write(dir.join(LOG_FILE_NAME), b"2026-01-01 [pr_opti] loaded\n").unwrap();
        fs::write(dir.join(LOADER_LOG_FILE_NAME), b"2026-01-01 [d3d9_loader] init\n").unwrap();
        fs::write(dir.join(CRASH_LOG_FILE_NAME), b"crash report\n").unwrap();
        fs::write(dir.join(INI_FILE_NAME), b"enabled=1\n").unwrap();

        let report = inspect_install(&dir, None);
        let zip_path = dir.join("bundle.zip");
        let res = export_support_bundle(
            &dir,
            None,
            Some(&report),
            &["Installed PR Opti".to_string()],
            &zip_path,
        )
        .unwrap();

        assert!(res.has_crash_report);
        assert!(res.included_files.iter().any(|f| f == "diagnostics_summary.txt"));
        assert!(res.included_files.iter().any(|f| f == "logs/pr_opti.log"));
        assert!(res.included_files.iter().any(|f| f == "logs/d3d9_loader.log"));
        assert!(res.included_files.iter().any(|f| f == "logs/pr_opti_crash.log"));
        assert!(res.included_files.iter().any(|f| f == "config/pr_opti.ini"));

        let f = File::open(&zip_path).unwrap();
        let mut archive = zip::ZipArchive::new(f).unwrap();
        let mut summary = String::new();
        io::Read::read_to_string(&mut archive.by_name("diagnostics_summary.txt").unwrap(), &mut summary)
            .unwrap();
        assert!(summary.contains("PRBF2.exe"));
        assert!(summary.contains("Installed PR Opti"));

        let _ = fs::remove_dir_all(&dir);
    }
}
