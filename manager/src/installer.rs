use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use crate::config_ini::PrOptiConfig;
use crate::constants::{
    BACKUP_DIR_NAME, DLL_D3D9, DLL_D3D9_CHAIN, DLL_MEMORY, DLL_PR_OPTI, DLL_PR_QOL, INI_FILE_NAME,
    KNOWN_GAME_VERSIONS, LOG_FILE_NAME, MANAGED_DLLS, MEMORY_BACKUP_NAME, OPTIONAL_DLLS,
    QOL_INI_FILE_NAME, QOL_LOG_FILE_NAME, STATE_FILE_NAME,
};
use crate::qol_ini::PrQolConfig;
use crate::detect::{
    find_file_ci, inspect_game_dir, is_prbf2_running, is_propti_d3d9_loader_file, GameBinaryCheck,
};
use crate::hash::sha256_file;
use crate::manifest::{compare_versions, ReleaseManifest};

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct InstalledState {
    pub schema_version: u32,
    pub version: String,
    pub installed_at_unix: u64,
    pub source_desc: String,
    /// SHA-256 of each managed DLL we installed (`pr_opti.dll`, `Memory.dll`, `d3d9.dll`).
    pub installed_hashes: BTreeMap<String, String>,
    /// Original stock `Memory.dll` SHA-256 stored in `.pr_opti_backup/Memory.dll.stock`.
    pub memory_backup_sha256: Option<String>,
    /// True if we renamed a pre-existing third-party `d3d9.dll` to `d3d9_chain.dll`.
    pub chained_existing_d3d9: bool,
    pub chained_d3d9_sha256: Option<String>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum InstallHealth {
    InvalidDirectory,
    NotInstalled,
    InstalledUpToDate { version: String },
    UpdateAvailable { installed: String, available: String },
    ModifiedExternally { version: String, details: String },
    UnmanagedFilesPresent { details: String },
}

#[derive(Debug, Clone)]
pub struct InstallReport {
    pub check: GameBinaryCheck,
    pub state: Option<InstalledState>,
    pub health: InstallHealth,
}

#[derive(Debug, Clone)]
pub struct StagedPayload {
    pub version: String,
    pub source_desc: String,
    pub dll_bytes: BTreeMap<String, Vec<u8>>,
    pub dll_hashes: BTreeMap<String, String>,
}

pub fn load_state(game_dir: &Path) -> Option<InstalledState> {
    let p = game_dir.join(STATE_FILE_NAME);
    let text = fs::read_to_string(p).ok()?;
    serde_json::from_str(&text).ok()
}

pub fn save_state(game_dir: &Path, state: &InstalledState) -> Result<(), String> {
    let p = game_dir.join(STATE_FILE_NAME);
    let tmp = game_dir.join(format!("{}.tmp", STATE_FILE_NAME));
    let json = serde_json::to_string_pretty(state)
        .map_err(|e| format!("Failed to serialize state: {}", e))?;
    fs::write(&tmp, json).map_err(|e| format!("Failed to write {}: {}", tmp.display(), e))?;
    fs::rename(&tmp, &p).map_err(|e| format!("Failed to save {}: {}", p.display(), e))?;
    Ok(())
}

pub fn inspect_install(game_dir: &Path, latest_manifest: Option<&ReleaseManifest>) -> InstallReport {
    let extra_targets = latest_manifest
        .map(|m| m.compatible_targets.as_slice())
        .unwrap_or(&[]);
    let check = inspect_game_dir(game_dir, extra_targets);
    if !check.valid_dir {
        return InstallReport {
            check,
            state: None,
            health: InstallHealth::InvalidDirectory,
        };
    }

    let state = load_state(game_dir);

    let health = match &state {
        None => {
            if check.pr_opti_dll_sha256.is_some() {
                InstallHealth::UnmanagedFilesPresent {
                    details: "pr_opti.dll is present without manager state (manual install). Click Install/Repair to bring under management.".to_string(),
                }
            } else {
                InstallHealth::NotInstalled
            }
        }
        Some(st) => {
            let mut drift = Vec::new();
            for name in MANAGED_DLLS.iter().chain(OPTIONAL_DLLS.iter()).copied() {
                let current_hash = match name {
                    DLL_PR_OPTI => check.pr_opti_dll_sha256.as_deref(),
                    DLL_PR_QOL => check.pr_qol_dll_sha256.as_deref(),
                    DLL_MEMORY => check.memory_dll_sha256.as_deref(),
                    DLL_D3D9 => check.d3d9_dll_sha256.as_deref(),
                    _ => None,
                };
                let expected = st.installed_hashes.get(name).map(String::as_str);
                match (current_hash, expected) {
                    (None, Some(_)) => drift.push(format!("{} is missing", name)),
                    (Some(cur), Some(exp)) if !cur.eq_ignore_ascii_case(exp) => {
                        drift.push(format!("{} was modified externally", name));
                    }
                    _ => {}
                }
            }

            if !drift.is_empty() {
                InstallHealth::ModifiedExternally {
                    version: st.version.clone(),
                    details: drift.join("; "),
                }
            } else if let Some(m) = latest_manifest {
                // Compare semver; for local builds (0.0.0-*), compare actual DLL hashes!
                let hashes_differ = MANAGED_DLLS
                    .iter()
                    .chain(OPTIONAL_DLLS.iter())
                    .any(|name| {
                        match (
                            m.runtime.files.get(*name).map(String::as_str),
                            st.installed_hashes.get(*name).map(String::as_str),
                        ) {
                            (Some(avail), Some(inst)) => !avail.eq_ignore_ascii_case(inst),
                            (Some(_), None) => true,
                            _ => false,
                        }
                    });

                let version_newer =
                    compare_versions(&m.version, &st.version) == std::cmp::Ordering::Greater;

                if version_newer || hashes_differ {
                    InstallHealth::UpdateAvailable {
                        installed: st.version.clone(),
                        available: m.version.clone(),
                    }
                } else {
                    InstallHealth::InstalledUpToDate {
                        version: st.version.clone(),
                    }
                }
            } else {
                InstallHealth::InstalledUpToDate {
                    version: st.version.clone(),
                }
            }
        }
    };

    InstallReport {
        check,
        state,
        health,
    }
}

pub fn install_payload(
    game_dir: &Path,
    payload: &StagedPayload,
    manifest_targets: &[crate::manifest::CompatibleTarget],
    allow_unverified_game: bool,
) -> Result<Vec<String>, String> {
    let mut log = Vec::new();
    let check = inspect_game_dir(game_dir, manifest_targets);
    if !check.valid_dir {
        return Err(format!(
            "{} does not contain PRBF2.exe and RendDX9.dll",
            game_dir.display()
        ));
    }
    if !check.is_compatible() && !allow_unverified_game {
        return Err(
            "Unverified PRBF2.exe / RendDX9.dll binary version. Enable 'Allow unverified PR binary' in Diagnostics if you know this build is compatible."
                .to_string(),
        );
    }
    if is_prbf2_running(game_dir) {
        return Err("PRBF2.exe appears to be running. Close the game before installing or updating.".to_string());
    }

    for name in MANAGED_DLLS {
        if !payload.dll_bytes.contains_key(name) {
            return Err(format!("Staged payload is missing {}", name));
        }
    }

    let prev_state = load_state(game_dir);
    let backup_dir = game_dir.join(BACKUP_DIR_NAME);
    fs::create_dir_all(&backup_dir)
        .map_err(|e| format!("Failed to create {}: {}", backup_dir.display(), e))?;

    // 1. Safely back up stock Memory.dll (never overwrite an existing valid stock backup,
    //    and never back up an older manual build of our own Memory.dll as stock).
    let mem_backup_path = backup_dir.join(MEMORY_BACKUP_NAME);
    let mut memory_backup_sha256 = prev_state
        .as_ref()
        .and_then(|s| s.memory_backup_sha256.clone());

    let is_known_stock_hash = |h: &str| {
        KNOWN_GAME_VERSIONS
            .iter()
            .any(|v| v.stock_memory_dll_sha256.eq_ignore_ascii_case(h))
    };

    if !mem_backup_path.is_file() {
        let mut backed_up = false;

        // If adopting an existing manual install where user already saved Memory.dll.bak/orig, prefer that verified stock backup!
        if !check.is_stock_memory_dll {
            for manual_bak in ["Memory.dll.bak", "Memory.dll.orig", "Memory.dll.stock", "Memory.dll.vanilla"] {
                if let Some(bak_path) = find_file_ci(game_dir, manual_bak) {
                    if let Ok(bak_hash) = sha256_file(&bak_path) {
                        if is_known_stock_hash(&bak_hash) {
                            fs::copy(&bak_path, &mem_backup_path).map_err(|e| {
                                format!(
                                    "Failed copying manual stock backup {} to {}: {}",
                                    bak_path.display(),
                                    mem_backup_path.display(),
                                    e
                                )
                            })?;
                            memory_backup_sha256 = Some(bak_hash);
                            backed_up = true;
                            log.push(format!(
                                "Adopted verified stock backup {} -> {}/{}",
                                manual_bak, BACKUP_DIR_NAME, MEMORY_BACKUP_NAME
                            ));
                            break;
                        }
                    }
                }
            }
        }

        if !backed_up {
            if let Some(current_mem_path) = find_file_ci(game_dir, DLL_MEMORY) {
                let cur_hash = sha256_file(&current_mem_path)
                    .map_err(|e| format!("Failed hashing {}: {}", current_mem_path.display(), e))?;
                let already_ours = prev_state
                    .as_ref()
                    .and_then(|s| s.installed_hashes.get(DLL_MEMORY))
                    .is_some_and(|h| h.eq_ignore_ascii_case(&cur_hash))
                    || payload
                        .dll_hashes
                        .get(DLL_MEMORY)
                        .is_some_and(|h| h.eq_ignore_ascii_case(&cur_hash));
                let manual_opti_already_present =
                    prev_state.is_none() && check.pr_opti_dll_sha256.is_some() && !is_known_stock_hash(&cur_hash);

                if !already_ours && !manual_opti_already_present {
                    fs::copy(&current_mem_path, &mem_backup_path).map_err(|e| {
                        format!(
                            "Failed to back up {} to {}: {}",
                            current_mem_path.display(),
                            mem_backup_path.display(),
                            e
                        )
                    })?;
                    memory_backup_sha256 = Some(cur_hash);
                    log.push(format!(
                        "Backed up original Memory.dll -> {}/{}",
                        BACKUP_DIR_NAME, MEMORY_BACKUP_NAME
                    ));
                } else if manual_opti_already_present {
                    log.push(
                        "Warning: adopting manual install without a verified stock Memory.dll backup (existing Memory.dll was not overwritten into backup)."
                            .to_string(),
                    );
                }
            }
        }
    } else if memory_backup_sha256.is_none() {
        memory_backup_sha256 = sha256_file(&mem_backup_path).ok();
    }

    // 2. Handle pre-existing third-party d3d9.dll (e.g., DXVK / ReShade) via d3d9_chain.dll.
    //    Never chain an older build of our own PR Opti d3d9.dll loader to itself!
    let mut chained_existing_d3d9 = prev_state
        .as_ref()
        .map(|s| s.chained_existing_d3d9)
        .unwrap_or(false);
    let mut chained_d3d9_sha256 = prev_state
        .as_ref()
        .and_then(|s| s.chained_d3d9_sha256.clone());

    if let Some(existing_d3d9_path) = find_file_ci(game_dir, DLL_D3D9) {
        let cur_hash = sha256_file(&existing_d3d9_path)
            .map_err(|e| format!("Failed hashing existing d3d9.dll: {}", e))?;
        let is_ours = prev_state
            .as_ref()
            .and_then(|s| s.installed_hashes.get(DLL_D3D9))
            .is_some_and(|h| h.eq_ignore_ascii_case(&cur_hash))
            || payload
                .dll_hashes
                .get(DLL_D3D9)
                .is_some_and(|h| h.eq_ignore_ascii_case(&cur_hash))
            || is_propti_d3d9_loader_file(&existing_d3d9_path);

        if !is_ours {
            let chain_path = game_dir.join(DLL_D3D9_CHAIN);
            if chain_path.is_file() {
                return Err(format!(
                    "Found third-party d3d9.dll, but {} already exists. Please resolve manually before installing.",
                    DLL_D3D9_CHAIN
                ));
            }
            fs::rename(&existing_d3d9_path, &chain_path).map_err(|e| {
                format!(
                    "Failed to chain existing d3d9.dll to {}: {}",
                    DLL_D3D9_CHAIN, e
                )
            })?;
            chained_existing_d3d9 = true;
            chained_d3d9_sha256 = Some(cur_hash);
            log.push(format!(
                "Detected existing third-party d3d9.dll -> chained as {}",
                DLL_D3D9_CHAIN
            ));
        } else if prev_state.is_none() {
            log.push("Detected existing PR Opti d3d9.dll loader -> replacing cleanly (not chaining)".to_string());
        }
    }

    // 3. Atomically write all managed DLLs (+ optional pr_qol.dll if present in payload).
    for name in MANAGED_DLLS {
        let bytes = payload.dll_bytes.get(name).unwrap();
        let target = game_dir.join(name);
        write_atomic(&target, bytes)?;
        log.push(format!("Installed {} ({} bytes)", name, bytes.len()));
    }
    for name in OPTIONAL_DLLS {
        if let Some(bytes) = payload.dll_bytes.get(name) {
            let target = game_dir.join(name);
            write_atomic(&target, bytes)?;
            log.push(format!("Installed {} ({} bytes)", name, bytes.len()));
        }
    }

    // 4. Create default pr_opti.ini (and pr_qol.ini if pr_qol.dll was installed) only if missing.
    let ini_path = game_dir.join(INI_FILE_NAME);
    if !ini_path.is_file() {
        PrOptiConfig::recommended().save_to_file(&ini_path)?;
        log.push(format!("Created default {}", INI_FILE_NAME));
    } else {
        log.push(format!("Preserved existing {}", INI_FILE_NAME));
    }
    if payload.dll_bytes.contains_key(DLL_PR_QOL) {
        let qol_ini_path = game_dir.join(QOL_INI_FILE_NAME);
        if !qol_ini_path.is_file() {
            PrQolConfig::recommended().save_to_file(&qol_ini_path)?;
            log.push(format!("Created default {}", QOL_INI_FILE_NAME));
        } else {
            log.push(format!("Preserved existing {}", QOL_INI_FILE_NAME));
        }
    }

    // 5. Persist manager state.
    let now_unix = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let new_state = InstalledState {
        schema_version: 1,
        version: payload.version.clone(),
        installed_at_unix: now_unix,
        source_desc: payload.source_desc.clone(),
        installed_hashes: payload.dll_hashes.clone(),
        memory_backup_sha256,
        chained_existing_d3d9,
        chained_d3d9_sha256,
    };
    save_state(game_dir, &new_state)?;
    log.push(format!("Install complete: v{}", payload.version));

    Ok(log)
}

pub fn uninstall_runtime(game_dir: &Path, purge_config_and_log: bool) -> Result<Vec<String>, String> {
    if !game_dir.is_dir() {
        return Err(format!("Directory does not exist: {}", game_dir.display()));
    }
    if is_prbf2_running(game_dir) {
        return Err("PRBF2.exe appears to be running. Close the game before uninstalling.".to_string());
    }

    let mut log = Vec::new();
    let state = load_state(game_dir);

    // 1. Remove pr_opti.dll and optional pr_qol.dll
    for dll_name in [DLL_PR_OPTI, DLL_PR_QOL] {
        if let Some(p) = find_file_ci(game_dir, dll_name) {
            fs::remove_file(&p).map_err(|e| format!("Failed removing {}: {}", p.display(), e))?;
            log.push(format!("Removed {}", dll_name));
        }
    }

    // 2. Remove our d3d9.dll and restore chained d3d9_chain.dll if present.
    if let Some(d3d9_path) = find_file_ci(game_dir, DLL_D3D9) {
        let should_remove = match &state {
            Some(st) => {
                let cur = sha256_file(&d3d9_path).ok();
                st.installed_hashes
                    .get(DLL_D3D9)
                    .zip(cur.as_deref())
                    .is_some_and(|(exp, c)| exp.eq_ignore_ascii_case(c))
            }
            None => true,
        };
        if should_remove {
            fs::remove_file(&d3d9_path)
                .map_err(|e| format!("Failed removing {}: {}", d3d9_path.display(), e))?;
            log.push(format!("Removed {}", DLL_D3D9));
        } else {
            log.push("Kept d3d9.dll (does not match managed loader hash)".to_string());
        }
    }

    if state.as_ref().is_some_and(|s| s.chained_existing_d3d9) {
        if let Some(chain_path) = find_file_ci(game_dir, DLL_D3D9_CHAIN) {
            let target = game_dir.join(DLL_D3D9);
            if !target.exists() {
                fs::rename(&chain_path, &target)
                    .map_err(|e| format!("Failed restoring {}: {}", DLL_D3D9_CHAIN, e))?;
                log.push(format!("Restored {} -> {}", DLL_D3D9_CHAIN, DLL_D3D9));
            }
        }
    }

    // 3. Restore original stock Memory.dll from backup.
    let backup_dir = game_dir.join(BACKUP_DIR_NAME);
    let mem_backup_path = backup_dir.join(MEMORY_BACKUP_NAME);
    if mem_backup_path.is_file() {
        if let Some(expected_hash) = state.as_ref().and_then(|s| s.memory_backup_sha256.as_deref()) {
            let actual = sha256_file(&mem_backup_path)
                .map_err(|e| format!("Failed hashing backup Memory.dll: {}", e))?;
            if !actual.eq_ignore_ascii_case(expected_hash) {
                return Err(
                    "Backup Memory.dll checksum mismatch; refusing to overwrite Memory.dll."
                        .to_string(),
                );
            }
        }
        let target_mem = game_dir.join(DLL_MEMORY);
        let bytes = fs::read(&mem_backup_path)
            .map_err(|e| format!("Failed reading backup Memory.dll: {}", e))?;
        write_atomic(&target_mem, &bytes)?;
        let _ = fs::remove_file(&mem_backup_path);
        let _ = fs::remove_dir(&backup_dir);
        log.push("Restored stock Memory.dll from backup".to_string());
    } else {
        log.push("Warning: no stock Memory.dll backup found; left Memory.dll untouched".to_string());
    }

    // 4. Optional purge of pr_opti.ini/log and pr_qol.ini/log.
    if purge_config_and_log {
        for name in [INI_FILE_NAME, LOG_FILE_NAME, QOL_INI_FILE_NAME, QOL_LOG_FILE_NAME] {
            if let Some(p) = find_file_ci(game_dir, name) {
                if fs::remove_file(&p).is_ok() {
                    log.push(format!("Removed {}", name));
                }
            }
        }
    }

    // 5. Remove state file.
    let state_path = game_dir.join(STATE_FILE_NAME);
    if state_path.is_file() {
        let _ = fs::remove_file(&state_path);
    }

    log.push("Uninstall complete".to_string());
    Ok(log)
}

fn write_atomic(target: &Path, bytes: &[u8]) -> Result<(), String> {
    let file_name = target
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("file");
    let tmp: PathBuf = target.with_file_name(format!(".{}.propti.tmp", file_name));
    fs::write(&tmp, bytes).map_err(|e| format!("Failed writing {}: {}", tmp.display(), e))?;
    if let Err(e) = fs::rename(&tmp, target) {
        // On Windows, rename fails if target exists in some cases unless removed first or using replace.
        let _ = fs::remove_file(target);
        fs::rename(&tmp, target).map_err(|e2| {
            let _ = fs::remove_file(&tmp);
            format!(
                "Failed replacing {} ({}; retry: {})",
                target.display(),
                e,
                e2
            )
        })?;
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::hash::sha256_bytes;
    use std::time::{SystemTime, UNIX_EPOCH};

    fn make_temp_dir(label: &str) -> PathBuf {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!("pr_opti_test_{}_{}", label, nanos));
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn install_chain_d3d9_and_uninstall_round_trip() {
        let dir = make_temp_dir("roundtrip");
        fs::write(dir.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir.join("RendDX9.dll"), b"fake-rend").unwrap();
        fs::write(dir.join("Memory.dll"), b"stock-memory-bytes").unwrap();
        fs::write(dir.join("d3d9.dll"), b"reshade-d3d9-bytes").unwrap();

        let mut dll_bytes = BTreeMap::new();
        let mut dll_hashes = BTreeMap::new();
        for (name, content) in [
            (DLL_PR_OPTI, b"opti-v1".as_slice()),
            (DLL_MEMORY, b"new-memory-v1".as_slice()),
            (DLL_D3D9, b"loader-d3d9-v1".as_slice()),
        ] {
            dll_bytes.insert(name.to_string(), content.to_vec());
            dll_hashes.insert(name.to_string(), sha256_bytes(content));
        }

        let payload = StagedPayload {
            version: "0.1.0".to_string(),
            source_desc: "test".to_string(),
            dll_bytes,
            dll_hashes,
        };

        // Install (allow_unverified_game=true since fake binaries)
        let log = install_payload(&dir, &payload, &[], true).unwrap();
        assert!(!log.is_empty());
        assert_eq!(fs::read(dir.join("d3d9_chain.dll")).unwrap(), b"reshade-d3d9-bytes");
        assert_eq!(fs::read(dir.join("d3d9.dll")).unwrap(), b"loader-d3d9-v1");
        assert_eq!(fs::read(dir.join("Memory.dll")).unwrap(), b"new-memory-v1");
        assert!(dir.join("pr_opti.ini").is_file());

        // Customize pr_opti.ini and verify update preserves it
        fs::write(dir.join("pr_opti.ini"), "threads=2\n").unwrap();
        let mut payload_v2 = payload.clone();
        payload_v2.version = "0.2.0".to_string();
        payload_v2
            .dll_bytes
            .insert(DLL_PR_OPTI.to_string(), b"opti-v2".to_vec());
        payload_v2
            .dll_hashes
            .insert(DLL_PR_OPTI.to_string(), sha256_bytes(b"opti-v2"));
        install_payload(&dir, &payload_v2, &[], true).unwrap();
        assert_eq!(fs::read_to_string(dir.join("pr_opti.ini")).unwrap(), "threads=2\n");
        assert_eq!(fs::read(dir.join("pr_opti.dll")).unwrap(), b"opti-v2");

        // Uninstall restores stock Memory.dll and original ReShade d3d9.dll
        uninstall_runtime(&dir, true).unwrap();
        assert_eq!(fs::read(dir.join("Memory.dll")).unwrap(), b"stock-memory-bytes");
        assert_eq!(fs::read(dir.join("d3d9.dll")).unwrap(), b"reshade-d3d9-bytes");
        assert!(!dir.join("d3d9_chain.dll").exists());
        assert!(!dir.join("pr_opti.dll").exists());
        assert!(!dir.join("pr_opti.ini").exists());

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn adopt_manual_install_does_not_self_chain_d3d9() {
        let dir = make_temp_dir("adopt_manual");
        fs::write(dir.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir.join("RendDX9.dll"), b"fake-rend").unwrap();
        fs::write(dir.join("Memory.dll"), b"older-propti-memory").unwrap();
        fs::write(dir.join("pr_opti.dll"), b"older-propti-dll").unwrap();
        fs::write(dir.join("d3d9.dll"), b"older-loader-with-PR_OPTI_REAL_D3D9-marker").unwrap();

        let mut dll_bytes = BTreeMap::new();
        let mut dll_hashes = BTreeMap::new();
        for (name, content) in [
            (DLL_PR_OPTI, b"new-opti".as_slice()),
            (DLL_MEMORY, b"new-memory".as_slice()),
            (DLL_D3D9, b"new-loader-PR_OPTI_REAL_D3D9".as_slice()),
        ] {
            dll_bytes.insert(name.to_string(), content.to_vec());
            dll_hashes.insert(name.to_string(), sha256_bytes(content));
        }

        let payload = StagedPayload {
            version: "0.1.0".to_string(),
            source_desc: "test".to_string(),
            dll_bytes,
            dll_hashes,
        };

        install_payload(&dir, &payload, &[], true).unwrap();
        // Must NOT chain our own older d3d9.dll loader to d3d9_chain.dll!
        assert!(!dir.join("d3d9_chain.dll").exists());
        assert_eq!(fs::read(dir.join("d3d9.dll")).unwrap(), b"new-loader-PR_OPTI_REAL_D3D9");
        // Must NOT poison Memory.dll.stock with older custom Memory.dll!
        assert!(!dir.join(BACKUP_DIR_NAME).join(MEMORY_BACKUP_NAME).exists());

        let _ = fs::remove_dir_all(&dir);
    }
}
