use std::collections::BTreeMap;
use std::ffi::OsString;
use std::fs;
use std::io::{Cursor, Read};
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::Duration;

use crate::constants::{
    github_beta_manifest_url, github_latest_manifest_url, APP_NAME, APP_VERSION, MANAGED_DLLS,
    OPTIONAL_DLLS, UPDATE_CACHE_FILE_NAME,
};
use crate::hash::sha256_bytes;
use crate::installer::StagedPayload;
use crate::manifest::{ManagerBinaryInfo, ReleaseChannel, ReleaseManifest, UpdateSource};

fn http_agent() -> ureq::Agent {
    ureq::AgentBuilder::new()
        .timeout_connect(Duration::from_secs(10))
        .timeout_read(Duration::from_secs(60))
        .user_agent(&format!("{}/{}", APP_NAME, APP_VERSION))
        .build()
}

/// Upper bound for a remote release manifest body.
pub(crate) const MAX_MANIFEST_BYTES: u64 = 4 * 1024 * 1024;
/// Upper bound for a downloaded bundle / manager binary payload.
pub(crate) const MAX_PAYLOAD_BYTES: u64 = 128 * 1024 * 1024;
/// Upper bound for a single decompressed ZIP entry (one DLL).
pub(crate) const MAX_ZIP_ENTRY_BYTES: u64 = 128 * 1024 * 1024;

/// Verify `actual_hex` against the manifest-expected hash (case-insensitive).
///
/// When `require_expected` is set (remote sources) an empty or missing
/// expected hash is an error rather than a silent pass; local sources keep
/// the legacy lenient behavior.
fn verify_sha256(
    actual_hex: &str,
    expected_hex: &str,
    label: &str,
    require_expected: bool,
) -> Result<(), String> {
    let expected = expected_hex.trim();
    if expected.is_empty() {
        return if require_expected {
            Err(format!(
                "{label}: missing SHA-256 hash in manifest (refusing unverified payload)"
            ))
        } else {
            Ok(())
        };
    }
    if actual_hex.eq_ignore_ascii_case(expected) {
        Ok(())
    } else {
        Err(format!(
            "{label} SHA-256 mismatch! expected {expected}, got {actual_hex}"
        ))
    }
}

/// Read a stream to completion, failing cleanly instead of silently
/// truncating when more than `max_bytes` bytes are available.
pub(crate) fn read_to_end_capped<R: Read>(
    mut reader: R,
    max_bytes: u64,
    label: &str,
) -> Result<Vec<u8>, String> {
    let mut data = Vec::new();
    reader
        .by_ref()
        .take(max_bytes.saturating_add(1))
        .read_to_end(&mut data)
        .map_err(|e| format!("Failed reading {label}: {e}"))?;
    if data.len() as u64 > max_bytes {
        return Err(format!("{label} exceeds {max_bytes} byte limit"));
    }
    Ok(data)
}

/// Remote sources must fail closed on missing hashes; local dir/zip
/// sources keep the legacy lenient behavior.
fn source_requires_hashes(source: &UpdateSource) -> bool {
    matches!(
        source,
        UpdateSource::GitHubRepo { .. } | UpdateSource::ManifestUrl(_)
    )
}

/// Only allow `file://` payload/self-update URLs when the manifest itself came from a `file://` URL.
pub fn source_allows_file_urls(source: &UpdateSource) -> bool {
    match source {
        UpdateSource::ManifestUrl(url) => url.trim().to_ascii_lowercase().starts_with("file://"),
        _ => false,
    }
}

fn validate_download_url(url: &str, allow_file_url: bool, require_https: bool) -> Result<(), String> {
    let lower = url.trim().to_ascii_lowercase();
    if lower.starts_with("file://") {
        if allow_file_url {
            return Ok(());
        }
        return Err(format!(
            "Refusing local file:// download URL from remote manifest: {}",
            url
        ));
    }
    if lower.starts_with("https://") {
        return Ok(());
    }
    if !require_https && lower.starts_with("http://") {
        return Ok(());
    }
    Err(format!(
        "Unsupported or insecure download URL scheme (expected {}): {}",
        if require_https { "https://" } else { "https:// or http://" },
        url
    ))
}

