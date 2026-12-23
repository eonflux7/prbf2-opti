use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use crate::config_ini::PrOptiConfig;
use crate::constants::{
    BACKUP_DIR_NAME, DLL_D3D9, DLL_D3D9_CHAIN, DLL_MEMORY, DLL_PR_OPTI, DLL_PR_QOL, INI_FILE_NAME,
    KNOWN_GAME_VERSIONS, LOG_FILE_NAME, MEMORY_BACKUP_NAME, QOL_INI_FILE_NAME, QOL_LOG_FILE_NAME,
    STATE_FILE_NAME,
};
use crate::qol_ini::PrQolConfig;
use crate::detect::{
    find_file_ci, inspect_game_dir, is_prbf2_running, is_propti_d3d9_loader_file, GameBinaryCheck,
};
use crate::hash::sha256_file;
use crate::manifest::{compare_versions, ReleaseManifest};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct InstallComponents {
    pub opti: bool,
    pub qol: bool,
}

impl InstallComponents {
    pub const BOTH: Self = Self { opti: true, qol: true };
    pub const OPTI_ONLY: Self = Self { opti: true, qol: false };
    pub const QOL_ONLY: Self = Self { opti: false, qol: true };
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ComponentHealth {
    NotInstalled,
    UpToDate { version: String },
    UpdateAvailable { installed: String, available: String },
    ModifiedExternally { version: String, details: String },
    Unmanaged { details: String },
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct InstalledState {
    pub schema_version: u32,
    pub version: String,
    #[serde(default)]
    pub opti_version: Option<String>,
    #[serde(default)]
    pub qol_version: Option<String>,
    pub installed_at_unix: u64,
    pub source_desc: String,
    /// SHA-256 of each managed DLL we installed (`d3d9.dll`, plus `pr_opti.dll`/`Memory.dll` and/or `pr_qol.dll`).
    pub installed_hashes: BTreeMap<String, String>,
    /// Original stock `Memory.dll` SHA-256 stored in `.pr_opti_backup/Memory.dll.stock`.
    pub memory_backup_sha256: Option<String>,
    /// True if we renamed a pre-existing third-party `d3d9.dll` to `d3d9_chain.dll`.
    pub chained_existing_d3d9: bool,
    pub chained_d3d9_sha256: Option<String>,
}

impl InstalledState {
    pub fn effective_opti_version(&self) -> Option<&str> {
        if let Some(v) = &self.opti_version {
            return Some(v.as_str());
        }
        // Backwards compatibility with v1 states that only recorded `version`
        if self.installed_hashes.contains_key(DLL_PR_OPTI) {
            Some(self.version.as_str())
        } else {
            None
        }
    }

    pub fn effective_qol_version(&self) -> Option<&str> {
        if let Some(v) = &self.qol_version {
            return Some(v.as_str());
        }
        if self.installed_hashes.contains_key(DLL_PR_QOL) {
            Some(self.version.as_str())
        } else {
            None
        }
    }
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
    pub opti_health: ComponentHealth,
    pub qol_health: ComponentHealth,
}

#[derive(Debug, Clone)]
pub struct StagedPayload {
    pub version: String,
    pub qol_version: Option<String>,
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
            opti_health: ComponentHealth::NotInstalled,
            qol_health: ComponentHealth::NotInstalled,
        };
    }

    let state = load_state(game_dir);

    let inspect_component = |installed_ver: Option<&str>,
                             avail_ver: Option<&str>,
                             dlls: &[&str],
                             unmanaged_present: bool,
                             unmanaged_name: &str|
     -> ComponentHealth {
        match (state.as_ref(), installed_ver) {
            (Some(st), Some(ver)) => {
                let mut drift = Vec::new();
                for &name in dlls {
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
                    ComponentHealth::ModifiedExternally {
                        version: ver.to_string(),
                        details: drift.join("; "),
                    }
                } else if let (Some(m), Some(av)) = (latest_manifest, avail_ver) {
                    let hashes_differ = dlls.iter().any(|name| {
                        match (
                            m.runtime.files.get(*name).map(String::as_str),
                            st.installed_hashes.get(*name).map(String::as_str),
                        ) {
                            (Some(avail), Some(inst)) => !avail.eq_ignore_ascii_case(inst),
                            _ => false,
                        }
                    });
                    let version_newer =
                        compare_versions(av, ver) == std::cmp::Ordering::Greater;
                    if version_newer || hashes_differ {
                        ComponentHealth::UpdateAvailable {
                            installed: ver.to_string(),
                            available: av.to_string(),
                        }
                    } else {
                        ComponentHealth::UpToDate {
                            version: ver.to_string(),
                        }
                    }
                } else {
                    ComponentHealth::UpToDate {
                        version: ver.to_string(),
                    }
                }
            }
            _ => {
                if unmanaged_present {
                    ComponentHealth::Unmanaged {
                        details: format!(
                            "{} is present without manager state (manual install).",
                            unmanaged_name
                        ),
                    }
                } else {
                    ComponentHealth::NotInstalled
                }
            }
        }
    };

