use serde::{Deserialize, Serialize};
use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use crate::config_ini::PrOptiConfig;
use crate::constants::{
    BACKUP_DIR_NAME, CRASH_DUMP_FILE_NAME, CRASH_LOG_FILE_NAME, CRASH_PREV_DUMP_FILE_NAME,
    CRASH_PREV_LOG_FILE_NAME, DLL_BF2_OPENAL, DLL_D3D9, DLL_D3D9_CHAIN, DLL_D3D9_DXVK, DLL_MEMORY,
    DLL_PR_OPTI, DLL_PR_QOL, DXVK_CONF_FILE_NAME, DXVK_VERSION, INI_FILE_NAME, KNOWN_GAME_VERSIONS,
    LOADER_LOG_FILE_NAME, LOADER_LOG_PREV_FILE_NAME, LOG_FILE_NAME, LOG_PREV_FILE_NAME,
    MEMORY_BACKUP_NAME, OPENAL_BACKUP_NAME, OPENAL_SOFT_VERSION, QOL_INI_FILE_NAME,
    QOL_LOG_FILE_NAME, QOL_LOG_PREV_FILE_NAME, STATE_FILE_NAME, UPDATE_CACHE_FILE_NAME,
};
use crate::qol_ini::PrQolConfig;
use crate::detect::{
    find_file_ci, inspect_game_dir, is_prbf2_running, is_propti_d3d9_loader_file,
    is_reshade_dll_file, GameBinaryCheck,
};
use crate::hash::sha256_file;
use crate::manifest::{compare_versions, ReleaseChannel, ReleaseManifest};
use crate::platform::{
    copy_file_atomic, format_io_error, probe_dir_writable, remove_file_safe, rename_safe,
    write_atomic,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct InstallComponents {
    pub opti: bool,
    pub qol: bool,
    pub openal: bool,
}

impl InstallComponents {
    pub const BOTH: Self = Self { opti: true, qol: true, openal: false };
    pub const ALL: Self = Self { opti: true, qol: true, openal: true };
    pub const OPTI_ONLY: Self = Self { opti: true, qol: false, openal: false };
    pub const QOL_ONLY: Self = Self { opti: false, qol: true, openal: false };
    pub const OPENAL_ONLY: Self = Self { opti: false, qol: false, openal: true };
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum ComponentHealth {
    NotInstalled,
    UpToDate { version: String },
    UpdateAvailable { installed: String, available: String },
    ModifiedExternally { version: String, details: String },
    Unmanaged { details: String },
}

const LATEST_OPTI_CONFIG_VERSION: u32 = 0;
const LATEST_QOL_CONFIG_VERSION: u32 = 2;

/// Applies one-time default migrations for `pr_opti.ini` flags whose defaults changed across releases.
/// Returns `true` if any flag value was modified.
fn migrate_opti_config(cfg: &mut PrOptiConfig, from_version: u32, log: &mut Vec<String>) -> bool {
    let _ = (cfg, from_version, log);
    false
}

/// Applies one-time default migrations for `pr_qol.ini` flags whose defaults changed across releases.
/// Returns `true` if any flag value was modified.
fn migrate_qol_config(cfg: &mut PrQolConfig, from_version: u32, log: &mut Vec<String>) -> bool {
    let mut changed = false;
    if from_version < 1 && !cfg.fix_remote_soldier_interp {
        cfg.fix_remote_soldier_interp = true;
        changed = true;
        log.push(format!(
            "Migrated {} (v1): enabled fix_remote_soldier_interp",
            QOL_INI_FILE_NAME
        ));
    }
    if from_version < 2 && !cfg.fix_remote_turret_interp {
        cfg.fix_remote_turret_interp = true;
        changed = true;
        log.push(format!(
            "Migrated {} (v2): enabled fix_remote_turret_interp",
            QOL_INI_FILE_NAME
        ));
    }
    changed
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct InstalledState {
    pub schema_version: u32,
    pub version: String,
    #[serde(default)]
    pub channel: Option<ReleaseChannel>,
    #[serde(default)]
    pub opti_version: Option<String>,
    #[serde(default)]
    pub qol_version: Option<String>,
    #[serde(default)]
    pub openal_version: Option<String>,
    #[serde(default)]
    pub dxvk_version: Option<String>,
    #[serde(default)]
    pub opti_config_version: u32,
    #[serde(default)]
    pub qol_config_version: u32,
    pub installed_at_unix: u64,
    pub source_desc: String,
    /// SHA-256 of each managed DLL we installed (`d3d9.dll`, plus `pr_opti.dll`, `pr_qol.dll`, `BF2OpenAL.dll`).
    pub installed_hashes: BTreeMap<String, String>,
    /// Legacy: original stock `Memory.dll` SHA-256 stored in `.pr_opti_backup/Memory.dll.stock` by pre-runtime-hook installs.
    pub memory_backup_sha256: Option<String>,
    /// Original stock `BF2OpenAL.dll` SHA-256 stored in `.pr_opti_backup/BF2OpenAL.dll.stock`.
    #[serde(default)]
    pub openal_backup_sha256: Option<String>,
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

    pub fn effective_openal_version(&self) -> Option<&str> {
        if let Some(v) = &self.openal_version {
            return Some(v.as_str());
        }
        if self.installed_hashes.contains_key(DLL_BF2_OPENAL) {
            Some(OPENAL_SOFT_VERSION)
        } else {
            None
        }
    }

    pub fn effective_dxvk_version(&self) -> Option<&str> {
        if let Some(v) = &self.dxvk_version {
            return Some(v.as_str());
        }
        if self.installed_hashes.contains_key(DLL_D3D9_DXVK) {
            Some(DXVK_VERSION)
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
    pub state_warning: Option<String>,
    pub health: InstallHealth,
    pub opti_health: ComponentHealth,
    pub qol_health: ComponentHealth,
    pub openal_health: ComponentHealth,
    pub dxvk_health: ComponentHealth,
}

#[derive(Debug, Clone)]
pub struct StagedPayload {
    pub version: String,
    pub qol_version: Option<String>,
    pub openal_version: Option<String>,
    pub channel: ReleaseChannel,
    pub source_desc: String,
    pub dll_bytes: BTreeMap<String, Vec<u8>>,
    pub dll_hashes: BTreeMap<String, String>,
}

/// Resolve the existing case-insensitive file path inside `game_dir` (preventing duplicate files
/// with different casing on case-sensitive Linux filesystems), or default to `game_dir.join(name)`.
pub fn resolve_target_path(game_dir: &Path, name: &str) -> PathBuf {
    find_file_ci(game_dir, name).unwrap_or_else(|| game_dir.join(name))
}

pub fn load_state_result(game_dir: &Path) -> Result<Option<InstalledState>, String> {
    let p = game_dir.join(STATE_FILE_NAME);
    if !p.exists() {
        return Ok(None);
    }
    let text = fs::read_to_string(&p)
        .map_err(|e| format_io_error("Failed reading manager state", &p, &e))?;
    let parsed = serde_json::from_str(&text)
        .map_err(|e| format!("Corrupted manager state {}: {}", p.display(), e))?;
    Ok(Some(parsed))
}

#[allow(dead_code)]
pub fn load_state(game_dir: &Path) -> Option<InstalledState> {
    load_state_result(game_dir).ok().flatten()
}

pub fn save_state(game_dir: &Path, state: &InstalledState) -> Result<(), String> {
    let p = game_dir.join(STATE_FILE_NAME);
    let json = serde_json::to_string_pretty(state)
        .map_err(|e| format!("Failed to serialize state: {}", e))?;
    write_atomic(&p, json.as_bytes())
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
            state_warning: None,
            health: InstallHealth::InvalidDirectory,
            opti_health: ComponentHealth::NotInstalled,
            qol_health: ComponentHealth::NotInstalled,
            openal_health: ComponentHealth::NotInstalled,
            dxvk_health: ComponentHealth::NotInstalled,
        };
    }

    let (state, state_warning) = match load_state_result(game_dir) {
        Ok(st) => (st, None),
        Err(w) => (None, Some(w)),
    };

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
                        DLL_BF2_OPENAL => check.bf2openal_dll_sha256.as_deref(),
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
        &[DLL_PR_OPTI, DLL_D3D9],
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
    let openal_health = inspect_component(
        state.as_ref().and_then(|s| s.effective_openal_version()),
        latest_manifest.and_then(|m| m.effective_openal_version()),
        &[DLL_BF2_OPENAL],
        check.bf2openal_is_openal_soft,
        DLL_BF2_OPENAL,
    );
    let dxvk_health = match (
        state.as_ref(),
        state.as_ref().and_then(|s| s.effective_dxvk_version()),
    ) {
        (Some(st), Some(ver)) => {
            let expected = st.installed_hashes.get(DLL_D3D9_DXVK).map(String::as_str);
            match (check.d3d9_dxvk_dll_sha256.as_deref(), expected) {
                (None, _) => ComponentHealth::ModifiedExternally {
                    version: ver.to_string(),
                    details: format!("{} is missing", DLL_D3D9_DXVK),
                },
                (Some(cur), Some(exp)) if !cur.eq_ignore_ascii_case(exp) => {
                    ComponentHealth::ModifiedExternally {
                        version: ver.to_string(),
                        details: format!("{} was modified externally", DLL_D3D9_DXVK),
                    }
                }
                _ => {
                    if compare_versions(crate::constants::DXVK_VERSION, ver)
                        == std::cmp::Ordering::Greater
                    {
                        ComponentHealth::UpdateAvailable {
                            installed: ver.to_string(),
                            available: crate::constants::DXVK_VERSION.to_string(),
                        }
                    } else {
                        ComponentHealth::UpToDate {
                            version: ver.to_string(),
                        }
                    }
                }
            }
        }
        _ => {
            if check.d3d9_dxvk_dll_sha256.is_some() {
                ComponentHealth::Unmanaged {
                    details: format!(
                        "{} is present without manager state (manual install).",
                        DLL_D3D9_DXVK
                    ),
                }
            } else {
                ComponentHealth::NotInstalled
            }
        }
    };

    let health = match (&opti_health, &qol_health, &openal_health) {
        (ComponentHealth::ModifiedExternally { version, details }, _, _)
        | (_, ComponentHealth::ModifiedExternally { version, details }, _)
        | (_, _, ComponentHealth::ModifiedExternally { version, details }) => {
            InstallHealth::ModifiedExternally {
                version: version.clone(),
                details: details.clone(),
            }
        }
        (ComponentHealth::UpdateAvailable { installed, available }, _, _)
        | (_, ComponentHealth::UpdateAvailable { installed, available }, _)
        | (_, _, ComponentHealth::UpdateAvailable { installed, available }) => {
            InstallHealth::UpdateAvailable {
                installed: installed.clone(),
                available: available.clone(),
            }
        }
        (ComponentHealth::UpToDate { version }, _, _)
        | (_, ComponentHealth::UpToDate { version }, _)
        | (_, _, ComponentHealth::UpToDate { version }) => InstallHealth::InstalledUpToDate {
            version: version.clone(),
        },
        (ComponentHealth::Unmanaged { details }, _, _)
        | (_, ComponentHealth::Unmanaged { details }, _)
        | (_, _, ComponentHealth::Unmanaged { details }) => InstallHealth::UnmanagedFilesPresent {
            details: details.clone(),
        },
        _ => InstallHealth::NotInstalled,
    };

    InstallReport {
        check,
        state,
        state_warning,
        health,
        opti_health,
        qol_health,
        openal_health,
        dxvk_health,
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
        InstallComponents {
            opti: true,
            qol: payload.dll_bytes.contains_key(DLL_PR_QOL),
            openal: payload.dll_bytes.contains_key(DLL_BF2_OPENAL),
        },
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
    if !components.opti && !components.qol && !components.openal {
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
    if let Some(msg) = probe_dir_writable(game_dir).message() {
        return Err(msg.to_string());
    }

    let needs_d3d9 = components.opti || components.qol;
    if needs_d3d9 && !payload.dll_bytes.contains_key(DLL_D3D9) {
        return Err(format!("Staged payload is missing {}", DLL_D3D9));
    }
    if components.opti && !payload.dll_bytes.contains_key(DLL_PR_OPTI) {
        return Err(format!("Staged payload is missing {}", DLL_PR_OPTI));
    }
    if components.qol && !payload.dll_bytes.contains_key(DLL_PR_QOL) {
        return Err(format!("Staged payload is missing {}", DLL_PR_QOL));
    }
    if components.openal && !payload.dll_bytes.contains_key(DLL_BF2_OPENAL) {
        return Err(format!("Staged payload is missing {}", DLL_BF2_OPENAL));
    }

    let prev_state = match load_state_result(game_dir) {
        Ok(st) => st,
        Err(w) => {
            log.push(format!("Warning: {} (continuing with clean state)", w));
            None
        }
    };
    let mut memory_backup_sha256 = prev_state
        .as_ref()
        .and_then(|s| s.memory_backup_sha256.clone());
    let mut openal_backup_sha256 = prev_state
        .as_ref()
        .and_then(|s| s.openal_backup_sha256.clone());

    // 1. PR Opti integrates its thread-safe Memory.dll allocator at runtime and never modifies
    //    stock Memory.dll on disk. If upgrading from a legacy install that previously replaced
    //    Memory.dll and saved `.pr_opti_backup/Memory.dll.stock`, restore stock Memory.dll cleanly.
    if components.opti {
        let backup_dir = game_dir.join(BACKUP_DIR_NAME);
        let mem_backup_path = backup_dir.join(MEMORY_BACKUP_NAME);
        if mem_backup_path.is_file() {
            if let Some(expected_hash) = memory_backup_sha256.as_deref() {
                let actual = sha256_file(&mem_backup_path)
                    .map_err(|e| format_io_error("Failed hashing legacy backup", &mem_backup_path, &e))?;
                if !actual.eq_ignore_ascii_case(expected_hash) {
                    return Err(
                        "Legacy backup Memory.dll checksum mismatch; refusing to overwrite Memory.dll."
                            .to_string(),
                    );
                }
            }
            let target_mem = resolve_target_path(game_dir, DLL_MEMORY);
            let bytes = fs::read(&mem_backup_path)
                .map_err(|e| format_io_error("Failed reading legacy backup", &mem_backup_path, &e))?;
            write_atomic(&target_mem, &bytes)?;
            let _ = remove_file_safe(&mem_backup_path);
            let _ = fs::remove_dir(&backup_dir);
            memory_backup_sha256 = None;
            log.push(
                "Restored stock Memory.dll from legacy backup (thread-safe allocator is now integrated at runtime in pr_opti.dll)"
                    .to_string(),
            );
        } else if !check.is_stock_memory_dll {
            // If a manual install left a verified stock Memory.dll.bak alongside custom Memory.dll,
            // restore it automatically so PRLauncher file checks pass cleanly.
            let is_known_stock_hash = |h: &str| {
                KNOWN_GAME_VERSIONS
                    .iter()
                    .any(|v| v.stock_memory_dll_sha256.eq_ignore_ascii_case(h))
            };
            for manual_bak in [
                "Memory.dll.bak",
                "Memory.dll.orig",
                "Memory.dll.stock",
                "Memory.dll.vanilla",
            ] {
                if let Some(bak_path) = find_file_ci(game_dir, manual_bak) {
                    if let Ok(bak_hash) = sha256_file(&bak_path) {
                        if is_known_stock_hash(&bak_hash) {
                            let target_mem = resolve_target_path(game_dir, DLL_MEMORY);
                            let bytes = fs::read(&bak_path)
                                .map_err(|e| format_io_error("Failed reading", &bak_path, &e))?;
                            write_atomic(&target_mem, &bytes)?;
                            log.push(format!(
                                "Restored stock Memory.dll from verified {} (pr_opti.dll now integrates thread-safe Memory.dll at runtime)",
                                manual_bak
                            ));
                            break;
                        }
                    }
                }
            }
        }
    }

    // 1b. Back up stock BF2OpenAL.dll when installing OpenAL Soft.
    if components.openal {
        let backup_dir = game_dir.join(BACKUP_DIR_NAME);
        fs::create_dir_all(&backup_dir)
            .map_err(|e| format_io_error("Failed to create", &backup_dir, &e))?;
        let oal_backup_path = backup_dir.join(OPENAL_BACKUP_NAME);

        let is_known_stock_oal = |h: &str| {
            KNOWN_GAME_VERSIONS
                .iter()
                .any(|v| v.stock_bf2openal_dll_sha256.eq_ignore_ascii_case(h))
        };

        if !oal_backup_path.is_file() {
            let mut backed_up = false;
            if !check.is_stock_bf2openal_dll {
                for manual_bak in [
                    "BF2OpenAL.dll.bak",
                    "BF2OpenAL.dll.orig",
                    "BF2OpenAL.dll.stock",
                ] {
                    if let Some(bak_path) = find_file_ci(game_dir, manual_bak) {
                        if let Ok(bak_hash) = sha256_file(&bak_path) {
                            if is_known_stock_oal(&bak_hash) {
                                copy_file_atomic(&bak_path, &oal_backup_path)?;
                                openal_backup_sha256 = Some(bak_hash);
                                backed_up = true;
                                log.push(format!(
                                    "Adopted verified stock backup {} -> {}/{}",
                                    manual_bak, BACKUP_DIR_NAME, OPENAL_BACKUP_NAME
                                ));
                                break;
                            }
                        }
                    }
                }
            }
            if !backed_up {
                if let Some(cur_oal_path) = find_file_ci(game_dir, DLL_BF2_OPENAL) {
                    let cur_hash = sha256_file(&cur_oal_path)
                        .map_err(|e| format_io_error("Failed hashing", &cur_oal_path, &e))?;
                    let already_ours = prev_state
                        .as_ref()
                        .and_then(|s| s.installed_hashes.get(DLL_BF2_OPENAL))
                        .is_some_and(|h| h.eq_ignore_ascii_case(&cur_hash))
                        || payload
                            .dll_hashes
                            .get(DLL_BF2_OPENAL)
                            .is_some_and(|h| h.eq_ignore_ascii_case(&cur_hash));
                    if !already_ours && !check.bf2openal_is_openal_soft {
                        copy_file_atomic(&cur_oal_path, &oal_backup_path)?;
                        openal_backup_sha256 = Some(cur_hash);
                        log.push(format!(
                            "Backed up original BF2OpenAL.dll -> {}/{}",
                            BACKUP_DIR_NAME, OPENAL_BACKUP_NAME
                        ));
                    } else if check.bf2openal_is_openal_soft && prev_state.is_none() {
                        log.push(
                            "Note: existing BF2OpenAL.dll is already OpenAL Soft (not overwriting stock backup)."
                                .to_string(),
                        );
                    }
                }
            }
        } else if openal_backup_sha256.is_none() {
            openal_backup_sha256 = sha256_file(&oal_backup_path).ok();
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

    let mut rollback = InstallRollback::default();

    if needs_d3d9 {
        if let Some(existing_d3d9_path) = find_file_ci(game_dir, DLL_D3D9) {
            let cur_hash = sha256_file(&existing_d3d9_path)
                .map_err(|e| format_io_error("Failed hashing", &existing_d3d9_path, &e))?;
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
                if let Some(existing_chain_path) = find_file_ci(game_dir, DLL_D3D9_CHAIN) {
                    if is_reshade_dll_file(&existing_d3d9_path)
                        && is_reshade_dll_file(&existing_chain_path)
                    {
                        let nonce = std::time::SystemTime::now()
                            .duration_since(std::time::UNIX_EPOCH)
                            .map(|d| d.as_nanos())
                            .unwrap_or(0);
                        let backup_chain_path = game_dir.join(format!(
                            ".{}.propti.{}.{}.bak",
                            DLL_D3D9_CHAIN,
                            std::process::id(),
                            nonce
                        ));
                        if backup_chain_path.exists() {
                            let _ = remove_file_safe(&backup_chain_path);
                        }
                        rename_safe(&existing_chain_path, &backup_chain_path)?;
                        if let Err(e) = rename_safe(&existing_d3d9_path, &existing_chain_path) {
                            let _ = rename_safe(&backup_chain_path, &existing_chain_path);
                            return Err(e);
                        }
                        rollback.chain_upgrade_backup = Some((
                            backup_chain_path,
                            existing_chain_path,
                            existing_d3d9_path,
                        ));
                        chained_existing_d3d9 = true;
                        chained_d3d9_sha256 = Some(cur_hash);
                        log.push(format!(
                            "Updated chained ReShade {} from newer d3d9.dll",
                            DLL_D3D9_CHAIN
                        ));
                    } else {
                        return Err(format!(
                            "Found third-party d3d9.dll, but {} already exists. Please resolve manually before installing.",
                            DLL_D3D9_CHAIN
                        ));
                    }
                } else {
                    let chain_path = game_dir.join(DLL_D3D9_CHAIN);
                    rename_safe(&existing_d3d9_path, &chain_path)?;
                    rollback.chained_rename = Some((chain_path, existing_d3d9_path));
                    chained_existing_d3d9 = true;
                    chained_d3d9_sha256 = Some(cur_hash);
                    log.push(format!(
                        "Detected existing third-party d3d9.dll -> chained as {}",
                        DLL_D3D9_CHAIN
                    ));
                }
            } else if prev_state.is_none() {
                log.push(
                    "Detected existing PR Opti d3d9.dll loader -> replacing cleanly (not chaining)"
                        .to_string(),
                );
            }
        }
    }

    // 3. Atomically write selected DLLs (+ shared d3d9.dll loader when needed) and merge hashes with previous state.
    let mut installed_hashes = prev_state
        .as_ref()
        .map(|s| s.installed_hashes.clone())
        .unwrap_or_default();

    let mut write_dll = |name: &str, rb: &mut InstallRollback| -> Result<(), String> {
        let bytes = payload
            .dll_bytes
            .get(name)
            .ok_or_else(|| format!("Staged payload is missing {}", name))?;
        let target = resolve_target_path(game_dir, name);
        let rollback_entry = if target.is_file() {
            let existing = fs::read(&target).map_err(|e| {
                format_io_error("Failed reading existing file before replacing", &target, &e)
            })?;
            RollbackEntry::RestoreBytes(existing)
        } else {
            RollbackEntry::RemoveCreated
        };
        write_atomic(&target, bytes)?;
        rb.written_files.push((target, rollback_entry));
        if let Some(h) = payload.dll_hashes.get(name) {
            installed_hashes.insert(name.to_string(), h.clone());
        }
        log.push(format!("Installed {} ({} bytes)", name, bytes.len()));
        Ok(())
    };

    let mut apply_writes = || -> Result<(), String> {
        if needs_d3d9 {
            write_dll(DLL_D3D9, &mut rollback)?;
        }
        if components.opti {
            write_dll(DLL_PR_OPTI, &mut rollback)?;
        }
        if components.qol {
            write_dll(DLL_PR_QOL, &mut rollback)?;
        }
        if components.openal {
            write_dll(DLL_BF2_OPENAL, &mut rollback)?;
        }
        Ok(())
    };

    if let Err(e) = apply_writes() {
        rollback.revert();
        return Err(e);
    }
    if components.opti {
        installed_hashes.remove(DLL_MEMORY);
    }

    // 4. Create default .ini files for installed components only if missing; run one-time flag migrations on existing configs.
    let prev_opti_config_version = prev_state
        .as_ref()
        .map(|s| s.opti_config_version)
        .unwrap_or(0);
    let mut opti_config_version = prev_opti_config_version;
    let prev_qol_config_version = prev_state
        .as_ref()
        .map(|s| s.qol_config_version)
        .unwrap_or(0);
    let mut qol_config_version = prev_qol_config_version;

    let mut apply_ini_writes = || -> Result<(), String> {
        if components.opti {
            let ini_path = resolve_target_path(game_dir, INI_FILE_NAME);
            if !ini_path.is_file() {
                PrOptiConfig::recommended().save_to_file(&ini_path)?;
                rollback
                    .written_files
                    .push((ini_path, RollbackEntry::RemoveCreated));
                log.push(format!("Created default {}", INI_FILE_NAME));
                opti_config_version = LATEST_OPTI_CONFIG_VERSION;
            } else if prev_opti_config_version < LATEST_OPTI_CONFIG_VERSION {
                match PrOptiConfig::load_from_file(&ini_path) {
                    Ok(mut cfg) => {
                        if migrate_opti_config(&mut cfg, prev_opti_config_version, &mut log) {
                            let existing = fs::read(&ini_path).map_err(|e| {
                                format_io_error("Failed backing up before migration", &ini_path, &e)
                            })?;
                            cfg.save_to_file(&ini_path)?;
                            rollback
                                .written_files
                                .push((ini_path, RollbackEntry::RestoreBytes(existing)));
                        } else {
                            log.push(format!("Preserved existing {}", INI_FILE_NAME));
                        }
                        opti_config_version = LATEST_OPTI_CONFIG_VERSION;
                    }
                    Err(e) => {
                        log.push(format!(
                            "Warning: skipped {} migration (failed to read: {})",
                            INI_FILE_NAME, e
                        ));
                    }
                }
            } else {
                log.push(format!("Preserved existing {}", INI_FILE_NAME));
                opti_config_version = LATEST_OPTI_CONFIG_VERSION;
            }
        }
        if components.qol {
            let qol_ini_path = resolve_target_path(game_dir, QOL_INI_FILE_NAME);
            if !qol_ini_path.is_file() {
                PrQolConfig::recommended().save_to_file(&qol_ini_path)?;
                rollback
                    .written_files
                    .push((qol_ini_path, RollbackEntry::RemoveCreated));
                log.push(format!("Created default {}", QOL_INI_FILE_NAME));
                qol_config_version = LATEST_QOL_CONFIG_VERSION;
            } else if prev_qol_config_version < LATEST_QOL_CONFIG_VERSION {
                match PrQolConfig::load_from_file(&qol_ini_path) {
                    Ok(mut cfg) => {
                        if migrate_qol_config(&mut cfg, prev_qol_config_version, &mut log) {
                            let existing = fs::read(&qol_ini_path).map_err(|e| {
                                format_io_error(
                                    "Failed backing up before migration",
                                    &qol_ini_path,
                                    &e,
                                )
                            })?;
                            cfg.save_to_file(&qol_ini_path)?;
                            rollback
                                .written_files
                                .push((qol_ini_path, RollbackEntry::RestoreBytes(existing)));
                        } else {
                            log.push(format!("Preserved existing {}", QOL_INI_FILE_NAME));
                        }
                        qol_config_version = LATEST_QOL_CONFIG_VERSION;
                    }
                    Err(e) => {
                        log.push(format!(
                            "Warning: skipped {} migration (failed to read: {})",
                            QOL_INI_FILE_NAME, e
                        ));
                    }
                }
            } else {
                log.push(format!("Preserved existing {}", QOL_INI_FILE_NAME));
                qol_config_version = LATEST_QOL_CONFIG_VERSION;
            }
        }
        Ok(())
    };

    if let Err(e) = apply_ini_writes() {
        rollback.revert();
        return Err(e);
    }

    // 4b. Refresh managed dxvk.conf in-place if managed DXVK is already installed (e.g. Repair/Update).
    if find_file_ci(game_dir, DLL_D3D9_DXVK).is_some() {
        if let Some(conf_path) = find_file_ci(game_dir, DXVK_CONF_FILE_NAME) {
            if crate::dxvk::is_managed_dxvk_conf(&conf_path) {
                let prev_bytes = fs::read(&conf_path).ok();
                match crate::dxvk::sync_managed_dxvk_conf(game_dir) {
                    Ok(true) => {
                        if let Some(prev) = prev_bytes {
                            rollback
                                .written_files
                                .push((conf_path, RollbackEntry::RestoreBytes(prev)));
                        }
                        log.push(format!("Updated managed {}", DXVK_CONF_FILE_NAME));
                    }
                    Ok(false) => {}
                    Err(e) => {
                        log.push(format!(
                            "Warning: failed updating managed {}: {}",
                            DXVK_CONF_FILE_NAME, e
                        ));
                    }
                }
            }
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
    let openal_version = if components.openal {
        Some(
            payload
                .openal_version
                .clone()
                .filter(|v| !v.trim().is_empty())
                .unwrap_or_else(|| OPENAL_SOFT_VERSION.to_string()),
        )
    } else {
        prev_state
            .as_ref()
            .and_then(|s| s.effective_openal_version().map(str::to_string))
    };
    let dxvk_version = prev_state
        .as_ref()
        .and_then(|s| s.effective_dxvk_version().map(str::to_string));
    let summary_ver = opti_version
        .clone()
        .or_else(|| qol_version.clone())
        .or_else(|| openal_version.clone())
        .or_else(|| dxvk_version.clone())
        .unwrap_or_else(|| payload.version.clone());

    let now_unix = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let new_state = InstalledState {
        schema_version: 2,
        version: summary_ver,
        channel: Some(payload.channel),
        opti_version: opti_version.clone(),
        qol_version: qol_version.clone(),
        openal_version: openal_version.clone(),
        dxvk_version,
        opti_config_version,
        qol_config_version,
        installed_at_unix: now_unix,
        source_desc: payload.source_desc.clone(),
        installed_hashes,
        memory_backup_sha256,
        openal_backup_sha256,
        chained_existing_d3d9,
        chained_d3d9_sha256,
    };
    if let Err(e) = save_state(game_dir, &new_state) {
        rollback.revert();
        return Err(e);
    }
    rollback.commit();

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
    if components.openal {
        summary.push(format!(
            "OpenAL Soft v{} (BF2OpenAL.dll)",
            openal_version.as_deref().unwrap_or(OPENAL_SOFT_VERSION)
        ));
    }
    log.push(format!("Install complete: {}", summary.join(" + ")));

    Ok(log)
}

#[allow(dead_code)]
pub fn uninstall_runtime(game_dir: &Path, purge_config_and_log: bool) -> Result<Vec<String>, String> {
    uninstall_components(game_dir, InstallComponents::ALL, purge_config_and_log)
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
    if !components.opti && !components.qol && !components.openal {
        return Err("No components selected to uninstall.".to_string());
    }
    if let Some(msg) = probe_dir_writable(game_dir).message() {
        return Err(msg.to_string());
    }

    let mut log = Vec::new();
    let mut state = match load_state_result(game_dir) {
        Ok(st) => st,
        Err(w) => {
            log.push(format!("Warning: {}", w));
            None
        }
    };
    let mut state_dirty = false;

    let persist_partial_state = |st_opt: &mut Option<InstalledState>, dirty: bool| {
        if dirty {
            if let Some(st) = st_opt.as_mut() {
                st.version = st
                    .opti_version
                    .clone()
                    .or_else(|| st.qol_version.clone())
                    .or_else(|| st.openal_version.clone())
                    .or_else(|| st.dxvk_version.clone())
                    .unwrap_or_default();
                let _ = save_state(game_dir, st);
            }
        }
    };

    // 1. Uninstall PR Opti (pr_opti.dll + restore stock Memory.dll)
    if components.opti {
        if let Some(p) = find_file_ci(game_dir, DLL_PR_OPTI) {
            remove_file_safe(&p)?;
            log.push(format!("Removed {}", DLL_PR_OPTI));
        }

        let backup_dir = game_dir.join(BACKUP_DIR_NAME);
        let mem_backup_path = backup_dir.join(MEMORY_BACKUP_NAME);
        if mem_backup_path.is_file() {
            if let Some(expected_hash) =
                state.as_ref().and_then(|s| s.memory_backup_sha256.as_deref())
            {
                let actual = sha256_file(&mem_backup_path)
                    .map_err(|e| format_io_error("Failed hashing backup", &mem_backup_path, &e))?;
                if !actual.eq_ignore_ascii_case(expected_hash) {
                    persist_partial_state(&mut state, state_dirty);
                    return Err(
                        "Backup Memory.dll checksum mismatch; refusing to overwrite Memory.dll."
                            .to_string(),
                    );
                }
            }
            let target_mem = resolve_target_path(game_dir, DLL_MEMORY);
            let bytes = fs::read(&mem_backup_path)
                .map_err(|e| format_io_error("Failed reading backup", &mem_backup_path, &e))?;
            if let Err(e) = write_atomic(&target_mem, &bytes) {
                persist_partial_state(&mut state, state_dirty);
                return Err(e);
            }
            let _ = remove_file_safe(&mem_backup_path);
            let _ = fs::remove_dir(&backup_dir);
            log.push("Restored stock Memory.dll from backup".to_string());
        } else if state
            .as_ref()
            .is_some_and(|s| s.installed_hashes.contains_key(DLL_MEMORY))
        {
            log.push("Warning: no stock Memory.dll backup found; left Memory.dll untouched".to_string());
        }

        if purge_config_and_log {
            for name in [INI_FILE_NAME, LOG_FILE_NAME, LOG_PREV_FILE_NAME] {
                if let Some(p) = find_file_ci(game_dir, name) {
                    match remove_file_safe(&p) {
                        Ok(()) => log.push(format!("Removed {}", name)),
                        Err(e) => log.push(format!("Warning: {}", e)),
                    }
                }
            }
        }

        if let Some(st) = state.as_mut() {
            st.opti_version = None;
            st.installed_hashes.remove(DLL_PR_OPTI);
            st.installed_hashes.remove(DLL_MEMORY);
            st.memory_backup_sha256 = None;
            state_dirty = true;
        }
    }

    // 2. Uninstall PR QoL (pr_qol.dll)
    if components.qol {
        if let Some(p) = find_file_ci(game_dir, DLL_PR_QOL) {
            if let Err(e) = remove_file_safe(&p) {
                persist_partial_state(&mut state, state_dirty);
                return Err(e);
            }
            log.push(format!("Removed {}", DLL_PR_QOL));
        }

        if purge_config_and_log {
            for name in [QOL_INI_FILE_NAME, QOL_LOG_FILE_NAME, QOL_LOG_PREV_FILE_NAME] {
                if let Some(p) = find_file_ci(game_dir, name) {
                    match remove_file_safe(&p) {
                        Ok(()) => log.push(format!("Removed {}", name)),
                        Err(e) => log.push(format!("Warning: {}", e)),
                    }
                }
            }
        }

        if let Some(st) = state.as_mut() {
            st.qol_version = None;
            st.installed_hashes.remove(DLL_PR_QOL);
            state_dirty = true;
        }
    }

    // 2b. Uninstall OpenAL Soft (restore stock BF2OpenAL.dll)
    if components.openal {
        let backup_dir = game_dir.join(BACKUP_DIR_NAME);
        let oal_backup_path = backup_dir.join(OPENAL_BACKUP_NAME);
        if oal_backup_path.is_file() {
            if let Some(expected_hash) =
                state.as_ref().and_then(|s| s.openal_backup_sha256.as_deref())
            {
                let actual = sha256_file(&oal_backup_path)
                    .map_err(|e| format_io_error("Failed hashing backup", &oal_backup_path, &e))?;
                if !actual.eq_ignore_ascii_case(expected_hash) {
                    persist_partial_state(&mut state, state_dirty);
                    return Err(
                        "Backup BF2OpenAL.dll checksum mismatch; refusing to overwrite BF2OpenAL.dll."
                            .to_string(),
                    );
                }
            }
            let target_oal = resolve_target_path(game_dir, DLL_BF2_OPENAL);
            let bytes = fs::read(&oal_backup_path)
                .map_err(|e| format_io_error("Failed reading backup", &oal_backup_path, &e))?;
            if let Err(e) = write_atomic(&target_oal, &bytes) {
                persist_partial_state(&mut state, state_dirty);
                return Err(e);
            }
            let _ = remove_file_safe(&oal_backup_path);
            let _ = fs::remove_dir(&backup_dir);
            log.push("Restored stock BF2OpenAL.dll from backup".to_string());
        } else if components == InstallComponents::OPENAL_ONLY {
            return Err(
                "No stock BF2OpenAL.dll backup found in .pr_opti_backup/BF2OpenAL.dll.stock; cannot automatically restore stock Creative BF2OpenAL.dll. Use PRLauncher 'Check Files' to restore it."
                    .to_string(),
            );
        } else if state.as_ref().and_then(|s| s.effective_openal_version()).is_some() {
            log.push("Warning: no stock BF2OpenAL.dll backup found; left BF2OpenAL.dll untouched".to_string());
        }

        if let Some(st) = state.as_mut() {
            st.openal_version = None;
            st.installed_hashes.remove(DLL_BF2_OPENAL);
            st.openal_backup_sha256 = None;
            state_dirty = true;
        }
    }

    // 2c. When uninstalling ALL components, also cleanly uninstall managed DXVK.
    if components == InstallComponents::ALL
        && state
            .as_ref()
            .and_then(|s| s.effective_dxvk_version())
            .is_some()
    {
        if let Some(p) = find_file_ci(game_dir, DLL_D3D9_DXVK) {
            if let Err(e) = remove_file_safe(&p) {
                persist_partial_state(&mut state, state_dirty);
                return Err(e);
            }
            log.push(format!("Removed {}", DLL_D3D9_DXVK));
        }
        if let Some(conf_path) = find_file_ci(game_dir, DXVK_CONF_FILE_NAME) {
            if crate::dxvk::is_managed_dxvk_conf(&conf_path) {
                if let Err(e) = remove_file_safe(&conf_path) {
                    persist_partial_state(&mut state, state_dirty);
                    return Err(e);
                }
                log.push(format!("Removed managed {}", DXVK_CONF_FILE_NAME));
            } else {
                log.push(format!(
                    "Preserved custom {} (not managed by PR Opti Manager)",
                    DXVK_CONF_FILE_NAME
                ));
            }
        }
        if let Some(st) = state.as_mut() {
            st.dxvk_version = None;
            st.installed_hashes.remove(DLL_D3D9_DXVK);
            state_dirty = true;
        }
    }

    // 3. Check whether any component still needs the shared d3d9.dll loader or manager state
    let opti_still_present = find_file_ci(game_dir, DLL_PR_OPTI).is_some();
    let qol_still_present = find_file_ci(game_dir, DLL_PR_QOL).is_some();
    let openal_still_managed = state
        .as_ref()
        .and_then(|s| s.effective_openal_version())
        .is_some();
    let dxvk_still_managed = state
        .as_ref()
        .and_then(|s| s.effective_dxvk_version())
        .is_some();
    let any_d3d9_remaining = opti_still_present || qol_still_present || dxvk_still_managed;

    if !any_d3d9_remaining {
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
                if let Err(e) = remove_file_safe(&d3d9_path) {
                    persist_partial_state(&mut state, state_dirty);
                    return Err(e);
                }
                log.push(format!("Removed {}", DLL_D3D9));
            } else {
                log.push("Kept d3d9.dll (does not match managed loader hash)".to_string());
            }
        }

        if state.as_ref().is_some_and(|s| s.chained_existing_d3d9) {
            if let Some(chain_path) = find_file_ci(game_dir, DLL_D3D9_CHAIN) {
                let target = game_dir.join(DLL_D3D9);
                if !target.exists() {
                    if let Err(e) = rename_safe(&chain_path, &target) {
                        persist_partial_state(&mut state, state_dirty);
                        return Err(e);
                    }
                    log.push(format!("Restored {} -> {}", DLL_D3D9_CHAIN, DLL_D3D9));
                }
            }
        }

        if let Some(st) = state.as_mut() {
            st.installed_hashes.remove(DLL_D3D9);
            st.chained_existing_d3d9 = false;
            st.chained_d3d9_sha256 = None;
        }

        if purge_config_and_log {
            for name in [
                LOADER_LOG_FILE_NAME,
                LOADER_LOG_PREV_FILE_NAME,
                CRASH_LOG_FILE_NAME,
                CRASH_PREV_LOG_FILE_NAME,
                CRASH_DUMP_FILE_NAME,
                CRASH_PREV_DUMP_FILE_NAME,
            ] {
                if let Some(p) = find_file_ci(game_dir, name) {
                    match remove_file_safe(&p) {
                        Ok(()) => log.push(format!("Removed {}", name)),
                        Err(e) => log.push(format!("Warning: {}", e)),
                    }
                }
            }
        }
    }

    if !any_d3d9_remaining && !openal_still_managed && !dxvk_still_managed {
        let state_path = game_dir.join(STATE_FILE_NAME);
        if state_path.is_file() {
            remove_file_safe(&state_path)?;
        }
        let cache_path = game_dir.join(UPDATE_CACHE_FILE_NAME);
        if cache_path.is_file() {
            let _ = remove_file_safe(&cache_path);
        }
    } else if let Some(mut st) = state {
        st.version = st
            .opti_version
            .clone()
            .or_else(|| st.qol_version.clone())
            .or_else(|| st.openal_version.clone())
            .or_else(|| st.dxvk_version.clone())
            .unwrap_or_default();
        save_state(game_dir, &st)?;
        if any_d3d9_remaining {
            log.push(format!(
                "Kept shared {} for remaining component(s)",
                DLL_D3D9
            ));
        }
    }

    log.push("Uninstall complete".to_string());
    Ok(log)
}

enum RollbackEntry {
    RestoreBytes(Vec<u8>),
    RemoveCreated,
}

#[derive(Default)]
struct InstallRollback {
    chained_rename: Option<(PathBuf, PathBuf)>, // (chain_path, original_d3d9_path)
    chain_upgrade_backup: Option<(PathBuf, PathBuf, PathBuf)>, // (backup_path, chain_path, orig_d3d9_path)
    written_files: Vec<(PathBuf, RollbackEntry)>,
}

impl InstallRollback {
    fn commit(&mut self) {
        if let Some((backup_path, _, _)) = self.chain_upgrade_backup.take() {
            let _ = remove_file_safe(&backup_path);
        }
        self.chained_rename = None;
        self.written_files.clear();
    }

    fn revert(&mut self) {
        for (path, entry) in self.written_files.drain(..).rev() {
            match entry {
                RollbackEntry::RestoreBytes(bytes) => {
                    let _ = write_atomic(&path, &bytes);
                }
                RollbackEntry::RemoveCreated => {
                    let _ = remove_file_safe(&path);
                }
            }
        }
        if let Some((backup_path, chain_path, orig_path)) = self.chain_upgrade_backup.take() {
            if chain_path.is_file() && !orig_path.exists() {
                let _ = rename_safe(&chain_path, &orig_path);
            }
            if backup_path.is_file() && !chain_path.exists() {
                let _ = rename_safe(&backup_path, &chain_path);
            }
        }
        if let Some((chain_path, orig_path)) = self.chained_rename.take() {
            if chain_path.is_file() && !orig_path.exists() {
                let _ = rename_safe(&chain_path, &orig_path);
            }
        }
    }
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
            (DLL_D3D9, b"loader-d3d9-v1".as_slice()),
        ] {
            dll_bytes.insert(name.to_string(), content.to_vec());
            dll_hashes.insert(name.to_string(), sha256_bytes(content));
        }

        let payload = StagedPayload {
            version: "0.1.0".to_string(),
            qol_version: None,
            openal_version: None,
            channel: ReleaseChannel::Stable,
            source_desc: "test".to_string(),
            dll_bytes,
            dll_hashes,
        };

        // Install PR Opti only -> leaves stock Memory.dll completely untouched on disk
        let log = install_components(&dir, &payload, InstallComponents::OPTI_ONLY, &[], true).unwrap();
        assert!(!log.is_empty());
        assert_eq!(fs::read(dir.join("d3d9_chain.dll")).unwrap(), b"reshade-d3d9-bytes");
        assert_eq!(fs::read(dir.join("d3d9.dll")).unwrap(), b"loader-d3d9-v1");
        assert_eq!(fs::read(dir.join("Memory.dll")).unwrap(), b"stock-memory-bytes");
        assert!(!dir.join(BACKUP_DIR_NAME).join(MEMORY_BACKUP_NAME).exists());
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

        // Uninstall restores original ReShade d3d9.dll and keeps stock Memory.dll intact
        uninstall_runtime(&dir, true).unwrap();
        assert_eq!(fs::read(dir.join("Memory.dll")).unwrap(), b"stock-memory-bytes");
        assert_eq!(fs::read(dir.join("d3d9.dll")).unwrap(), b"reshade-d3d9-bytes");
        assert!(!dir.join("d3d9_chain.dll").exists());
        assert!(!dir.join("pr_opti.dll").exists());
        assert!(!dir.join("pr_opti.ini").exists());

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn upgrade_from_legacy_custom_memory_restores_stock() {
        let dir = make_temp_dir("legacy_memory_migration");
        fs::write(dir.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir.join("RendDX9.dll"), b"fake-rend").unwrap();
        fs::write(dir.join("Memory.dll"), b"legacy-custom-memory-dll").unwrap();
        fs::write(dir.join("pr_opti.dll"), b"opti-v130").unwrap();
        fs::write(dir.join("d3d9.dll"), b"loader-d3d9-PR_OPTI_REAL_D3D9").unwrap();

        let backup_dir = dir.join(BACKUP_DIR_NAME);
        fs::create_dir_all(&backup_dir).unwrap();
        fs::write(backup_dir.join(MEMORY_BACKUP_NAME), b"stock-memory-bytes").unwrap();

        let mut legacy_hashes = BTreeMap::new();
        legacy_hashes.insert(DLL_PR_OPTI.to_string(), sha256_bytes(b"opti-v130"));
        legacy_hashes.insert(
            DLL_MEMORY.to_string(),
            sha256_bytes(b"legacy-custom-memory-dll"),
        );
        legacy_hashes.insert(
            DLL_D3D9.to_string(),
            sha256_bytes(b"loader-d3d9-PR_OPTI_REAL_D3D9"),
        );
        let legacy_state = InstalledState {
            schema_version: 2,
            version: "1.3.0".to_string(),
            channel: Some(ReleaseChannel::Stable),
            opti_version: Some("1.3.0".to_string()),
            qol_version: None,
            openal_version: None,
            dxvk_version: None,
            opti_config_version: 0,
            qol_config_version: 0,
            installed_at_unix: 1,
            source_desc: "legacy".to_string(),
            installed_hashes: legacy_hashes,
            memory_backup_sha256: Some(sha256_bytes(b"stock-memory-bytes")),
            openal_backup_sha256: None,
            chained_existing_d3d9: false,
            chained_d3d9_sha256: None,
        };
        save_state(&dir, &legacy_state).unwrap();

        let mut dll_bytes = BTreeMap::new();
        let mut dll_hashes = BTreeMap::new();
        for (name, content) in [
            (DLL_PR_OPTI, b"opti-v131-runtime-mem".as_slice()),
            (DLL_D3D9, b"loader-d3d9-PR_OPTI_REAL_D3D9".as_slice()),
        ] {
            dll_bytes.insert(name.to_string(), content.to_vec());
            dll_hashes.insert(name.to_string(), sha256_bytes(content));
        }
        let payload = StagedPayload {
            version: "1.3.1".to_string(),
            qol_version: None,
            openal_version: None,
            channel: ReleaseChannel::Stable,
            source_desc: "test".to_string(),
            dll_bytes,
            dll_hashes,
        };

        install_components(&dir, &payload, InstallComponents::OPTI_ONLY, &[], true).unwrap();
        assert_eq!(fs::read(dir.join("Memory.dll")).unwrap(), b"stock-memory-bytes");
        assert!(!backup_dir.join(MEMORY_BACKUP_NAME).exists());
        let st = load_state(&dir).unwrap();
        assert!(st.memory_backup_sha256.is_none());
        assert!(!st.installed_hashes.contains_key(DLL_MEMORY));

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
            openal_version: None,
            channel: ReleaseChannel::Stable,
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
        assert_eq!(st1.qol_config_version, LATEST_QOL_CONFIG_VERSION);

        // 2. Add PR Opti on top -> both tracked with independent versions; stock Memory.dll stays untouched
        install_components(&dir, &payload, InstallComponents::OPTI_ONLY, &[], true).unwrap();
        assert!(dir.join("pr_opti.dll").is_file());
        assert!(dir.join("pr_qol.dll").is_file());
        assert_eq!(fs::read(dir.join("Memory.dll")).unwrap(), b"stock-memory-bytes");
        let st2 = load_state(&dir).unwrap();
        assert_eq!(st2.effective_opti_version(), Some("1.0.0a"));
        assert_eq!(st2.effective_qol_version(), Some("0.1.0"));

        // 3. Uninstall PR Opti ONLY -> leaves stock Memory.dll untouched, keeps d3d9.dll + pr_qol.dll!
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
            openal_version: None,
            channel: ReleaseChannel::Stable,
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

    #[test]
    fn openal_soft_install_and_restore_stock_round_trip() {
        let dir = make_temp_dir("openal_roundtrip");
        fs::write(dir.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir.join("RendDX9.dll"), b"fake-rend").unwrap();
        fs::write(dir.join("BF2OpenAL.dll"), b"stock-creative-openal").unwrap();

        let mut dll_bytes = BTreeMap::new();
        let mut dll_hashes = BTreeMap::new();
        let oal_bytes = b"openal-soft-1.25.2-alcResetDeviceSOFT".as_slice();
        dll_bytes.insert(DLL_BF2_OPENAL.to_string(), oal_bytes.to_vec());
        dll_hashes.insert(DLL_BF2_OPENAL.to_string(), sha256_bytes(oal_bytes));

        let payload = StagedPayload {
            version: "1.0.0a".to_string(),
            qol_version: None,
            openal_version: Some("1.26.0".to_string()),
            channel: ReleaseChannel::Stable,
            source_desc: "test".to_string(),
            dll_bytes,
            dll_hashes,
        };

        // Install OpenAL Soft ONLY -> does not require or write d3d9.dll or Memory.dll
        install_components(&dir, &payload, InstallComponents::OPENAL_ONLY, &[], true).unwrap();
        assert_eq!(fs::read(dir.join("BF2OpenAL.dll")).unwrap(), oal_bytes);
        assert!(!dir.join("d3d9.dll").exists());
        assert!(dir.join(BACKUP_DIR_NAME).join(OPENAL_BACKUP_NAME).is_file());
        let rep = inspect_install(&dir, None);
        assert!(rep.check.bf2openal_is_openal_soft);
        assert!(matches!(
            rep.openal_health,
            ComponentHealth::UpToDate { ref version } if version == "1.26.0"
        ));

        // Uninstall restores stock Creative BF2OpenAL.dll and removes backup/state
        uninstall_components(&dir, InstallComponents::OPENAL_ONLY, false).unwrap();
        assert_eq!(fs::read(dir.join("BF2OpenAL.dll")).unwrap(), b"stock-creative-openal");
        assert!(!dir.join(BACKUP_DIR_NAME).join(OPENAL_BACKUP_NAME).exists());
        assert!(load_state(&dir).is_none());

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn default_install_payload_includes_openal_and_uninstall_restores_both() {
        let dir = make_temp_dir("full_default_with_openal");
        fs::write(dir.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir.join("RendDX9.dll"), b"fake-rend").unwrap();
        fs::write(dir.join("Memory.dll"), b"stock-memory-bytes").unwrap();
        fs::write(dir.join("BF2OpenAL.dll"), b"stock-creative-openal").unwrap();

        let mut dll_bytes = BTreeMap::new();
        let mut dll_hashes = BTreeMap::new();
        for (name, content) in [
            (DLL_PR_OPTI, b"opti-v1".as_slice()),
            (DLL_PR_QOL, b"qol-v041".as_slice()),
            (DLL_MEMORY, b"new-memory-v1".as_slice()),
            (DLL_D3D9, b"loader-d3d9-PR_OPTI_REAL_D3D9".as_slice()),
            (DLL_BF2_OPENAL, b"openal-soft-1.25.2-alcResetDeviceSOFT".as_slice()),
        ] {
            dll_bytes.insert(name.to_string(), content.to_vec());
            dll_hashes.insert(name.to_string(), sha256_bytes(content));
        }

        let payload = StagedPayload {
            version: "1.2.1".to_string(),
            qol_version: Some("0.4.1".to_string()),
            openal_version: None,
            channel: ReleaseChannel::Stable,
            source_desc: "test".to_string(),
            dll_bytes,
            dll_hashes,
        };

        install_payload(&dir, &payload, &[], true).unwrap();
        assert_eq!(fs::read(dir.join("Memory.dll")).unwrap(), b"stock-memory-bytes");
        assert_eq!(
            fs::read(dir.join("BF2OpenAL.dll")).unwrap(),
            b"openal-soft-1.25.2-alcResetDeviceSOFT"
        );
        assert!(!dir.join(BACKUP_DIR_NAME).join(MEMORY_BACKUP_NAME).exists());
        assert!(dir.join(BACKUP_DIR_NAME).join(OPENAL_BACKUP_NAME).is_file());

        let rep = inspect_install(&dir, None);
        assert!(matches!(rep.opti_health, ComponentHealth::UpToDate { .. }));
        assert!(matches!(rep.qol_health, ComponentHealth::UpToDate { .. }));
        assert!(matches!(rep.openal_health, ComponentHealth::UpToDate { .. }));

        uninstall_runtime(&dir, true).unwrap();
        assert_eq!(fs::read(dir.join("Memory.dll")).unwrap(), b"stock-memory-bytes");
        assert_eq!(fs::read(dir.join("BF2OpenAL.dll")).unwrap(), b"stock-creative-openal");
        assert!(!dir.join(BACKUP_DIR_NAME).exists());
        assert!(load_state(&dir).is_none());

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn qol_config_migration_flips_flags_once_and_preserves_other_settings() {
        let dir = make_temp_dir("qol_migrate_v2");
        fs::write(dir.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir.join("RendDX9.dll"), b"fake-rend").unwrap();
        fs::write(
            dir.join(QOL_INI_FILE_NAME),
            "fix_remote_soldier_interp = 0\nfix_remote_turret_interp = 0\nraw_input = 0\nanisotropy = 4\nextra_flag = 7\n",
        )
        .unwrap();

        let mut dll_bytes = BTreeMap::new();
        let mut dll_hashes = BTreeMap::new();
        for (name, content) in [
            (DLL_PR_QOL, b"qol-v052".as_slice()),
            (DLL_D3D9, b"loader-d3d9-PR_OPTI_REAL_D3D9".as_slice()),
        ] {
            dll_bytes.insert(name.to_string(), content.to_vec());
            dll_hashes.insert(name.to_string(), sha256_bytes(content));
        }
        let payload = StagedPayload {
            version: "1.4.4".to_string(),
            qol_version: Some("0.5.2".to_string()),
            openal_version: None,
            channel: ReleaseChannel::Stable,
            source_desc: "test".to_string(),
            dll_bytes,
            dll_hashes,
        };

        // Pre-v1 install: migrations v1 + v2 enable both soldier & turret interp and keep all other settings
        let log1 = install_components(&dir, &payload, InstallComponents::QOL_ONLY, &[], true).unwrap();
        assert!(log1.iter().any(|l| l.contains("Migrated pr_qol.ini (v1)")));
        assert!(log1.iter().any(|l| l.contains("Migrated pr_qol.ini (v2)")));
        let cfg1 = PrQolConfig::load_from_file(&dir.join(QOL_INI_FILE_NAME)).unwrap();
        assert!(cfg1.fix_remote_soldier_interp);
        assert!(cfg1.fix_remote_turret_interp);
        assert!(!cfg1.raw_input);
        assert_eq!(cfg1.anisotropy, 4);
        assert_eq!(cfg1.extra_lines, vec!["extra_flag = 7".to_string()]);
        assert_eq!(load_state(&dir).unwrap().qol_config_version, LATEST_QOL_CONFIG_VERSION);

        // User turns both back off manually; subsequent update at latest version must respect the choice
        let mut user_cfg = cfg1;
        user_cfg.fix_remote_soldier_interp = false;
        user_cfg.fix_remote_turret_interp = false;
        user_cfg.save_to_file(&dir.join(QOL_INI_FILE_NAME)).unwrap();

        let log2 = install_components(&dir, &payload, InstallComponents::QOL_ONLY, &[], true).unwrap();
        assert!(!log2.iter().any(|l| l.contains("Migrated pr_qol.ini")));
        let cfg2 = PrQolConfig::load_from_file(&dir.join(QOL_INI_FILE_NAME)).unwrap();
        assert!(!cfg2.fix_remote_soldier_interp);
        assert!(!cfg2.fix_remote_turret_interp);
        assert!(!cfg2.raw_input);
        assert_eq!(cfg2.anisotropy, 4);

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn corrupt_state_populates_warning_and_openal_uninstall_without_backup_errors() {
        let dir = make_temp_dir("corrupt_state_and_oal");
        fs::write(dir.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir.join("RendDX9.dll"), b"fake-rend").unwrap();
        fs::write(dir.join(STATE_FILE_NAME), b"{broken json").unwrap();

        let rep = inspect_install(&dir, None);
        assert!(rep.state.is_none());
        assert!(rep
            .state_warning
            .as_deref()
            .is_some_and(|w| w.contains("Corrupted manager state")));

        let err = uninstall_components(&dir, InstallComponents::OPENAL_ONLY, false)
            .expect_err("OPENAL_ONLY uninstall without backup must error");
        assert!(err.contains("No stock BF2OpenAL.dll backup found"));

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn ini_write_failure_rolls_back_dlls_and_d3d9_chain() {
        let dir = make_temp_dir("ini_rollback");
        fs::write(dir.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir.join("RendDX9.dll"), b"fake-rend").unwrap();
        fs::write(dir.join("d3d9.dll"), b"reshade-d3d9-bytes").unwrap();
        // Create a directory named `pr_opti.ini` so Step 4 saving `pr_opti.ini` fails cleanly.
        fs::create_dir(dir.join(INI_FILE_NAME)).unwrap();

        let mut dll_bytes = BTreeMap::new();
        let mut dll_hashes = BTreeMap::new();
        for (name, content) in [
            (DLL_PR_OPTI, b"opti-v1".as_slice()),
            (DLL_D3D9, b"loader-d3d9-PR_OPTI_REAL_D3D9".as_slice()),
        ] {
            dll_bytes.insert(name.to_string(), content.to_vec());
            dll_hashes.insert(name.to_string(), sha256_bytes(content));
        }
        let payload = StagedPayload {
            version: "1.0.0".to_string(),
            qol_version: None,
            openal_version: None,
            channel: ReleaseChannel::Stable,
            source_desc: "test".to_string(),
            dll_bytes,
            dll_hashes,
        };

        assert!(install_components(&dir, &payload, InstallComponents::OPTI_ONLY, &[], true).is_err());
        // Rollback must have removed pr_opti.dll and restored original third-party d3d9.dll!
        assert!(!dir.join(DLL_PR_OPTI).exists());
        assert!(!dir.join(DLL_D3D9_CHAIN).exists());
        assert_eq!(fs::read(dir.join(DLL_D3D9)).unwrap(), b"reshade-d3d9-bytes");
        assert!(!dir.join(STATE_FILE_NAME).exists());

        let _ = fs::remove_dir_all(&dir);
    }

    fn make_fake_pe(marker: &[u8]) -> Vec<u8> {
        let mut buf = vec![0u8; 0x80];
        buf[0..2].copy_from_slice(b"MZ");
        let pe_off: u32 = 0x40;
        buf[0x3C..0x40].copy_from_slice(&pe_off.to_le_bytes());
        buf[0x40..0x44].copy_from_slice(b"PE\0\0");
        buf[0x44..0x46].copy_from_slice(&0x014Cu16.to_le_bytes());
        buf.extend_from_slice(marker);
        buf
    }

    #[test]
    fn reshade_upgrade_over_chained_d3d9_and_conflict_rejection() {
        let dir = make_temp_dir("reshade_upgrade");
        fs::write(dir.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir.join("RendDX9.dll"), b"fake-rend").unwrap();

        let old_reshade = make_fake_pe(b"ReShadeVersion 6.0.0 old");
        let new_reshade = make_fake_pe(b"ReShadeVersion 6.5.0 new");
        fs::write(dir.join(DLL_D3D9_CHAIN), &old_reshade).unwrap();
        fs::write(dir.join(DLL_D3D9), &new_reshade).unwrap();

        let mut dll_bytes = BTreeMap::new();
        let mut dll_hashes = BTreeMap::new();
        for (name, content) in [
            (DLL_PR_OPTI, b"opti-v1".as_slice()),
            (DLL_D3D9, b"loader-d3d9-PR_OPTI_REAL_D3D9".as_slice()),
        ] {
            dll_bytes.insert(name.to_string(), content.to_vec());
            dll_hashes.insert(name.to_string(), sha256_bytes(content));
        }
        let payload = StagedPayload {
            version: "1.0.0".to_string(),
            qol_version: None,
            openal_version: None,
            channel: ReleaseChannel::Stable,
            source_desc: "test".to_string(),
            dll_bytes,
            dll_hashes,
        };

        let log = install_components(&dir, &payload, InstallComponents::OPTI_ONLY, &[], true).unwrap();
        assert!(log
            .iter()
            .any(|l| l.contains("Updated chained ReShade d3d9_chain.dll from newer d3d9.dll")));
        assert_eq!(fs::read(dir.join(DLL_D3D9_CHAIN)).unwrap(), new_reshade);
        assert_eq!(
            fs::read(dir.join(DLL_D3D9)).unwrap(),
            b"loader-d3d9-PR_OPTI_REAL_D3D9"
        );
        let st = load_state(&dir).unwrap();
        assert!(st.chained_existing_d3d9);
        assert_eq!(
            st.chained_d3d9_sha256.as_deref(),
            Some(sha256_bytes(&new_reshade).as_str())
        );
        // No leftover .bak file
        let has_bak = fs::read_dir(&dir)
            .unwrap()
            .flatten()
            .any(|e| e.file_name().to_string_lossy().ends_with(".bak"));
        assert!(!has_bak);

        // Non-ReShade conflict must still error and preserve both files
        let dir2 = make_temp_dir("reshade_conflict");
        fs::write(dir2.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir2.join("RendDX9.dll"), b"fake-rend").unwrap();
        let non_reshade = make_fake_pe(b"some-other-d3d9-wrapper");
        fs::write(dir2.join(DLL_D3D9_CHAIN), &old_reshade).unwrap();
        fs::write(dir2.join(DLL_D3D9), &non_reshade).unwrap();
        let err = install_components(&dir2, &payload, InstallComponents::OPTI_ONLY, &[], true)
            .expect_err("non-ReShade conflict must fail");
        assert!(err.contains("already exists"));
        assert_eq!(fs::read(dir2.join(DLL_D3D9_CHAIN)).unwrap(), old_reshade);
        assert_eq!(fs::read(dir2.join(DLL_D3D9)).unwrap(), non_reshade);

        // Rollback on failure during ReShade upgrade restores both old chain and new d3d9.dll
        let dir3 = make_temp_dir("reshade_upgrade_rollback");
        fs::write(dir3.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir3.join("RendDX9.dll"), b"fake-rend").unwrap();
        fs::write(dir3.join(DLL_D3D9_CHAIN), &old_reshade).unwrap();
        fs::write(dir3.join(DLL_D3D9), &new_reshade).unwrap();
        fs::create_dir(dir3.join(INI_FILE_NAME)).unwrap();
        assert!(install_components(&dir3, &payload, InstallComponents::OPTI_ONLY, &[], true).is_err());
        assert_eq!(fs::read(dir3.join(DLL_D3D9_CHAIN)).unwrap(), old_reshade);
        assert_eq!(fs::read(dir3.join(DLL_D3D9)).unwrap(), new_reshade);

        let _ = fs::remove_dir_all(&dir);
        let _ = fs::remove_dir_all(&dir2);
        let _ = fs::remove_dir_all(&dir3);
    }

    #[test]
    fn partial_uninstall_keeps_d3d9_while_dxvk_managed_then_dxvk_uninstall_cleans_up() {
        let dir = make_temp_dir("partial_uninstall_dxvk");
        fs::write(dir.join("PRBF2.exe"), b"fake-exe").unwrap();
        fs::write(dir.join("RendDX9.dll"), b"fake-rend").unwrap();
        let reshade = make_fake_pe(b"ReShadeVersion 6.0.0");
        fs::write(dir.join(DLL_D3D9), &reshade).unwrap();

        let mut dll_bytes = BTreeMap::new();
        let mut dll_hashes = BTreeMap::new();
        for (name, content) in [
            (DLL_PR_OPTI, b"opti-v1".as_slice()),
            (DLL_PR_QOL, b"qol-v1".as_slice()),
            (DLL_D3D9, b"loader-d3d9-PR_OPTI_REAL_D3D9".as_slice()),
        ] {
            dll_bytes.insert(name.to_string(), content.to_vec());
            dll_hashes.insert(name.to_string(), sha256_bytes(content));
        }
        let payload = StagedPayload {
            version: "1.0.0".to_string(),
            qol_version: Some("1.0.0".to_string()),
            openal_version: None,
            channel: ReleaseChannel::Stable,
            source_desc: "test".to_string(),
            dll_bytes,
            dll_hashes,
        };
        install_components(&dir, &payload, InstallComponents::BOTH, &[], true).unwrap();

        let dxvk_dll = make_fake_pe(b"d3d9.maxFrameLatency");
        let dxvk_hash = sha256_bytes(&dxvk_dll);
        crate::dxvk::install_dxvk_bytes(&dir, &dxvk_dll, &dxvk_hash, "2.7.1", &[], true).unwrap();

        // Uninstall PR Opti & PR QoL individually while DXVK is managed: loader must stay!
        uninstall_components(&dir, InstallComponents::OPTI_ONLY, false).unwrap();
        assert!(dir.join(DLL_D3D9).is_file());
        uninstall_components(&dir, InstallComponents::QOL_ONLY, false).unwrap();
        assert!(dir.join(DLL_D3D9).is_file());
        assert!(dir.join(DLL_D3D9_DXVK).is_file());
        assert!(load_state(&dir).is_some());

        // Now uninstall DXVK: removes d3d9_dxvk.dll, managed dxvk.conf, loader d3d9.dll, restores chain, removes state
        crate::dxvk::uninstall_dxvk(&dir).unwrap();
        assert!(!dir.join(DLL_D3D9_DXVK).exists());
        assert!(!dir.join(DXVK_CONF_FILE_NAME).exists());
        assert!(!dir.join(DLL_D3D9_CHAIN).exists());
        assert_eq!(fs::read(dir.join(DLL_D3D9)).unwrap(), reshade);
        assert!(load_state(&dir).is_none());

        let _ = fs::remove_dir_all(&dir);
    }
}