/// Validate downloaded manager-binary bytes against the manifest hash.
/// Self-update always requires a hash: a missing/empty one is an error.
fn validate_self_update(info: &ManagerBinaryInfo, bytes: &[u8]) -> Result<(), String> {
    verify_sha256(&sha256_bytes(bytes), &info.sha256, "Manager binary", true)
}

pub fn fetch_manifest(source: &UpdateSource) -> Result<ReleaseManifest, String> {
    match source {
        UpdateSource::LocalDir(dir) => ReleaseManifest::from_local_dir(dir),
        UpdateSource::LocalZip(zip_path) => ReleaseManifest::from_local_zip(zip_path),
        UpdateSource::GitHubRepo { repo, channel } => match channel {
            ReleaseChannel::Stable => {
                let url = github_latest_manifest_url(repo);
                fetch_manifest_url(&url)
            }
            ReleaseChannel::Beta => {
                let beta_url = github_beta_manifest_url(repo);
                match fetch_manifest_url_detailed(&beta_url) {
                    Ok(m) => Ok(m),
                    Err(ManifestFetchError::NotFound(_)) => {
                        // Graceful fallback when no beta-channel pointer has been published yet.
                        let stable_url = github_latest_manifest_url(repo);
                        fetch_manifest_url(&stable_url)
                    }
                    Err(ManifestFetchError::Other(e)) => Err(e),
                }
            }
        },
        UpdateSource::ManifestUrl(url) => fetch_manifest_url(url),
    }
}

/// Write the lightweight `.pr_opti_update_cache.json` shared with `d3d9.dll`'s
/// in-game status banner so `PRBF2.exe` can skip redundant GitHub requests and
/// track the user's selected release channel.
/// Best-effort: silently ignored if `game_dir` is missing or not writable.
pub fn write_update_cache(game_dir: &Path, manifest: &ReleaseManifest, channel: ReleaseChannel) {
    if !game_dir.is_dir() {
        return;
    }
    let checked_at = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    if checked_at == 0 {
        return;
    }
    let ver = manifest.version.trim();
    let qol_ver = manifest.qol_version.trim();
    if ver.is_empty() && qol_ver.is_empty() {
        return;
    }
    let payload = serde_json::json!({
        "checked_at": checked_at,
        "channel": channel.as_str(),
        "version": ver,
        "qol_version": qol_ver,
    });
    if let Ok(text) = serde_json::to_string_pretty(&payload) {
        let _ = crate::platform::write_atomic(
            &game_dir.join(UPDATE_CACHE_FILE_NAME),
            format!("{text}\n").as_bytes(),
        );
    }
}

/// Convert a `file://` URL into a local `PathBuf`, handling both Unix (`file:///path`)
/// and Windows (`file:///C:/path` or `file://C:/path`) plus `%XX` percent-decoding.
fn file_url_to_path(url: &str) -> Result<PathBuf, String> {
    let rest = url
        .strip_prefix("file://")
        .ok_or_else(|| format!("Not a file:// URL: {}", url))?;
    let rest = rest.strip_prefix("localhost").unwrap_or(rest);
    let decoded = percent_decode(rest)?;

    // Handle Windows drive-letter URLs such as `file:///C:/Users/...` -> `C:/Users/...`.
    let bytes = decoded.as_bytes();
    if bytes.len() >= 3 && bytes[0] == b'/' && bytes[1].is_ascii_alphabetic() && bytes[2] == b':' {
        return Ok(PathBuf::from(&decoded[1..]));
    }
    Ok(PathBuf::from(decoded))
}

fn percent_decode(input: &str) -> Result<String, String> {
    let bytes = input.as_bytes();
    let mut out = Vec::with_capacity(bytes.len());
    let mut i = 0;
    while i < bytes.len() {
        if bytes[i] == b'%' && i + 2 < bytes.len() {
            let hi = (bytes[i + 1] as char).to_digit(16);
            let lo = (bytes[i + 2] as char).to_digit(16);
            if let (Some(h), Some(l)) = (hi, lo) {
                out.push(((h << 4) | l) as u8);
                i += 3;
                continue;
            }
        }
        out.push(bytes[i]);
        i += 1;
    }
    String::from_utf8(out).map_err(|e| format!("Invalid UTF-8 in file URL path: {}", e))
}

