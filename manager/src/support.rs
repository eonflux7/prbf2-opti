use std::fs::{self, File};
use std::io::{self, Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use zip::write::SimpleFileOptions;
use zip::{CompressionMethod, ZipWriter};

use crate::constants::{
    APP_NAME, APP_VERSION, CRASH_DUMP_FILE_NAME, CRASH_LOG_FILE_NAME, CRASH_PREV_DUMP_FILE_NAME,
    CRASH_PREV_LOG_FILE_NAME, DLL_BF2_OPENAL, DLL_D3D9, DLL_D3D9_CHAIN, DLL_D3D9_DXVK, DLL_MEMORY,
    DLL_PR_OPTI, DLL_PR_QOL, DXVK_CONF_FILE_NAME, INI_FILE_NAME, LOADER_LOG_FILE_NAME,
    LOADER_LOG_PREV_FILE_NAME, LOG_FILE_NAME, LOG_PREV_FILE_NAME, QOL_INI_FILE_NAME,
    QOL_LOG_FILE_NAME, QOL_LOG_PREV_FILE_NAME, STATE_FILE_NAME,
};
use crate::detect::find_file_ci;
use crate::dxvk::{is_managed_dxvk_conf, probe_vulkan_support, VulkanSupportStatus};
use crate::installer::InstallReport;
use crate::qol_ini::PrQolConfig;
use crate::wine::check_d3d9_override;

const MAX_DUMP_BYTES: u64 = 16 * 1024 * 1024; // 16 MiB cap for minidumps
const MAX_THIRD_PARTY_LOG_BYTES: u64 = 4 * 1024 * 1024; // 4 MiB cap for PRLauncher.log / ReShade.log
const MAX_BUNDLE_LOG_BYTES: u64 = 8 * 1024 * 1024; // 8 MiB tail cap for runtime logs in support bundle
const MAX_PREVIEW_LOG_BYTES: u64 = 2 * 1024 * 1024; // 2 MiB tail cap for synchronous UI log preview

/// Read up to `max_bytes` from the tail of a text log file so huge logs never freeze the UI or bloat bundles.
fn read_text_tail_capped(path: &Path, max_bytes: u64) -> io::Result<(String, bool)> {
    let mut file = File::open(path)?;
    let len = file.metadata().map(|m| m.len()).unwrap_or(0);
    let mut truncated = false;
    if len > max_bytes {
        file.seek(SeekFrom::End(-(max_bytes as i64)))?;
        truncated = true;
    }
    let mut buf = Vec::new();
    file.take(max_bytes).read_to_end(&mut buf)?;
    let mut text = String::from_utf8_lossy(&buf).into_owned();
    if truncated {
        // Drop partial leading line after seeking into the middle of a file.
        if let Some(nl) = text.find('\n') {
            text = text[nl + 1..].to_string();
        }
        text = format!(
            "[... truncated: showing last {} KiB of {} KiB ...]\n{}",
            max_bytes / 1024,
            len / 1024,
            text
        );
    }
    Ok((text, truncated))
}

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

/// Returns the primary fallback runtime log directory (`%LOCALAPPDATA%\PROpti\logs` on Windows).
pub fn fallback_log_dir() -> Option<PathBuf> {
    dirs::data_local_dir().map(|d| d.join("PROpti").join("logs"))
}

/// Returns all fallback runtime log directories in priority order (`%LOCALAPPDATA%\PROpti\logs`, then `%TEMP%\PROpti\logs`).
pub fn fallback_log_dirs() -> Vec<PathBuf> {
    let mut out = Vec::new();
    if let Some(d) = fallback_log_dir() {
        out.push(d);
    }
    let tmp_dir = std::env::temp_dir().join("PROpti").join("logs");
    if !out.iter().any(|p| p == &tmp_dir) {
        out.push(tmp_dir);
    }
    out
}

/// Resolves a relative file path case-insensitively (e.g. `["mods", "pr", "bin", "PRLauncher.log"]`).
fn find_rel_file_ci(base: &Path, segments: &[&str]) -> Option<PathBuf> {
    let mut cur = base.to_path_buf();
    for (idx, seg) in segments.iter().enumerate() {
        let is_last = idx + 1 == segments.len();
        if is_last {
            return find_file_ci(&cur, seg);
        }
        let direct = cur.join(seg);
        if direct.is_dir() {
            cur = direct;
            continue;
        }
        let entries = fs::read_dir(&cur).ok()?;
        let found = entries.flatten().find_map(|entry| {
            let name = entry.file_name();
            let s = name.to_str()?;
            if s.eq_ignore_ascii_case(seg) && entry.path().is_dir() {
                Some(entry.path())
            } else {
                None
            }
        })?;
        cur = found;
    }
    None
}

/// Resolves a runtime log or crash file, checking `game_dir` first and then the fallback directories.
pub fn resolve_runtime_log(game_dir: &Path, filename: &str) -> Option<ResolvedLog> {
    if let Some(p) = find_file_ci(game_dir, filename) {
        return Some(ResolvedLog {
            path: p,
            from_fallback: false,
        });
    }
    for fb_dir in fallback_log_dirs() {
        if let Some(p) = find_file_ci(&fb_dir, filename) {
            return Some(ResolvedLog {
                path: p,
                from_fallback: true,
            });
        }
    }
    None
}

/// Removes current and previous crash report / minidump files from `game_dir` and fallback log dirs.
/// Returns `Ok(removed_count)` when all found crash files were removed cleanly, or `Err` with actionable
/// permission/lock details if any file could not be deleted.
pub fn clear_crash_reports(game_dir: &Path) -> Result<usize, String> {
    let mut removed = 0;
    let mut errors = Vec::new();
    let names = [
        CRASH_LOG_FILE_NAME,
        CRASH_PREV_LOG_FILE_NAME,
        CRASH_DUMP_FILE_NAME,
        CRASH_PREV_DUMP_FILE_NAME,
    ];
    let mut dirs_to_check = vec![game_dir.to_path_buf()];
    dirs_to_check.extend(fallback_log_dirs());
    for dir in dirs_to_check {
        for name in names {
            if let Some(p) = find_file_ci(&dir, name) {
                match crate::platform::remove_file_safe(&p) {
                    Ok(()) => removed += 1,
                    Err(e) => errors.push(e),
                }
            }
        }
    }
    if errors.is_empty() {
        Ok(removed)
    } else if removed > 0 {
        Err(format!(
            "Cleared {} file(s), but failed to remove others: {}",
            removed,
            errors.join("; ")
        ))
    } else {
        Err(errors.join("; "))
    }
}

/// Reads a runtime log file safely (tail-capped + lossy UTF-8 so huge or non-UTF8 logs never freeze/fail).
pub fn read_runtime_log(game_dir: &Path, filename: &str) -> Option<(ResolvedLog, String)> {
    let resolved = resolve_runtime_log(game_dir, filename)?;
    let (text, _) = read_text_tail_capped(&resolved.path, MAX_PREVIEW_LOG_BYTES).ok()?;
    Some((resolved, text))
}

/// Formats an I/O error with an OS-aware permission/UAC/lock hint.
#[allow(dead_code)]
pub fn format_io_error_with_uac_hint(action: &str, path: &Path, err: &io::Error) -> String {
    crate::platform::format_io_error(action, path, err)
}

fn replace_ascii_ci(haystack: &str, needle: &str, replacement: &str) -> String {
    if needle.is_empty() || needle.len() > haystack.len() {
        return haystack.to_string();
    }
    let h_lower = haystack.to_ascii_lowercase();
    let n_lower = needle.to_ascii_lowercase();
    if h_lower.len() != haystack.len() {
        // Fallback if any non-ASCII char changed byte length (extremely rare).
        return haystack.replace(needle, replacement);
    }
    let mut out = String::with_capacity(haystack.len());
    let mut last = 0;
    while let Some(pos) = h_lower[last..].find(&n_lower) {
        let start = last + pos;
        out.push_str(&haystack[last..start]);
        out.push_str(replacement);
        last = start + needle.len();
    }
    out.push_str(&haystack[last..]);
    out
}

/// Best-effort case-insensitive username scrubbing for text diagnostics and logs before users share them publicly.
pub fn sanitize_text_for_report(input: &str) -> String {
    let mut s = input.to_string();
    let mut candidates: Vec<String> = Vec::new();
    for env_key in ["USERNAME", "USER"] {
        if let Ok(user) = std::env::var(env_key) {
            let trimmed = user.trim().to_string();
            if trimmed.len() >= 2 && !candidates.iter().any(|c| c.eq_ignore_ascii_case(&trimmed)) {
                candidates.push(trimmed);
            }
        }
    }
    if let Some(home_name) = dirs::home_dir()
        .and_then(|p| p.file_name().map(|n| n.to_string_lossy().into_owned()))
    {
        let trimmed = home_name.trim().to_string();
        if trimmed.len() >= 2 && !candidates.iter().any(|c| c.eq_ignore_ascii_case(&trimmed)) {
            candidates.push(trimmed);
        }
    }
    for trimmed in candidates {
        s = replace_ascii_ci(&s, &format!("\\Users\\{}", trimmed), "\\Users\\<USER>");
        s = replace_ascii_ci(&s, &format!("/Users/{}", trimmed), "/Users/<USER>");
        s = replace_ascii_ci(&s, &format!("/home/{}", trimmed), "/home/<USER>");
    }
    s
}

/// Best-effort username scrubbing for diagnostic path summaries before users share them publicly.
pub fn sanitize_path_for_report(path: &Path) -> String {
    sanitize_text_for_report(&path.display().to_string())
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
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let tmp_name = format!(
        ".{}.propti.{}.{}.tmp",
        dest_zip
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or("bundle.zip"),
        std::process::id(),
        nanos
    );
    let tmp_zip = dest_zip.with_file_name(tmp_name);
    let res = export_support_bundle_inner(game_dir, wine_prefix, report, activity_log, &tmp_zip);
    match res {
        Ok(mut summary) => {
            if let Err(e) = crate::platform::replace_file_atomic(&tmp_zip, dest_zip) {
                let _ = fs::remove_file(&tmp_zip);
                return Err(e);
            }
            summary.dest = dest_zip.to_path_buf();
            Ok(summary)
        }
        Err(e) => {
            let _ = fs::remove_file(&tmp_zip);
            Err(e)
        }
    }
}

fn export_support_bundle_inner(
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
        LOG_PREV_FILE_NAME,
        QOL_LOG_FILE_NAME,
        QOL_LOG_PREV_FILE_NAME,
        LOADER_LOG_FILE_NAME,
        LOADER_LOG_PREV_FILE_NAME,
        CRASH_LOG_FILE_NAME,
        CRASH_PREV_LOG_FILE_NAME,
        CRASH_DUMP_FILE_NAME,
        CRASH_PREV_DUMP_FILE_NAME,
    ];

    let mut log_locations = Vec::new();
    for name in log_candidates {
        if let Some(res) = resolve_runtime_log(game_dir, name) {
            let is_dmp = name == CRASH_DUMP_FILE_NAME || name == CRASH_PREV_DUMP_FILE_NAME;
            if let Ok(meta) = fs::metadata(&res.path) {
                if is_dmp && meta.len() > MAX_DUMP_BYTES {
                    log_locations.push(format!(
                        "{}: skipped (size {} bytes exceeds {} MiB bundle cap)",
                        name,
                        meta.len(),
                        MAX_DUMP_BYTES / (1024 * 1024)
                    ));
                    continue;
                }
            }
            let read_result: io::Result<(Vec<u8>, bool)> = if is_dmp {
                fs::read(&res.path).map(|b| (b, false))
            } else {
                read_text_tail_capped(&res.path, MAX_BUNDLE_LOG_BYTES)
                    .map(|(text, trunc)| (sanitize_text_for_report(&text).into_bytes(), trunc))
            };
            match read_result {
                Ok((payload, truncated)) => {
                    let arc_name = format!("logs/{}", name);
                    zip.start_file(&arc_name, opts)
                        .map_err(|e| format!("ZIP error adding {}: {}", arc_name, e))?;
                    zip.write_all(&payload)
                        .map_err(|e| format!("ZIP write error on {}: {}", arc_name, e))?;
                    let payload_len = payload.len();
                    if matches!(
                        name,
                        CRASH_LOG_FILE_NAME
                            | CRASH_PREV_LOG_FILE_NAME
                            | CRASH_DUMP_FILE_NAME
                            | CRASH_PREV_DUMP_FILE_NAME
                    ) {
                        has_crash_report = true;
                    }
                    log_locations.push(format!(
                        "{}: included ({} bytes{}, source={})",
                        name,
                        payload_len,
                        if truncated { ", tail-capped" } else { "" },
                        if res.from_fallback {
                            "fallback_dir"
                        } else {
                            "game_dir"
                        }
                    ));
                    included.push(arc_name);
                }
                Err(e) => {
                    log_locations.push(format!("{}: failed to read ({})", name, e));
                }
            }
        }
    }

    // 1b. Collect PRLauncher.log from mods/pr/bin if present (diagnoses Error 1103 / hook failures)
    if let Some(launcher_log) = find_rel_file_ci(game_dir, &["mods", "pr", "bin", "PRLauncher.log"]) {
        match read_text_tail_capped(&launcher_log, MAX_THIRD_PARTY_LOG_BYTES) {
            Ok((text, truncated)) => {
                let arc_name = "logs/PRLauncher.log".to_string();
                zip.start_file(&arc_name, opts)
                    .map_err(|e| format!("ZIP error adding {}: {}", arc_name, e))?;
                let scrubbed = sanitize_text_for_report(&text);
                zip.write_all(scrubbed.as_bytes())
                    .map_err(|e| format!("ZIP write error on {}: {}", arc_name, e))?;
                log_locations.push(format!(
                    "PRLauncher.log: included ({} bytes{}, source=mods/pr/bin)",
                    scrubbed.len(),
                    if truncated { ", tail-capped" } else { "" }
                ));
                included.push(arc_name);
            }
            Err(e) => {
                log_locations.push(format!("PRLauncher.log: failed to read ({})", e));
            }
        }
    }

    // 1c. Collect ReShade.log from game_dir if present (diagnoses chained ReShade hook issues)
    if let Some(reshade_log) = find_file_ci(game_dir, "ReShade.log") {
        match read_text_tail_capped(&reshade_log, MAX_THIRD_PARTY_LOG_BYTES) {
            Ok((text, truncated)) => {
                let arc_name = "logs/ReShade.log".to_string();
                zip.start_file(&arc_name, opts)
                    .map_err(|e| format!("ZIP error adding {}: {}", arc_name, e))?;
                let scrubbed = sanitize_text_for_report(&text);
                zip.write_all(scrubbed.as_bytes())
                    .map_err(|e| format!("ZIP write error on {}: {}", arc_name, e))?;
                log_locations.push(format!(
                    "ReShade.log: included ({} bytes{}, source=game_dir)",
                    scrubbed.len(),
                    if truncated { ", tail-capped" } else { "" }
                ));
                included.push(arc_name);
            }
            Err(e) => {
                log_locations.push(format!("ReShade.log: failed to read ({})", e));
            }
        }
    }

    // 1c2. Collect PRBF2_d3d9.log (DXVK D3D9 log) from game_dir if present
    if let Some(dxvk_log) = find_file_ci(game_dir, "PRBF2_d3d9.log") {
        match read_text_tail_capped(&dxvk_log, MAX_THIRD_PARTY_LOG_BYTES) {
            Ok((text, truncated)) => {
                let arc_name = "logs/PRBF2_d3d9.log".to_string();
                zip.start_file(&arc_name, opts)
                    .map_err(|e| format!("ZIP error adding {}: {}", arc_name, e))?;
                let scrubbed = sanitize_text_for_report(&text);
                zip.write_all(scrubbed.as_bytes())
                    .map_err(|e| format!("ZIP write error on {}: {}", arc_name, e))?;
                log_locations.push(format!(
                    "PRBF2_d3d9.log: included ({} bytes{}, source=game_dir)",
                    scrubbed.len(),
                    if truncated { ", tail-capped" } else { "" }
                ));
                included.push(arc_name);
            }
            Err(e) => {
                log_locations.push(format!("PRBF2_d3d9.log: failed to read ({})", e));
            }
        }
    }

    // 1d. Collect up to 2 most-recent native PRBF2 minidumps from Documents/ProjectReality/dmp
    // (PRBF2.exe WinMain __except writes bf2_v*.dmp here even if older DLLs missed the exception).
    {
        let mut dmp_dirs: Vec<PathBuf> = Vec::new();
        if let Some(doc_dir) = dirs::document_dir() {
            let d = doc_dir.join("ProjectReality").join("dmp");
            if d.is_dir() {
                dmp_dirs.push(d);
            }
        }
        if let Some(pfx) = wine_prefix {
            let users_dir = pfx.join("drive_c").join("users");
            if let Ok(entries) = fs::read_dir(&users_dir) {
                for ent in entries.flatten() {
                    let d = ent.path().join("Documents").join("ProjectReality").join("dmp");
                    if d.is_dir() && !dmp_dirs.contains(&d) {
                        dmp_dirs.push(d);
                    }
                }
            }
        }

        let now = SystemTime::now();
        let seven_days = std::time::Duration::from_secs(7 * 24 * 3600);
        let mut candidates: Vec<(SystemTime, u64, PathBuf, String)> = Vec::new();
        for dir in dmp_dirs {
            if let Ok(entries) = fs::read_dir(&dir) {
                for ent in entries.flatten() {
                    let p = ent.path();
                    if !p.is_file() {
                        continue;
                    }
                    let Some(fname) = p.file_name().and_then(|s| s.to_str()).map(|s| s.to_string()) else {
                        continue;
                    };
                    if !fname.to_ascii_lowercase().ends_with(".dmp") {
                        continue;
                    }
                    if let Ok(meta) = ent.metadata() {
                        let mtime = meta.modified().unwrap_or(UNIX_EPOCH);
                        let is_recent = now
                            .duration_since(mtime)
                            .map(|age| age <= seven_days)
                            .unwrap_or(true);
                        if is_recent {
                            candidates.push((mtime, meta.len(), p, fname));
                        }
                    }
                }
            }
        }
        candidates.sort_by(|a, b| b.0.cmp(&a.0));
        for (_mtime, len, path, fname) in candidates.into_iter().take(2) {
            if len > MAX_DUMP_BYTES {
                log_locations.push(format!(
                    "pr_dmp/{}: skipped (size {} bytes exceeds {} MiB bundle cap)",
                    fname,
                    len,
                    MAX_DUMP_BYTES / (1024 * 1024)
                ));
                continue;
            }
            if let Ok(bytes) = fs::read(&path) {
                let arc_name = format!("logs/pr_dmp/{}", fname);
                zip.start_file(&arc_name, opts)
                    .map_err(|e| format!("ZIP error adding {}: {}", arc_name, e))?;
                zip.write_all(&bytes)
                    .map_err(|e| format!("ZIP write error on {}: {}", arc_name, e))?;
                has_crash_report = true;
                log_locations.push(format!(
                    "pr_dmp/{}: included ({} bytes, source=Documents/ProjectReality/dmp)",
                    fname,
                    bytes.len()
                ));
                included.push(arc_name);
            }
        }
    }

    // 2. Collect config files and manager state from game_dir (scrubbing usernames from text configs/state)
    for name in [INI_FILE_NAME, QOL_INI_FILE_NAME, DXVK_CONF_FILE_NAME, STATE_FILE_NAME] {
        if let Some(p) = find_file_ci(game_dir, name) {
            match fs::read(&p) {
                Ok(bytes) => {
                    let arc_name = format!("config/{}", name);
                    zip.start_file(&arc_name, opts)
                        .map_err(|e| format!("ZIP error adding {}: {}", arc_name, e))?;
                    let text = String::from_utf8_lossy(&bytes);
                    let scrubbed = sanitize_text_for_report(&text);
                    zip.write_all(scrubbed.as_bytes())
                        .map_err(|e| format!("ZIP write error on {}: {}", arc_name, e))?;
                    included.push(arc_name);
                }
                Err(e) => {
                    log_locations.push(format!("config/{}: failed to read ({})", name, e));
                }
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
    let configured_channel = crate::settings::AppPreferences::load().release_channel;
    summary.push_str(&format!(
        "Channel:       configured={}",
        configured_channel.as_str()
    ));
    if let Some(inst_ch) = report
        .and_then(|r| r.state.as_ref())
        .and_then(|s| s.channel)
    {
        summary.push_str(&format!(", installed={}", inst_ch.as_str()));
    }
    summary.push('\n');
    summary.push_str(&format!(
        "Host OS/Arch:  {} / {}\n",
        std::env::consts::OS,
        std::env::consts::ARCH
    ));
    summary.push_str(&format!(
        "Elevated:      {}\n",
        crate::platform::is_elevated()
    ));
    summary.push_str(&format!(
        "Dir Writable:  {:?}\n",
        crate::platform::probe_dir_writable(game_dir)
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
        summary.push_str(&format!("DXVK:          {:?}\n", rep.dxvk_health));
        summary.push_str(&format!("Overall:       {:?}\n", rep.health));

        summary.push_str("\n--- Binary SHA-256 Fingerprints ---\n");
        let rows: [(&str, Option<&str>); 8] = [
            ("PRBF2.exe", rep.check.prbf2_exe_sha256.as_deref()),
            ("RendDX9.dll", rep.check.renddx9_sha256.as_deref()),
            (DLL_MEMORY, rep.check.memory_dll_sha256.as_deref()),
            (DLL_BF2_OPENAL, rep.check.bf2openal_dll_sha256.as_deref()),
            (DLL_PR_OPTI, rep.check.pr_opti_dll_sha256.as_deref()),
            (DLL_PR_QOL, rep.check.pr_qol_dll_sha256.as_deref()),
            (DLL_D3D9, rep.check.d3d9_dll_sha256.as_deref()),
            (DLL_D3D9_DXVK, rep.check.d3d9_dxvk_dll_sha256.as_deref()),
        ];
        for (name, hash) in rows {
            summary.push_str(&format!(
                "  {:<15} {}\n",
                name,
                hash.unwrap_or("(not present)")
            ));
        }
        summary.push_str(&format!(
            "  flags: stock_memory={} stock_openal={} openal_soft={} propti_d3d9={} {}_present={} d3d9_chain_reshade={} d3d9_chain_dxvk={} dxvk_conf={}\n",
            rep.check.is_stock_memory_dll,
            rep.check.is_stock_bf2openal_dll,
            rep.check.bf2openal_is_openal_soft,
            rep.check.d3d9_is_propti_loader,
            DLL_D3D9_CHAIN,
            rep.check.d3d9_chain_present,
            rep.check.d3d9_chain_is_reshade,
            rep.check.d3d9_chain_is_dxvk,
            rep.check.dxvk_conf_present
        ));
    }

    // Display & Graphics Backend status (Vulkan preflight, configured backend, dxvk.conf, borderless, last runtime log lines)
    summary.push_str("\n--- Display & Graphics Backend ---\n");
    let vk_preflight = probe_vulkan_support();
    summary.push_str(&format!("Vulkan Preflight:  {}\n", vk_preflight.summary_line()));
    for adapter in &vk_preflight.adapters {
        summary.push_str(&format!(
            "Vulkan Adapter:    {} (v{}, discrete={}, integrated={}, cpu={}, has_gpl={}, has_maintenance5={})\n",
            adapter.name,
            adapter.api_version_string(),
            adapter.is_discrete,
            adapter.is_integrated,
            adapter.is_cpu,
            adapter.has_gpl,
            adapter.has_maintenance5
        ));
    }
    if let Some(rep) = report {
        let configured_backend = if matches!(vk_preflight.status, VulkanSupportStatus::LinuxNativeWine) {
            if rep.check.d3d9_dxvk_dll_sha256.is_some() {
                format!(
                    "DXVK (Wine / Proton native; Windows {} skipped at runtime)",
                    DLL_D3D9_DXVK
                )
            } else {
                "DXVK (Wine / Proton native)".to_string()
            }
        } else if rep.check.d3d9_dxvk_dll_sha256.is_some() {
            let ver = rep
                .state
                .as_ref()
                .and_then(|s| s.effective_dxvk_version())
                .unwrap_or("unmanaged");
            if rep.check.d3d9_chain_is_reshade {
                format!(
                    "DXVK ({}, v{}) — D3D9 ReShade in {} skipped at runtime",
                    DLL_D3D9_DXVK, ver, DLL_D3D9_CHAIN
                )
            } else {
                format!("DXVK ({}, v{})", DLL_D3D9_DXVK, ver)
            }
        } else if rep.check.d3d9_chain_is_dxvk {
            format!("DXVK (manual, chained via {})", DLL_D3D9_CHAIN)
        } else if rep.check.d3d9_chain_is_reshade {
            format!("D3D9 + ReShade ({})", DLL_D3D9_CHAIN)
        } else if rep.check.d3d9_chain_present {
            format!("Chained D3D9 ({})", DLL_D3D9_CHAIN)
        } else {
            "Native D3D9 (System32)".to_string()
        };
        summary.push_str(&format!("D3D9 Backend:      {}\n", configured_backend));

        let dxvk_conf_status = match find_file_ci(game_dir, DXVK_CONF_FILE_NAME) {
            Some(p) if is_managed_dxvk_conf(&p) => "present (managed by PR Opti Manager)",
            Some(_) => "present (custom user file)",
            None => "not present",
        };
        summary.push_str(&format!("dxvk.conf:         {}\n", dxvk_conf_status));
    }

    let borderless_status = match find_file_ci(game_dir, QOL_INI_FILE_NAME) {
        Some(p) => match PrQolConfig::load_from_file(&p) {
            Ok(cfg) => {
                let qol_present = report
                    .map(|r| r.check.pr_qol_dll_sha256.is_some())
                    .unwrap_or(false);
                if cfg.borderless {
                    if qol_present {
                        "Borderless Windowed (borderless = 1)".to_string()
                    } else {
                        "Borderless Windowed (borderless = 1, PR QoL DLL not installed)".to_string()
                    }
                } else {
                    "Default / PRLauncher (borderless = 0)".to_string()
                }
            }
            Err(e) => format!("unreadable {} ({})", QOL_INI_FILE_NAME, e),
        },
        None => "Default / PRLauncher (pr_qol.ini not present)".to_string(),
    };
    summary.push_str(&format!("Window Mode:       {}\n", borderless_status));

    if let Some(loader_log) = resolve_runtime_log(game_dir, LOADER_LOG_FILE_NAME)
        .or_else(|| resolve_runtime_log(game_dir, LOADER_LOG_PREV_FILE_NAME))
    {
        if let Ok((text, _)) = read_text_tail_capped(&loader_log.path, 256 * 1024) {
            if let Some(line) = text
                .lines()
                .rev()
                .find(|l| l.contains("real d3d9:") || l.contains("falling back to system"))
            {
                summary.push_str(&format!(
                    "Last Loader Log:   {}\n",
                    sanitize_text_for_report(line.trim())
                ));
            }
        }
    }
    if let Some(qol_log) = resolve_runtime_log(game_dir, QOL_LOG_FILE_NAME)
        .or_else(|| resolve_runtime_log(game_dir, QOL_LOG_PREV_FILE_NAME))
    {
        if let Ok((text, _)) = read_text_tail_capped(&qol_log.path, 256 * 1024) {
            if let Some(line) = text.lines().rev().find(|l| {
                l.contains("borderless(") || l.contains("window_borderless_stats:") || l.contains("borderless: applied")
            }) {
                summary.push_str(&format!(
                    "Last Window Log:   {}\n",
                    sanitize_text_for_report(line.trim())
                ));
            }
        }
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
            summary.push_str(&format!("  {}\n", sanitize_text_for_report(line)));
        }
    }

    let scrubbed_summary = sanitize_text_for_report(&summary);
    zip.start_file("diagnostics_summary.txt", opts)
        .map_err(|e| format!("ZIP error adding diagnostics_summary.txt: {}", e))?;
    zip.write_all(scrubbed_summary.as_bytes())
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
        let pr_bin = dir.join("mods").join("pr").join("bin");
        fs::create_dir_all(&pr_bin).unwrap();
        fs::write(pr_bin.join("PRLauncher.log"), b"PRLauncher started\n").unwrap();
        fs::write(dir.join("ReShade.log"), b"INFO | Initializing crosire's ReShade\n").unwrap();
        fs::write(dir.join("PRBF2_d3d9.log"), b"info:  DXVK v2.7.1\n").unwrap();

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
        assert!(res.included_files.iter().any(|f| f == "logs/PRLauncher.log"));
        assert!(res.included_files.iter().any(|f| f == "logs/ReShade.log"));
        assert!(res.included_files.iter().any(|f| f == "logs/PRBF2_d3d9.log"));
        assert!(res.included_files.iter().any(|f| f == "config/pr_opti.ini"));

        let f = File::open(&zip_path).unwrap();
        let mut archive = zip::ZipArchive::new(f).unwrap();
        let mut summary = String::new();
        io::Read::read_to_string(&mut archive.by_name("diagnostics_summary.txt").unwrap(), &mut summary)
            .unwrap();
        assert!(summary.contains("PRBF2.exe"));
        assert!(summary.contains("Installed PR Opti"));

        // Verify clear_crash_reports removes crash files cleanly
        assert_eq!(clear_crash_reports(&dir).unwrap(), 1);
        assert!(!dir.join(CRASH_LOG_FILE_NAME).exists());

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn sanitize_scrubs_case_insensitively() {
        let out = replace_ascii_ci(
            r"Error in C:\USERS\TestUser\PR and /home/TESTUSER/games",
            r"\Users\testuser",
            r"\Users\<USER>",
        );
        assert_eq!(out, r"Error in C:\Users\<USER>\PR and /home/TESTUSER/games");
    }

    #[test]
    fn tail_capped_reader_truncates_large_logs_cleanly() {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let path = std::env::temp_dir().join(format!("pr_opti_tail_test_{}.log", nanos));
        let mut content = String::new();
        for i in 0..200 {
            content.push_str(&format!("line {:04} payload data\n", i));
        }
        fs::write(&path, &content).unwrap();

        let (tail, truncated) = read_text_tail_capped(&path, 256).unwrap();
        assert!(truncated);
        assert!(tail.starts_with("[... truncated:"));
        assert!(tail.contains("line 0199 payload data"));
        assert!(!tail.contains("line 0000 payload data"));

        let _ = fs::remove_file(&path);
    }
}