    let opti_health = inspect_component(
        state.as_ref().and_then(|s| s.effective_opti_version()),
        latest_manifest.map(|m| m.version.as_str()),
        &[DLL_PR_OPTI, DLL_MEMORY, DLL_D3D9],
        check.pr_opti_dll_sha256.is_some(),
        DLL_PR_OPTI,
    );
    let qol_health = inspect_component(
        state.as_ref().and_then(|s| s.effective_qol_version()),
        latest_manifest.and_then(|m| m.effective_qol_version()),
        &[DLL_PR_QOL, DLL_D3D9],
        check.pr_qol_dll_sha256.is_some(),
        DLL_PR_QOL,
    );

    let health = match (&opti_health, &qol_health) {
        (ComponentHealth::ModifiedExternally { version, details }, _)
        | (_, ComponentHealth::ModifiedExternally { version, details }) => {
            InstallHealth::ModifiedExternally {
                version: version.clone(),
                details: details.clone(),
            }
        }
        (ComponentHealth::UpdateAvailable { installed, available }, _)
        | (_, ComponentHealth::UpdateAvailable { installed, available }) => {
            InstallHealth::UpdateAvailable {
                installed: installed.clone(),
                available: available.clone(),
            }
        }
        (ComponentHealth::Unmanaged { details }, ComponentHealth::NotInstalled)
        | (ComponentHealth::NotInstalled, ComponentHealth::Unmanaged { details })
        | (ComponentHealth::Unmanaged { details }, ComponentHealth::Unmanaged { .. }) => {
            InstallHealth::UnmanagedFilesPresent {
                details: details.clone(),
            }
        }
        (ComponentHealth::UpToDate { version }, _)
        | (_, ComponentHealth::UpToDate { version }) => InstallHealth::InstalledUpToDate {
            version: version.clone(),
        },
        _ => InstallHealth::NotInstalled,
    };

    InstallReport {
        check,
        state,
        health,
        opti_health,
        qol_health,
    }
}

#[allow(dead_code)]
pub fn install_payload(
    game_dir: &Path,
    payload: &StagedPayload,
    manifest_targets: &[crate::manifest::CompatibleTarget],
    allow_unverified_game: bool,
) -> Result<Vec<String>, String> {
    install_components(
        game_dir,
        payload,
        InstallComponents::BOTH,
        manifest_targets,
        allow_unverified_game,
    )
}