fn format_ureq_error(action: &str, url: &str, err: ureq::Error) -> String {
    match err {
        ureq::Error::Status(code, resp) => {
            let hint = match code {
                404 => " (release asset not found — check repository/URL or wait for release publishing to finish)",
                403 | 429 => " (access denied or rate limited by server)",
                500..=599 => " (remote server error — retry shortly)",
                _ => "",
            };
            format!(
                "{} ({}): HTTP {} {}{}",
                action,
                url,
                code,
                resp.status_text(),
                hint
            )
        }
        ureq::Error::Transport(t) => {
            let kind = t.kind();
            let hint = match kind {
                ureq::ErrorKind::Dns => " — DNS lookup failed (check internet connection)",
                ureq::ErrorKind::ConnectionFailed => " — could not connect to server (check internet/firewall)",
                ureq::ErrorKind::Io => " — network/timeout error (check connection and retry)",
                ureq::ErrorKind::ProxyConnect | ureq::ErrorKind::ProxyUnauthorized => {
                    " — proxy connection failed"
                }
                _ => "",
            };
            format!("{} ({}): {}{}", action, url, t, hint)
        }
    }
}

enum ManifestFetchError {
    NotFound(String),
    Other(String),
}

fn fetch_manifest_url(url: &str) -> Result<ReleaseManifest, String> {
    fetch_manifest_url_detailed(url).map_err(|e| match e {
        ManifestFetchError::NotFound(s) | ManifestFetchError::Other(s) => s,
    })
}

fn fetch_manifest_url_detailed(url: &str) -> Result<ReleaseManifest, ManifestFetchError> {
    if url.starts_with("file://") {
        let path = file_url_to_path(url).map_err(ManifestFetchError::Other)?;
        let mut file = fs::File::open(&path).map_err(|e| {
            let msg = crate::platform::format_io_error("Failed reading", &path, &e);
            if e.kind() == std::io::ErrorKind::NotFound {
                ManifestFetchError::NotFound(msg)
            } else {
                ManifestFetchError::Other(msg)
            }
        })?;
        let bytes = read_to_end_capped(&mut file, MAX_MANIFEST_BYTES, "manifest")
            .map_err(ManifestFetchError::Other)?;
        let text = String::from_utf8(bytes).map_err(|e| {
            ManifestFetchError::Other(format!("Manifest at {url} is not valid UTF-8: {e}"))
        })?;
        return serde_json::from_str(&text).map_err(|e| {
            ManifestFetchError::Other(format!("Invalid manifest JSON at {}: {}", url, e))
        });
    }

    let resp = http_agent().get(url).call().map_err(|e| {
        let is_404 = matches!(e, ureq::Error::Status(404, _));
        let msg = format_ureq_error("Failed fetching manifest", url, e);
        if is_404 {
            ManifestFetchError::NotFound(msg)
        } else {
            ManifestFetchError::Other(msg)
        }
    })?;

    let bytes = read_to_end_capped(resp.into_reader(), MAX_MANIFEST_BYTES, "manifest")
        .map_err(ManifestFetchError::Other)?;
    let text = String::from_utf8(bytes).map_err(|e| {
        ManifestFetchError::Other(format!("Failed reading manifest response: {}", e))
    })?;

    serde_json::from_str(&text).map_err(|e| {
        ManifestFetchError::Other(format!("Invalid manifest JSON from {}: {}", url, e))
    })
}

