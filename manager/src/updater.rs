use std::collections::BTreeMap;
use std::ffi::OsString;
use std::fs;
use std::io::{Cursor, Read};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::Duration;

use crate::constants::{
    github_latest_manifest_url, APP_NAME, APP_VERSION, MANAGED_DLLS, OPTIONAL_DLLS,
};
use crate::hash::sha256_bytes;
use crate::installer::StagedPayload;
use crate::manifest::{ManagerBinaryInfo, ReleaseManifest, UpdateSource};

fn http_agent() -> ureq::Agent {
    ureq::AgentBuilder::new()
        .timeout_connect(Duration::from_secs(10))
        .timeout_read(Duration::from_secs(60))
        .user_agent(&format!("{}/{}", APP_NAME, APP_VERSION))
        .build()
}

pub fn fetch_manifest(source: &UpdateSource) -> Result<ReleaseManifest, String> {
    match source {
        UpdateSource::LocalDir(dir) => ReleaseManifest::from_local_dir(dir),
        UpdateSource::LocalZip(zip_path) => ReleaseManifest::from_local_zip(zip_path),
        UpdateSource::GitHubRepo(repo) => {
            let url = github_latest_manifest_url(repo);
            fetch_manifest_url(&url)
        }
        UpdateSource::ManifestUrl(url) => fetch_manifest_url(url),
    }
}

fn fetch_manifest_url(url: &str) -> Result<ReleaseManifest, String> {
    if let Some(path_str) = url.strip_prefix("file://") {
        let text = fs::read_to_string(path_str)
            .map_err(|e| format!("Failed reading {}: {}", path_str, e))?;
        return serde_json::from_str(&text)
            .map_err(|e| format!("Invalid manifest JSON at {}: {}", url, e));
    }

    let resp = http_agent()
        .get(url)
        .call()
        .map_err(|e| format!("Failed fetching manifest from {}: {}", url, e))?;

    let text = resp
        .into_string()
        .map_err(|e| format!("Failed reading manifest response: {}", e))?;

    serde_json::from_str(&text)
        .map_err(|e| format!("Invalid manifest JSON from {}: {}", url, e))
}

pub fn stage_payload(source: &UpdateSource, manifest: &ReleaseManifest) -> Result<StagedPayload, String> {
    match source {
        UpdateSource::LocalDir(dir) => {
            let mut dll_bytes = BTreeMap::new();
            let mut dll_hashes = BTreeMap::new();
            for name in MANAGED_DLLS {
                let p = dir.join(name);
                let data = fs::read(&p)
                    .map_err(|e| format!("Failed reading {}: {}", p.display(), e))?;
                let hash = sha256_bytes(&data);
                dll_bytes.insert(name.to_string(), data);
                dll_hashes.insert(name.to_string(), hash);
            }
            for name in OPTIONAL_DLLS {
                let p = dir.join(name);
                if p.is_file() {
                    let data = fs::read(&p)
                        .map_err(|e| format!("Failed reading {}: {}", p.display(), e))?;
                    let hash = sha256_bytes(&data);
                    dll_bytes.insert(name.to_string(), data);
                    dll_hashes.insert(name.to_string(), hash);
                }
            }
            Ok(StagedPayload {
                version: manifest.version.clone(),
                qol_version: manifest.effective_qol_version().map(str::to_string),
                source_desc: format!("local:{}", dir.display()),
                dll_bytes,
                dll_hashes,
            })
        }
        UpdateSource::LocalZip(zip_path) => {
            let zip_data = fs::read(zip_path)
                .map_err(|e| format!("Failed reading {}: {}", zip_path.display(), e))?;
            extract_and_verify_zip(
                &zip_data,
                manifest,
                format!("zip:{}", zip_path.display()),
            )
        }
        UpdateSource::GitHubRepo(_) | UpdateSource::ManifestUrl(_) => {
            let url = &manifest.runtime.url;
            if url.is_empty() {
                return Err("Manifest does not contain a runtime bundle URL".to_string());
            }
            let zip_data = download_bytes(url)?;
            if !manifest.runtime.sha256.is_empty() {
                let actual = sha256_bytes(&zip_data);
                if !actual.eq_ignore_ascii_case(&manifest.runtime.sha256) {
                    return Err(format!(
                        "Bundle SHA-256 mismatch! expected {}, got {}",
                        manifest.runtime.sha256, actual
                    ));
                }
            }
            extract_and_verify_zip(&zip_data, manifest, url.clone())
        }
    }
}

fn download_bytes(url: &str) -> Result<Vec<u8>, String> {
    if let Some(path_str) = url.strip_prefix("file://") {
        return fs::read(path_str).map_err(|e| format!("Failed reading {}: {}", path_str, e));
    }

    let resp = http_agent()
        .get(url)
        .call()
        .map_err(|e| format!("Download failed ({}): {}", url, e))?;

    let mut data = Vec::new();
    resp.into_reader()
        .take(128 * 1024 * 1024) // 128 MB safety cap
        .read_to_end(&mut data)
        .map_err(|e| format!("Failed reading download stream: {}", e))?;
    Ok(data)
}