pub fn install_components(
    game_dir: &Path,
    payload: &StagedPayload,
    components: InstallComponents,
    manifest_targets: &[crate::manifest::CompatibleTarget],
    allow_unverified_game: bool,
) -> Result<Vec<String>, String> {
    if !components.opti && !components.qol {
        return Err("No components selected to install.".to_string());
    }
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

    if !payload.dll_bytes.contains_key(DLL_D3D9) {
        return Err(format!("Staged payload is missing {}", DLL_D3D9));
    }
    if components.opti {
        for name in [DLL_PR_OPTI, DLL_MEMORY] {
            if !payload.dll_bytes.contains_key(name) {
                return Err(format!("Staged payload is missing {}", name));
            }
        }
    }
    if components.qol && !payload.dll_bytes.contains_key(DLL_PR_QOL) {
        return Err(format!("Staged payload is missing {}", DLL_PR_QOL));
    }

    let prev_state = load_state(game_dir);
    let mut memory_backup_sha256 = prev_state
        .as_ref()
        .and_then(|s| s.memory_backup_sha256.clone());

    // 1. Only touch Memory.dll backup when installing PR Opti (PR QoL alone never touches stock Memory.dll!)
    if components.opti {
        let backup_dir = game_dir.join(BACKUP_DIR_NAME);
        fs::create_dir_all(&backup_dir)
            .map_err(|e| format!("Failed to create {}: {}", backup_dir.display(), e))?;
        let mem_backup_path = backup_dir.join(MEMORY_BACKUP_NAME);

        let is_known_stock_hash = |h: &str| {
            KNOWN_GAME_VERSIONS
                .iter()
                .any(|v| v.stock_memory_dll_sha256.eq_ignore_ascii_case(h))
        };

        if !mem_backup_path.is_file() {
            let mut backed_up = false;

            if !check.is_stock_memory_dll {
                for manual_bak in [
                    "Memory.dll.bak",
                    "Memory.dll.orig",
                    "Memory.dll.stock",
                    "Memory.dll.vanilla",
                ] {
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
                    let manual_opti_already_present = prev_state.is_none()
                        && check.pr_opti_dll_sha256.is_some()
                        && !is_known_stock_hash(&cur_hash);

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
    }

    // 2. Handle pre-existing third-party d3d9.dll (e.g., DXVK / ReShade) via d3d9_chain.dll.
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

    // 3. Atomically write selected DLLs (+ shared d3d9.dll loader) and merge hashes with previous state.
    let mut installed_hashes = prev_state
        .as_ref()
        .map(|s| s.installed_hashes.clone())
        .unwrap_or_default();

    let mut write_dll = |name: &str| -> Result<(), String> {
        let bytes = payload.dll_bytes.get(name).unwrap();
        let target = game_dir.join(name);
        write_atomic(&target, bytes)?;
        if let Some(h) = payload.dll_hashes.get(name) {
            installed_hashes.insert(name.to_string(), h.clone());
        }
        log.push(format!("Installed {} ({} bytes)", name, bytes.len()));
        Ok(())
    };

    write_dll(DLL_D3D9)?;
    if components.opti {
        write_dll(DLL_PR_OPTI)?;
        write_dll(DLL_MEMORY)?;
    }
    if components.qol {
        write_dll(DLL_PR_QOL)?;
    }

    // 4. Create default .ini files for installed components only if missing (never clobber user settings).
    if components.opti {
        let ini_path = game_dir.join(INI_FILE_NAME);
        if !ini_path.is_file() {
            PrOptiConfig::recommended().save_to_file(&ini_path)?;
            log.push(format!("Created default {}", INI_FILE_NAME));
        } else {
            log.push(format!("Preserved existing {}", INI_FILE_NAME));
        }
    }
    if components.qol {
        let qol_ini_path = game_dir.join(QOL_INI_FILE_NAME);
        if !qol_ini_path.is_file() {
            PrQolConfig::recommended().save_to_file(&qol_ini_path)?;
            log.push(format!("Created default {}", QOL_INI_FILE_NAME));
        } else {
            log.push(format!("Preserved existing {}", QOL_INI_FILE_NAME));
        }
    }

    // 5. Persist merged per-component manager state.
    let opti_version = if components.opti {
        Some(payload.version.clone())
    } else {
        prev_state
            .as_ref()
            .and_then(|s| s.effective_opti_version().map(str::to_string))
    };
    let qol_version = if components.qol {
        Some(
            payload
                .qol_version
                .clone()
                .unwrap_or_else(|| payload.version.clone()),
        )
    } else {
        prev_state
            .as_ref()
            .and_then(|s| s.effective_qol_version().map(str::to_string))
    };
    let summary_ver = opti_version
        .clone()
        .or_else(|| qol_version.clone())
        .unwrap_or_else(|| payload.version.clone());

    let now_unix = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let new_state = InstalledState {
        schema_version: 2,
        version: summary_ver,
        opti_version: opti_version.clone(),
        qol_version: qol_version.clone(),
        installed_at_unix: now_unix,
        source_desc: payload.source_desc.clone(),
        installed_hashes,
        memory_backup_sha256,
        chained_existing_d3d9,
        chained_d3d9_sha256,
    };
    save_state(game_dir, &new_state)?;

    let mut summary = Vec::new();
    if components.opti {
        summary.push(format!("PR Opti v{}", payload.version));
    }
    if components.qol {
        summary.push(format!(
            "PR QoL v{}",
            qol_version.as_deref().unwrap_or(&payload.version)
        ));
    }
    log.push(format!("Install complete: {}", summary.join(" + ")));

    Ok(log)
}

pub fn uninstall_runtime(game_dir: &Path, purge_config_and_log: bool) -> Result<Vec<String>, String> {
    uninstall_components(game_dir, InstallComponents::BOTH, purge_config_and_log)
}

pub fn uninstall_components(
    game_dir: &Path,
    components: InstallComponents,
    purge_config_and_log: bool,
) -> Result<Vec<String>, String> {
    if !game_dir.is_dir() {
        return Err(format!("Directory does not exist: {}", game_dir.display()));
    }
    if is_prbf2_running(game_dir) {
        return Err("PRBF2.exe appears to be running. Close the game before uninstalling.".to_string());
    }
    if !components.opti && !components.qol {
        return Err("No components selected to uninstall.".to_string());
    }

    let mut log = Vec::new();
    let mut state = load_state(game_dir);

    // 1. Uninstall PR Opti (pr_opti.dll + restore stock Memory.dll)
    if components.opti {
        if let Some(p) = find_file_ci(game_dir, DLL_PR_OPTI) {
            fs::remove_file(&p).map_err(|e| format!("Failed removing {}: {}", p.display(), e))?;
            log.push(format!("Removed {}", DLL_PR_OPTI));
        }

        let backup_dir = game_dir.join(BACKUP_DIR_NAME);
        let mem_backup_path = backup_dir.join(MEMORY_BACKUP_NAME);
        if mem_backup_path.is_file() {
            if let Some(expected_hash) =
                state.as_ref().and_then(|s| s.memory_backup_sha256.as_deref())
            {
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
        } else if state.as_ref().and_then(|s| s.effective_opti_version()).is_some() {
            log.push("Warning: no stock Memory.dll backup found; left Memory.dll untouched".to_string());
        }

        if purge_config_and_log {
            for name in [INI_FILE_NAME, LOG_FILE_NAME] {
                if let Some(p) = find_file_ci(game_dir, name) {
                    if fs::remove_file(&p).is_ok() {
                        log.push(format!("Removed {}", name));
                    }
                }
            }
        }

        if let Some(st) = state.as_mut() {
            st.opti_version = None;
            st.installed_hashes.remove(DLL_PR_OPTI);
            st.installed_hashes.remove(DLL_MEMORY);
            st.memory_backup_sha256 = None;
        }
    }

    // 2. Uninstall PR QoL (pr_qol.dll)
    if components.qol {
        if let Some(p) = find_file_ci(game_dir, DLL_PR_QOL) {
            fs::remove_file(&p).map_err(|e| format!("Failed removing {}: {}", p.display(), e))?;
            log.push(format!("Removed {}", DLL_PR_QOL));
        }

        if purge_config_and_log {
            for name in [QOL_INI_FILE_NAME, QOL_LOG_FILE_NAME] {
                if let Some(p) = find_file_ci(game_dir, name) {
                    if fs::remove_file(&p).is_ok() {
                        log.push(format!("Removed {}", name));
                    }
                }
            }
        }

        if let Some(st) = state.as_mut() {
            st.qol_version = None;
            st.installed_hashes.remove(DLL_PR_QOL);
        }
    }

    // 3. Check whether any component still needs the shared d3d9.dll loader
    let opti_still_present = find_file_ci(game_dir, DLL_PR_OPTI).is_some();
    let qol_still_present = find_file_ci(game_dir, DLL_PR_QOL).is_some();
    let any_remaining = opti_still_present || qol_still_present;

    if !any_remaining {
        if let Some(d3d9_path) = find_file_ci(game_dir, DLL_D3D9) {
            let should_remove = match &state {
                Some(st) => {
                    let cur = sha256_file(&d3d9_path).ok();
                    st.installed_hashes
                        .get(DLL_D3D9)
                        .zip(cur.as_deref())
                        .is_some_and(|(exp, c)| exp.eq_ignore_ascii_case(c))
                        || is_propti_d3d9_loader_file(&d3d9_path)
                }
                None => is_propti_d3d9_loader_file(&d3d9_path),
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

        let state_path = game_dir.join(STATE_FILE_NAME);
        if state_path.is_file() {
            let _ = fs::remove_file(&state_path);
        }
    } else if let Some(mut st) = state {
        st.version = st
            .opti_version
            .clone()
            .or_else(|| st.qol_version.clone())
            .unwrap_or_default();
        save_state(game_dir, &st)?;
        log.push(format!(
            "Kept shared {} for remaining component(s)",
            DLL_D3D9
        ));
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
            qol_version: None,
            source_desc: "test".to_string(),
            dll_bytes,
            dll_hashes,
        };

        // Install PR Opti only (since qol_version is None)
        let log = install_components(&dir, &payload, InstallComponents::OPTI_ONLY, &[], true).unwrap();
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
        install_components(&dir, &payload_v2, InstallComponents::OPTI_ONLY, &[], true).unwrap();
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
    fn independent_qol_and_opti_install_and_uninstall() {
        let dir = make_temp_dir("independent_qol_opti");
        fs::write(dir.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir.join("RendDX9.dll"), b"fake-rend").unwrap();
        fs::write(dir.join("Memory.dll"), b"stock-memory-bytes").unwrap();

        let mut dll_bytes = BTreeMap::new();
        let mut dll_hashes = BTreeMap::new();
        for (name, content) in [
            (DLL_PR_OPTI, b"opti-v1".as_slice()),
            (DLL_PR_QOL, b"qol-v010".as_slice()),
            (DLL_MEMORY, b"new-memory-v1".as_slice()),
            (DLL_D3D9, b"loader-d3d9-PR_OPTI_REAL_D3D9".as_slice()),
        ] {
            dll_bytes.insert(name.to_string(), content.to_vec());
            dll_hashes.insert(name.to_string(), sha256_bytes(content));
        }

        let payload = StagedPayload {
            version: "1.0.0a".to_string(),
            qol_version: Some("0.1.0".to_string()),
            source_desc: "test".to_string(),
            dll_bytes,
            dll_hashes,
        };

        // 1. Install PR QoL ONLY -> must NOT touch stock Memory.dll or create pr_opti.dll!
        install_components(&dir, &payload, InstallComponents::QOL_ONLY, &[], true).unwrap();
        assert!(dir.join("pr_qol.dll").is_file());
        assert!(dir.join("pr_qol.ini").is_file());
        assert!(dir.join("d3d9.dll").is_file());
        assert!(!dir.join("pr_opti.dll").exists());
        assert_eq!(fs::read(dir.join("Memory.dll")).unwrap(), b"stock-memory-bytes");
        let st1 = load_state(&dir).unwrap();
        assert_eq!(st1.effective_opti_version(), None);
        assert_eq!(st1.effective_qol_version(), Some("0.1.0"));

        // 2. Add PR Opti on top -> both tracked with independent versions
        install_components(&dir, &payload, InstallComponents::OPTI_ONLY, &[], true).unwrap();
        assert!(dir.join("pr_opti.dll").is_file());
        assert!(dir.join("pr_qol.dll").is_file());
        assert_eq!(fs::read(dir.join("Memory.dll")).unwrap(), b"new-memory-v1");
        let st2 = load_state(&dir).unwrap();
        assert_eq!(st2.effective_opti_version(), Some("1.0.0a"));
        assert_eq!(st2.effective_qol_version(), Some("0.1.0"));

        // 3. Uninstall PR Opti ONLY -> restores stock Memory.dll, keeps d3d9.dll + pr_qol.dll!
        uninstall_components(&dir, InstallComponents::OPTI_ONLY, true).unwrap();
        assert!(!dir.join("pr_opti.dll").exists());
        assert_eq!(fs::read(dir.join("Memory.dll")).unwrap(), b"stock-memory-bytes");
        assert!(dir.join("d3d9.dll").is_file());
        assert!(dir.join("pr_qol.dll").is_file());

        // 4. Uninstall PR QoL -> removes pr_qol.dll AND shared d3d9.dll + state!
        uninstall_components(&dir, InstallComponents::QOL_ONLY, true).unwrap();
        assert!(!dir.join("pr_qol.dll").exists());
        assert!(!dir.join("d3d9.dll").exists());
        assert!(load_state(&dir).is_none());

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
            qol_version: None,
            source_desc: "test".to_string(),
            dll_bytes,
            dll_hashes,
        };

        install_components(&dir, &payload, InstallComponents::OPTI_ONLY, &[], true).unwrap();
        // Must NOT chain our own older d3d9.dll loader to d3d9_chain.dll!
        assert!(!dir.join("d3d9_chain.dll").exists());
        assert_eq!(fs::read(dir.join("d3d9.dll")).unwrap(), b"new-loader-PR_OPTI_REAL_D3D9");
        // Must NOT poison Memory.dll.stock with older custom Memory.dll!
        assert!(!dir.join(BACKUP_DIR_NAME).join(MEMORY_BACKUP_NAME).exists());

        let _ = fs::remove_dir_all(&dir);
    }
}