pub fn stage_payload(
    source: &UpdateSource,
    manifest: &ReleaseManifest,
) -> Result<StagedPayload, String> {
    match source {
        UpdateSource::LocalDir(dir) => {
            let mut dll_bytes = BTreeMap::new();
            let mut dll_hashes = BTreeMap::new();
            for name in MANAGED_DLLS {
                let p = dir.join(name);
                let mut f = fs::File::open(&p)
                    .map_err(|e| crate::platform::format_io_error("Failed reading", &p, &e))?;
                let data = read_to_end_capped(&mut f, MAX_ZIP_ENTRY_BYTES, name)?;
                let hash = sha256_bytes(&data);
                dll_bytes.insert(name.to_string(), data);
                dll_hashes.insert(name.to_string(), hash);
            }
            for name in OPTIONAL_DLLS {
                let p = dir.join(name);
                if p.is_file() {
                    let mut f = fs::File::open(&p)
                        .map_err(|e| crate::platform::format_io_error("Failed reading", &p, &e))?;
                    let data = read_to_end_capped(&mut f, MAX_ZIP_ENTRY_BYTES, name)?;
                    let hash = sha256_bytes(&data);
                    dll_bytes.insert(name.to_string(), data);
                    dll_hashes.insert(name.to_string(), hash);
                }
            }
            Ok(StagedPayload {
                version: manifest.version.clone(),
                qol_version: manifest.effective_qol_version().map(str::to_string),
                openal_version: manifest.effective_openal_version().map(str::to_string),
                channel: manifest.effective_channel(),
                source_desc: format!("local:{}", dir.display()),
                dll_bytes,
                dll_hashes,
            })
        }
        UpdateSource::LocalZip(zip_path) => {
            let mut file = fs::File::open(zip_path)
                .map_err(|e| crate::platform::format_io_error("Failed reading", zip_path, &e))?;
            let zip_data = read_to_end_capped(&mut file, MAX_PAYLOAD_BYTES, "local ZIP bundle")?;
            extract_and_verify_zip(
                &zip_data,
                manifest,
                format!("zip:{}", zip_path.display()),
                source_requires_hashes(source),
                MAX_ZIP_ENTRY_BYTES,
            )
        }
        UpdateSource::GitHubRepo { .. } | UpdateSource::ManifestUrl(_) => {
            let url = &manifest.runtime.url;
            if url.is_empty() {
                return Err("Manifest does not contain a runtime bundle URL".to_string());
            }
            let require_hashes = source_requires_hashes(source);
            let allow_file = source_allows_file_urls(source);
            let require_https = matches!(source, UpdateSource::GitHubRepo { .. });
            let zip_data = download_bytes(url, allow_file, require_https)?;
            verify_sha256(
                &sha256_bytes(&zip_data),
                &manifest.runtime.sha256,
                "Bundle",
                require_hashes,
            )?;
            extract_and_verify_zip(
                &zip_data,
                manifest,
                url.clone(),
                require_hashes,
                MAX_ZIP_ENTRY_BYTES,
            )
        }
    }
}

fn download_bytes(url: &str, allow_file_url: bool, require_https: bool) -> Result<Vec<u8>, String> {
    validate_download_url(url, allow_file_url, require_https)?;
    if url.trim().to_ascii_lowercase().starts_with("file://") {
        let path = file_url_to_path(url)?;
        let mut file = fs::File::open(&path)
            .map_err(|e| crate::platform::format_io_error("Failed reading", &path, &e))?;
        return read_to_end_capped(&mut file, MAX_PAYLOAD_BYTES, "downloaded payload");
    }

    let resp = http_agent()
        .get(url)
        .call()
        .map_err(|e| format_ureq_error("Download failed", url, e))?;

    read_to_end_capped(resp.into_reader(), MAX_PAYLOAD_BYTES, "downloaded payload")
}