fn extract_and_verify_zip(
    zip_data: &[u8],
    manifest: &ReleaseManifest,
    source_desc: String,
) -> Result<StagedPayload, String> {
    let cursor = Cursor::new(zip_data);
    let mut archive = zip::ZipArchive::new(cursor)
        .map_err(|e| format!("Invalid ZIP bundle: {}", e))?;

    let mut dll_bytes = BTreeMap::new();
    let mut dll_hashes = BTreeMap::new();

    for name in MANAGED_DLLS {
        let mut extracted = None;
        for i in 0..archive.len() {
            let mut entry = archive
                .by_index(i)
                .map_err(|e| format!("ZIP entry error: {}", e))?;
            let entry_name = Path::new(entry.name())
                .file_name()
                .and_then(|s| s.to_str())
                .unwrap_or("");
            if entry_name.eq_ignore_ascii_case(name) {
                let mut buf = Vec::new();
                entry
                    .read_to_end(&mut buf)
                    .map_err(|e| format!("Failed extracting {}: {}", name, e))?;
                extracted = Some(buf);
                break;
            }
        }

        let buf = extracted.ok_or_else(|| format!("Release ZIP is missing {}", name))?;
        let actual_hash = sha256_bytes(&buf);
        if let Some(expected_hash) = manifest.runtime.files.get(name) {
            if !expected_hash.is_empty() && !actual_hash.eq_ignore_ascii_case(expected_hash) {
                return Err(format!(
                    "{} SHA-256 mismatch! expected {}, got {}",
                    name, expected_hash, actual_hash
                ));
            }
        }

        dll_bytes.insert(name.to_string(), buf);
        dll_hashes.insert(name.to_string(), actual_hash);
    }

    for name in OPTIONAL_DLLS {
        let mut extracted = None;
        for i in 0..archive.len() {
            let mut entry = archive
                .by_index(i)
                .map_err(|e| format!("ZIP entry error: {}", e))?;
            let entry_name = Path::new(entry.name())
                .file_name()
                .and_then(|s| s.to_str())
                .unwrap_or("");
            if entry_name.eq_ignore_ascii_case(name) {
                let mut buf = Vec::new();
                entry
                    .read_to_end(&mut buf)
                    .map_err(|e| format!("Failed extracting {}: {}", name, e))?;
                extracted = Some(buf);
                break;
            }
        }
        if let Some(buf) = extracted {
            let actual_hash = sha256_bytes(&buf);
            if let Some(expected_hash) = manifest.runtime.files.get(name) {
                if !expected_hash.is_empty() && !actual_hash.eq_ignore_ascii_case(expected_hash) {
                    return Err(format!(
                        "{} SHA-256 mismatch! expected {}, got {}",
                        name, expected_hash, actual_hash
                    ));
                }
            }
            dll_bytes.insert(name.to_string(), buf);
            dll_hashes.insert(name.to_string(), actual_hash);
        }
    }

    Ok(StagedPayload {
        version: manifest.version.clone(),
        qol_version: manifest.effective_qol_version().map(str::to_string),
        source_desc,
        dll_bytes,
        dll_hashes,
    })
}

fn append_suffix(path: &Path, suffix: &str) -> PathBuf {
    let mut os: OsString = path.as_os_str().to_os_string();
    os.push(suffix);
    PathBuf::from(os)
}

/// Clean up leftover `.old` executable after a self-update.
pub fn cleanup_old_self_update() {
    if let Ok(exe) = std::env::current_exe() {
        for candidate in [append_suffix(&exe, ".old"), exe.with_extension("old")] {
            if candidate.is_file() {
                let _ = fs::remove_file(candidate);
            }
        }
    }
}

/// Self-update the currently running manager binary from a manifest entry.
/// Returns `(updated_exe_path, version)` on success.
pub fn self_update_manager(info: &ManagerBinaryInfo) -> Result<(PathBuf, String), String> {
    let exe = std::env::current_exe()
        .map_err(|e| format!("Cannot locate current executable: {}", e))?;
    let bytes = download_bytes(&info.url)?;
    if !info.sha256.is_empty() {
        let actual = sha256_bytes(&bytes);
        if !actual.eq_ignore_ascii_case(&info.sha256) {
            return Err(format!(
                "Manager binary SHA-256 mismatch! expected {}, got {}",
                info.sha256, actual
            ));
        }
    }

    let tmp = append_suffix(&exe, ".new");
    fs::write(&tmp, &bytes).map_err(|e| format!("Failed writing {}: {}", tmp.display(), e))?;

    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let perms = fs::Permissions::from_mode(0o755);
        fs::set_permissions(&tmp, perms)
            .map_err(|e| format!("Failed setting executable bit: {}", e))?;
        fs::rename(&tmp, &exe)
            .map_err(|e| format!("Failed replacing executable: {}", e))?;
    }

    #[cfg(windows)]
    {
        let old = append_suffix(&exe, ".old");
        let _ = fs::remove_file(&old);
        fs::rename(&exe, &old)
            .map_err(|e| format!("Failed staging running exe for update: {}", e))?;
        if let Err(e) = fs::rename(&tmp, &exe) {
            let _ = fs::rename(&old, &exe);
            return Err(format!("Failed moving new manager exe into place: {}", e));
        }
    }

    Ok((exe, info.version.clone()))
}

/// Spawn the newly updated manager binary detached so the current process can exit cleanly.
pub fn relaunch_manager(exe: &Path) -> Result<(), String> {
    Command::new(exe)
        .spawn()
        .map_err(|e| format!("Updated binary, but failed to relaunch {}: {}", exe.display(), e))?;
    Ok(())
}