fn extract_and_verify_zip(
    zip_data: &[u8],
    manifest: &ReleaseManifest,
    source_desc: String,
    require_hashes: bool,
    max_entry_bytes: u64,
) -> Result<StagedPayload, String> {
    let cursor = Cursor::new(zip_data);
    let mut archive =
        zip::ZipArchive::new(cursor).map_err(|e| format!("Invalid ZIP bundle: {}", e))?;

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
                let buf = read_to_end_capped(&mut entry, max_entry_bytes, name)?;
                extracted = Some(buf);
                break;
            }
        }

        let buf = extracted.ok_or_else(|| format!("Release ZIP is missing {}", name))?;
        let actual_hash = sha256_bytes(&buf);
        let expected_hash = manifest
            .runtime
            .files
            .get(name)
            .map(String::as_str)
            .unwrap_or("");
        verify_sha256(&actual_hash, expected_hash, name, require_hashes)?;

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
                let buf = read_to_end_capped(&mut entry, max_entry_bytes, name)?;
                extracted = Some(buf);
                break;
            }
        }
        if let Some(buf) = extracted {
            let actual_hash = sha256_bytes(&buf);
            let expected_hash = manifest
                .runtime
                .files
                .get(name)
                .map(String::as_str)
                .unwrap_or("");
            verify_sha256(&actual_hash, expected_hash, name, require_hashes)?;
            dll_bytes.insert(name.to_string(), buf);
            dll_hashes.insert(name.to_string(), actual_hash);
        }
    }

    Ok(StagedPayload {
        version: manifest.version.clone(),
        qol_version: manifest.effective_qol_version().map(str::to_string),
        openal_version: manifest.effective_openal_version().map(str::to_string),
        channel: manifest.effective_channel(),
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

/// Clean up leftover `.old` / `.old.<pid>` executables after a self-update.
pub fn cleanup_old_self_update() {
    if let Ok(exe) = std::env::current_exe() {
        for candidate in [append_suffix(&exe, ".old"), exe.with_extension("old")] {
            if candidate.is_file() {
                crate::platform::clear_readonly_if_needed(&candidate);
                let _ = fs::remove_file(candidate);
            }
        }
        if let (Some(parent), Some(exe_name)) = (
            exe.parent(),
            exe.file_name().and_then(|s| s.to_str()),
        ) {
            let prefix = format!("{}.old.", exe_name);
            if let Ok(entries) = fs::read_dir(parent) {
                for ent in entries.flatten() {
                    if let Some(name) = ent.file_name().to_str() {
                        if name.starts_with(&prefix) && ent.path().is_file() {
                            crate::platform::clear_readonly_if_needed(&ent.path());
                            let _ = fs::remove_file(ent.path());
                        }
                    }
                }
            }
        }
    }
}

/// Check whether the directory holding the currently running manager executable is writable.
pub fn can_self_update_in_place() -> crate::platform::DirWriteAccess {
    match std::env::current_exe() {
        Ok(exe) => match exe.parent() {
            Some(dir) => crate::platform::probe_dir_writable(dir),
            None => crate::platform::DirWriteAccess::Unavailable(
                "Cannot determine manager executable directory.".to_string(),
            ),
        },
        Err(e) => crate::platform::DirWriteAccess::Unavailable(format!(
            "Cannot locate current executable: {}",
            e
        )),
    }
}

/// Self-update the currently running manager binary from a manifest entry.
/// Returns `(updated_exe_path, version)` on success.
pub fn self_update_manager(
    info: &ManagerBinaryInfo,
    allow_file_url: bool,
) -> Result<(PathBuf, String), String> {
    let exe =
        std::env::current_exe().map_err(|e| format!("Cannot locate current executable: {}", e))?;
    if let Some(exe_dir) = exe.parent() {
        let access = crate::platform::probe_dir_writable(exe_dir);
        if let Some(msg) = access.message() {
            return Err(format!(
                "Cannot self-update {} in {}: {}",
                APP_NAME,
                exe_dir.display(),
                msg
            ));
        }
    }

    let bytes = download_bytes(&info.url, allow_file_url, false)?;
    validate_self_update(info, &bytes)?;

    let tmp = append_suffix(&exe, ".new");
    crate::platform::clear_readonly_if_needed(&tmp);
    if let Err(e) = fs::write(&tmp, &bytes) {
        let _ = fs::remove_file(&tmp);
        return Err(crate::platform::format_io_error("Failed writing", &tmp, &e));
    }

    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let perms = fs::Permissions::from_mode(0o755);
        if let Err(e) = fs::set_permissions(&tmp, perms) {
            let _ = fs::remove_file(&tmp);
            return Err(crate::platform::format_io_error(
                "Failed setting executable bit on",
                &tmp,
                &e,
            ));
        }
        if let Err(e) = fs::rename(&tmp, &exe) {
            let _ = fs::remove_file(&tmp);
            return Err(crate::platform::format_io_error(
                "Failed replacing executable",
                &exe,
                &e,
            ));
        }
    }

    #[cfg(windows)]
    {
        crate::platform::clear_readonly_if_needed(&exe);
        let primary_old = append_suffix(&exe, ".old");
        crate::platform::clear_readonly_if_needed(&primary_old);
        let _ = fs::remove_file(&primary_old);

        let staged_old = match fs::rename(&exe, &primary_old) {
            Ok(()) => primary_old,
            Err(_) => {
                // If `.old` is still locked by an exiting prior instance or AV scanner, fall back to a unique name.
                let fallback_old =
                    append_suffix(&exe, &format!(".old.{}", std::process::id()));
                crate::platform::clear_readonly_if_needed(&fallback_old);
                let _ = fs::remove_file(&fallback_old);
                if let Err(e) = fs::rename(&exe, &fallback_old) {
                    let _ = fs::remove_file(&tmp);
                    return Err(crate::platform::format_io_error(
                        "Failed staging running exe for update",
                        &exe,
                        &e,
                    ));
                }
                fallback_old
            }
        };
        if let Err(e) = fs::rename(&tmp, &exe) {
            let _ = fs::rename(&staged_old, &exe);
            let _ = fs::remove_file(&tmp);
            return Err(crate::platform::format_io_error(
                "Failed moving new manager exe into place",
                &exe,
                &e,
            ));
        }
    }

    Ok((exe, info.version.clone()))
}

/// Spawn the newly updated manager binary detached so the current process can exit cleanly.
pub fn relaunch_manager(exe: &Path, game_dir: Option<&Path>) -> Result<(), String> {
    let mut cmd = Command::new(exe);
    if let Some(dir) = game_dir {
        if !dir.as_os_str().is_empty() {
            cmd.arg("gui").arg("--path").arg(dir);
        }
    }
    cmd.spawn().map_err(|e| {
        format!(
            "Updated binary, but failed to relaunch {}: {}",
            exe.display(),
            e
        )
    })?;
    Ok(())
}

#[cfg(test)]
mod tests {
    use std::collections::BTreeMap;
    use std::io::{Cursor, Write};

    use super::*;
    use crate::constants::{DLL_BF2_OPENAL, DLL_D3D9, DLL_PR_OPTI, DLL_PR_QOL};
    use crate::manifest::RuntimeBundleInfo;

    fn test_manifest(files: BTreeMap<String, String>) -> ReleaseManifest {
        ReleaseManifest {
            schema_version: 1,
            channel: ReleaseChannel::Stable,
            version: "1.4.3".to_string(),
            qol_version: "0.5.1".to_string(),
            openal_version: String::new(),
            released_at: String::new(),
            notes: String::new(),
            compatible_targets: Vec::new(),
            runtime: RuntimeBundleInfo {
                url: "https://example.invalid/pr-opti-runtime.zip".to_string(),
                sha256: "unused-by-extract".to_string(),
                files,
            },
            manager: None,
        }
    }

    fn hashes_for(entries: &[(&str, &[u8])]) -> BTreeMap<String, String> {
        entries
            .iter()
            .map(|(name, data)| (name.to_string(), sha256_bytes(data)))
            .collect()
    }

    fn build_zip(entries: &[(&str, &[u8])]) -> Vec<u8> {
        let mut cursor = Cursor::new(Vec::new());
        {
            let mut writer = zip::ZipWriter::new(&mut cursor);
            for (name, data) in entries {
                writer
                    .start_file(*name, zip::write::SimpleFileOptions::default())
                    .expect("start zip entry");
                writer.write_all(data).expect("write zip entry");
            }
            writer.finish().expect("finish zip");
        }
        cursor.into_inner()
    }

    #[test]
    fn verify_sha256_matching_hash_passes() {
        let data = b"payload-bytes";
        let expected = sha256_bytes(data);
        assert!(verify_sha256(&expected, &expected, "Bundle", true).is_ok());
    }

    #[test]
    fn verify_sha256_is_case_insensitive() {
        let data = b"payload-bytes";
        let expected = sha256_bytes(data).to_uppercase();
        assert!(verify_sha256(&sha256_bytes(data), &expected, "Bundle", true).is_ok());
    }

    #[test]
    fn verify_sha256_mismatch_fails_with_label() {
        let err = verify_sha256(&sha256_bytes(b"a"), &sha256_bytes(b"b"), "Bundle", true)
            .expect_err("mismatched hash must fail");
        assert!(err.contains("Bundle"), "error should name the label: {err}");
        assert!(err.contains("mismatch"), "error should say mismatch: {err}");
    }

    #[test]
    fn verify_sha256_empty_expected_rejected_when_required() {
        let err = verify_sha256(&sha256_bytes(b"a"), "", "Bundle", true)
            .expect_err("empty expected hash must fail when required");
        assert!(err.contains("Bundle"), "error should name the label: {err}");
        assert!(verify_sha256(&sha256_bytes(b"a"), "  ", "Bundle", true).is_err());
    }

    #[test]
    fn verify_sha256_empty_expected_allowed_when_not_required() {
        assert!(verify_sha256(&sha256_bytes(b"a"), "", "Bundle", false).is_ok());
    }

    #[test]
    fn read_to_end_capped_exact_limit_succeeds() {
        let data = read_to_end_capped(Cursor::new(b"1234"), 4, "payload").expect("exact limit");
        assert_eq!(data, b"1234");
    }

    #[test]
    fn read_to_end_capped_over_limit_errors() {
        let err = read_to_end_capped(Cursor::new(b"12345"), 4, "payload")
            .expect_err("limit + 1 bytes must fail");
        assert!(
            err.contains("payload"),
            "error should name the label: {err}"
        );
    }

    #[test]
    fn read_to_end_capped_empty_reader_succeeds() {
        let data = read_to_end_capped(Cursor::new(b""), 4, "payload").expect("empty reader");
        assert!(data.is_empty());
    }

    #[test]
    fn source_requires_hashes_only_for_remote_sources() {
        assert!(source_requires_hashes(&UpdateSource::GitHubRepo {
            repo: "owner/repo".to_string(),
            channel: ReleaseChannel::Stable,
        }));
        assert!(source_requires_hashes(&UpdateSource::GitHubRepo {
            repo: "owner/repo".to_string(),
            channel: ReleaseChannel::Beta,
        }));
        assert!(source_requires_hashes(&UpdateSource::ManifestUrl(
            "https://example.invalid/manifest.json".to_string()
        )));
        assert!(!source_requires_hashes(&UpdateSource::LocalDir(
            PathBuf::from("/tmp/dlls")
        )));
        assert!(!source_requires_hashes(&UpdateSource::LocalZip(
            PathBuf::from("/tmp/bundle.zip")
        )));
    }

    const OPTI: &[u8] = b"opti-dll-bytes";
    const D3D9: &[u8] = b"d3d9-dll-bytes";
    const QOL: &[u8] = b"qol-dll-bytes";

    #[test]
    fn extract_valid_remote_manifest_passes() {
        let entries = [(DLL_PR_OPTI, OPTI), (DLL_D3D9, D3D9), (DLL_PR_QOL, QOL)];
        let zip = build_zip(&entries);
        let manifest = test_manifest(hashes_for(&entries));
        let payload = extract_and_verify_zip(&zip, &manifest, "test".to_string(), true, 1024)
            .expect("valid remote bundle");
        assert_eq!(payload.dll_bytes.get(DLL_PR_OPTI), Some(&OPTI.to_vec()));
        assert_eq!(payload.dll_bytes.get(DLL_PR_QOL), Some(&QOL.to_vec()));
    }

    #[test]
    fn extract_remote_missing_files_entry_fails_closed() {
        let entries = [(DLL_PR_OPTI, OPTI), (DLL_D3D9, D3D9)];
        let zip = build_zip(&entries);
        let mut files = hashes_for(&entries);
        files.remove(DLL_D3D9);
        let manifest = test_manifest(files);
        assert!(extract_and_verify_zip(&zip, &manifest, "test".to_string(), true, 1024).is_err());
    }

    #[test]
    fn extract_remote_empty_files_hash_fails_closed() {
        let entries = [(DLL_PR_OPTI, OPTI), (DLL_D3D9, D3D9)];
        let zip = build_zip(&entries);
        let mut files = hashes_for(&entries);
        files.insert(DLL_D3D9.to_string(), String::new());
        let manifest = test_manifest(files);
        assert!(extract_and_verify_zip(&zip, &manifest, "test".to_string(), true, 1024).is_err());
    }

    #[test]
    fn extract_remote_mismatched_dll_hash_fails() {
        let entries = [(DLL_PR_OPTI, OPTI), (DLL_D3D9, D3D9)];
        let zip = build_zip(&entries);
        let mut files = hashes_for(&entries);
        files.insert(DLL_D3D9.to_string(), sha256_bytes(b"tampered"));
        let manifest = test_manifest(files);
        assert!(extract_and_verify_zip(&zip, &manifest, "test".to_string(), true, 1024).is_err());
    }

    #[test]
    fn extract_remote_optional_dll_without_files_entry_fails_closed() {
        let entries = [(DLL_PR_OPTI, OPTI), (DLL_D3D9, D3D9), (DLL_BF2_OPENAL, QOL)];
        let zip = build_zip(&entries);
        let manifest = test_manifest(hashes_for(&entries[..2]));
        assert!(extract_and_verify_zip(&zip, &manifest, "test".to_string(), true, 1024).is_err());
    }

    #[test]
    fn extract_oversized_zip_entry_fails() {
        let entries = [(DLL_PR_OPTI, OPTI), (DLL_D3D9, D3D9)];
        let zip = build_zip(&entries);
        let manifest = test_manifest(hashes_for(&entries));
        let err = extract_and_verify_zip(&zip, &manifest, "test".to_string(), true, 4)
            .expect_err("entry larger than cap must fail");
        assert!(
            err.contains(DLL_PR_OPTI),
            "error should name the entry: {err}"
        );
    }

    #[test]
    fn extract_local_without_hashes_preserves_legacy_behavior() {
        let entries = [(DLL_PR_OPTI, OPTI), (DLL_D3D9, D3D9)];
        let zip = build_zip(&entries);
        let manifest = test_manifest(BTreeMap::new());
        let payload = extract_and_verify_zip(&zip, &manifest, "test".to_string(), false, 1024)
            .expect("local bundle without hashes still extracts");
        assert_eq!(payload.dll_bytes.get(DLL_PR_OPTI), Some(&OPTI.to_vec()));
    }

    #[test]
    fn extract_local_with_present_mismatched_hash_still_fails() {
        let entries = [(DLL_PR_OPTI, OPTI), (DLL_D3D9, D3D9)];
        let zip = build_zip(&entries);
        let mut files = hashes_for(&entries);
        files.insert(DLL_D3D9.to_string(), sha256_bytes(b"tampered"));
        let manifest = test_manifest(files);
        assert!(extract_and_verify_zip(&zip, &manifest, "test".to_string(), false, 1024).is_err());
    }

    #[test]
    fn validate_self_update_rejects_empty_sha256() {
        let info = ManagerBinaryInfo {
            version: "0.2.7".to_string(),
            url: "https://example.invalid/pr-opti-manager".to_string(),
            sha256: String::new(),
        };
        assert!(validate_self_update(&info, b"manager-bytes").is_err());
    }

    #[test]
    fn validate_self_update_accepts_matching_sha256() {
        let bytes = b"manager-bytes";
        let info = ManagerBinaryInfo {
            version: "0.2.7".to_string(),
            url: "https://example.invalid/pr-opti-manager".to_string(),
            sha256: sha256_bytes(bytes),
        };
        assert!(validate_self_update(&info, bytes).is_ok());
        assert!(validate_self_update(&info, b"tampered").is_err());
    }

    #[test]
    fn file_url_to_path_handles_windows_drive_and_spaces() {
        assert_eq!(
            file_url_to_path("file:///C:/Program%20Files/PR/manifest.json").unwrap(),
            PathBuf::from("C:/Program Files/PR/manifest.json")
        );
        assert_eq!(
            file_url_to_path("file:///tmp/my%20dir/manifest.json").unwrap(),
            PathBuf::from("/tmp/my dir/manifest.json")
        );
    }

    #[test]
    fn remote_manifest_rejects_file_and_insecure_schemes() {
        assert!(validate_download_url("file:///etc/passwd", false, true).is_err());
        assert!(validate_download_url("file:///etc/passwd", false, false).is_err());
        assert!(validate_download_url("file:///tmp/test.zip", true, false).is_ok());
        assert!(validate_download_url("http://example.invalid/a.zip", false, true).is_err());
        assert!(validate_download_url("http://example.invalid/a.zip", false, false).is_ok());
        assert!(validate_download_url("https://example.invalid/a.zip", false, true).is_ok());
        assert!(validate_download_url("ftp://example.invalid/a.zip", false, false).is_err());
    }

    #[test]
    fn extract_propagates_manifest_openal_version() {
        let entries = [(DLL_PR_OPTI, OPTI), (DLL_D3D9, D3D9), (DLL_BF2_OPENAL, QOL)];
        let zip = build_zip(&entries);
        let mut manifest = test_manifest(hashes_for(&entries));
        manifest.openal_version = "1.26.0".to_string();
        let payload = extract_and_verify_zip(&zip, &manifest, "test".to_string(), true, 1024)
            .expect("valid remote bundle");
        assert_eq!(payload.openal_version.as_deref(), Some("1.26.0"));
    }
}
