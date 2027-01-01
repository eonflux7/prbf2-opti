use std::collections::BTreeSet;
use std::fs;
use std::path::{Path, PathBuf};

use crate::constants::{
    DLL_BF2_OPENAL, DLL_D3D9, DLL_D3D9_CHAIN, DLL_D3D9_DXVK, DLL_MEMORY, DLL_PR_OPTI, DLL_PR_QOL,
    DXVK_CONF_FILE_NAME, KNOWN_GAME_VERSIONS,
};
use crate::hash::sha256_file;
use crate::manifest::CompatibleTarget;

#[derive(Debug, Clone)]
pub struct GameBinaryCheck {
    pub valid_dir: bool,
    pub prbf2_exe_sha256: Option<String>,
    pub renddx9_sha256: Option<String>,
    pub memory_dll_sha256: Option<String>,
    pub pr_opti_dll_sha256: Option<String>,
    pub pr_qol_dll_sha256: Option<String>,
    pub d3d9_dll_sha256: Option<String>,
    pub d3d9_is_propti_loader: bool,
    pub d3d9_chain_present: bool,
    pub d3d9_chain_is_reshade: bool,
    pub d3d9_chain_is_dxvk: bool,
    pub d3d9_dxvk_dll_sha256: Option<String>,
    pub dxvk_conf_present: bool,
    pub bf2openal_dll_sha256: Option<String>,
    pub is_stock_bf2openal_dll: bool,
    pub bf2openal_is_openal_soft: bool,
    pub matched_version_label: Option<String>,
    pub is_stock_memory_dll: bool,
}

impl GameBinaryCheck {
    pub fn is_compatible(&self) -> bool {
        self.valid_dir && self.matched_version_label.is_some()
    }
}

/// Find a file inside `dir` with exact match first, falling back to ASCII case-insensitive match.
pub fn find_file_ci(dir: &Path, filename: &str) -> Option<PathBuf> {
    let direct = dir.join(filename);
    if direct.is_file() {
        return Some(direct);
    }
    let entries = fs::read_dir(dir).ok()?;
    for entry in entries.flatten() {
        if let Some(name) = entry.file_name().to_str() {
            if name.eq_ignore_ascii_case(filename) && entry.path().is_file() {
                return Some(entry.path());
            }
        }
    }
    None
}

pub fn is_pr_install_dir(dir: &Path) -> bool {
    dir.is_dir()
        && find_file_ci(dir, "PRBF2.exe").is_some()
        && find_file_ci(dir, "RendDX9.dll").is_some()
}

pub fn inspect_game_dir(dir: &Path, extra_targets: &[CompatibleTarget]) -> GameBinaryCheck {
    let prbf2_exe_path = find_file_ci(dir, "PRBF2.exe");
    let renddx9_path = find_file_ci(dir, "RendDX9.dll");
    let valid_dir = prbf2_exe_path.is_some() && renddx9_path.is_some();

    let prbf2_exe_sha256 = prbf2_exe_path.as_deref().and_then(|p| sha256_file(p).ok());
    let renddx9_sha256 = renddx9_path.as_deref().and_then(|p| sha256_file(p).ok());
    let memory_dll_sha256 = find_file_ci(dir, DLL_MEMORY)
        .as_deref()
        .and_then(|p| sha256_file(p).ok());
    let pr_opti_dll_sha256 = find_file_ci(dir, DLL_PR_OPTI)
        .as_deref()
        .and_then(|p| sha256_file(p).ok());
    let pr_qol_dll_sha256 = find_file_ci(dir, DLL_PR_QOL)
        .as_deref()
        .and_then(|p| sha256_file(p).ok());
    let d3d9_path = find_file_ci(dir, DLL_D3D9);
    let d3d9_dll_sha256 = d3d9_path.as_deref().and_then(|p| sha256_file(p).ok());
    let d3d9_is_propti_loader = d3d9_path
        .as_deref()
        .is_some_and(is_propti_d3d9_loader_file);
    let d3d9_chain_path = find_file_ci(dir, DLL_D3D9_CHAIN);
    let d3d9_chain_present = d3d9_chain_path.is_some();
    let d3d9_chain_is_reshade = d3d9_chain_path
        .as_deref()
        .is_some_and(is_reshade_dll_file);
    let d3d9_chain_is_dxvk = d3d9_chain_path
        .as_deref()
        .is_some_and(is_dxvk_dll_file);
    let d3d9_dxvk_dll_sha256 = find_file_ci(dir, DLL_D3D9_DXVK)
        .as_deref()
        .and_then(|p| sha256_file(p).ok());
    let dxvk_conf_present = find_file_ci(dir, DXVK_CONF_FILE_NAME).is_some();
    let bf2openal_path = find_file_ci(dir, DLL_BF2_OPENAL);
    let bf2openal_dll_sha256 = bf2openal_path.as_deref().and_then(|p| sha256_file(p).ok());
    let is_stock_bf2openal_dll = bf2openal_dll_sha256.as_deref().is_some_and(|h| {
        KNOWN_GAME_VERSIONS
            .iter()
            .any(|v| v.stock_bf2openal_dll_sha256.eq_ignore_ascii_case(h))
    });
    let bf2openal_is_openal_soft = bf2openal_path
        .as_deref()
        .is_some_and(is_openal_soft_file);

    let mut matched_version_label = None;
    if let (Some(exe_h), Some(rend_h)) = (&prbf2_exe_sha256, &renddx9_sha256) {
        for t in extra_targets {
            if t.prbf2_exe_sha256.eq_ignore_ascii_case(exe_h)
                && t.renddx9_dll_sha256.eq_ignore_ascii_case(rend_h)
            {
                matched_version_label = Some(t.label.clone());
                break;
            }
        }
        if matched_version_label.is_none() {
            for v in KNOWN_GAME_VERSIONS {
                if v.prbf2_exe_sha256.eq_ignore_ascii_case(exe_h)
                    && v.renddx9_dll_sha256.eq_ignore_ascii_case(rend_h)
                {
                    matched_version_label = Some(v.label.to_string());
                    break;
                }
            }
        }
    }

    let is_stock_memory_dll = memory_dll_sha256.as_deref().is_some_and(|h| {
        KNOWN_GAME_VERSIONS
            .iter()
            .any(|v| v.stock_memory_dll_sha256.eq_ignore_ascii_case(h))
    });

    GameBinaryCheck {
        valid_dir,
        prbf2_exe_sha256,
        renddx9_sha256,
        memory_dll_sha256,
        pr_opti_dll_sha256,
        pr_qol_dll_sha256,
        d3d9_dll_sha256,
        d3d9_is_propti_loader,
        d3d9_chain_present,
        d3d9_chain_is_reshade,
        d3d9_chain_is_dxvk,
        d3d9_dxvk_dll_sha256,
        dxvk_conf_present,
        bf2openal_dll_sha256,
        is_stock_bf2openal_dll,
        bf2openal_is_openal_soft,
        matched_version_label,
        is_stock_memory_dll,
    }
}

/// Read up to `max_bytes` of a file for binary signature inspection without risking unbounded memory usage.
fn read_capped_bytes(path: &Path, max_bytes: u64) -> Option<Vec<u8>> {
    use std::io::Read;
    let file = fs::File::open(path).ok()?;
    let mut buf = Vec::new();
    file.take(max_bytes).read_to_end(&mut buf).ok()?;
    Some(buf)
}

const MAX_SIGNATURE_SCAN_BYTES: u64 = 32 * 1024 * 1024;
const MAX_RESHADE_SCAN_BYTES: u64 = 64 * 1024 * 1024;

/// Check whether a byte slice begins with a valid PE header (`MZ` + `e_lfanew` -> `PE\0\0`).
fn has_valid_pe_header(bytes: &[u8]) -> bool {
    if bytes.len() < 0x40 || &bytes[0..2] != b"MZ" {
        return false;
    }
    let e_lfanew = u32::from_le_bytes([bytes[0x3C], bytes[0x3D], bytes[0x3E], bytes[0x3F]]) as usize;
    e_lfanew
        .checked_add(4)
        .is_some_and(|end| end <= bytes.len() && &bytes[e_lfanew..end] == b"PE\0\0")
}

/// Detect whether a DLL file is ReShade 4.x/5.x/6.x (valid PE header + ReShade markers, excluding PR Opti loader).
pub fn is_reshade_dll_file(path: &Path) -> bool {
    let Some(bytes) = read_capped_bytes(path, MAX_RESHADE_SCAN_BYTES) else {
        return false;
    };
    if !has_valid_pe_header(&bytes) || bytes_contain(&bytes, b"PR_OPTI_REAL_D3D9") {
        return false;
    }
    let has_reshade_5_plus = bytes_contain(&bytes, b"ReShadeVersion")
        || bytes_contain(&bytes, b"ReShadeRegisterAddon")
        || bytes_contain(&bytes, b"ReShadeLogMessage");
    let has_reshade_4_multi_api = bytes_contain(&bytes, b"Direct3DCreate9")
        && bytes_contain(&bytes, b"D3D11CreateDevice")
        && bytes_contain(&bytes, b"CreateDXGIFactory")
        && bytes_contain(&bytes, b"wglCreateContext");
    has_reshade_5_plus || has_reshade_4_multi_api
}

/// Detect whether a DLL file is DXVK (valid PE header + DXVK D3D9/Vulkan markers).
pub fn is_dxvk_dll_file(path: &Path) -> bool {
    let Some(bytes) = read_capped_bytes(path, MAX_RESHADE_SCAN_BYTES) else {
        return false;
    };
    has_valid_pe_header(&bytes)
        && (bytes_contain(&bytes, b"d3d9.maxFrameLatency")
            || (bytes_contain(&bytes, b"DXVK") && bytes_contain(&bytes, b"vkCreateInstance")))
}

/// Detect whether a `d3d9.dll` file is any build of PR Opti's own loader shim (so we never chain it to itself).
pub fn is_propti_d3d9_loader_file(path: &Path) -> bool {
    let Some(bytes) = read_capped_bytes(path, MAX_SIGNATURE_SCAN_BYTES) else {
        return false;
    };
    bytes_contain(&bytes, b"PR_OPTI_REAL_D3D9") || bytes_contain(&bytes, b"PrOpti_Init")
}

/// Detect whether `BF2OpenAL.dll` is OpenAL Soft (exports `alcResetDeviceSOFT` / `ALC_SOFT_HRTF`).
pub fn is_openal_soft_file(path: &Path) -> bool {
    let Some(bytes) = read_capped_bytes(path, MAX_SIGNATURE_SCAN_BYTES) else {
        return false;
    };
    bytes_contain(&bytes, b"alcResetDeviceSOFT") || bytes_contain(&bytes, b"ALC_SOFT_HRTF")
}

fn bytes_contain(haystack: &[u8], needle: &[u8]) -> bool {
    if needle.is_empty() || needle.len() > haystack.len() {
        return false;
    }
    haystack.windows(needle.len()).any(|w| w == needle)
}

/// Auto-detect candidate Project Reality: BF2 installation directories on Windows and Linux.
pub fn discover_pr_installs() -> Vec<PathBuf> {
    let mut candidates = BTreeSet::new();

    #[cfg(windows)]
    {
        discover_windows(&mut candidates);
    }

    #[cfg(not(windows))]
    {
        discover_linux(&mut candidates);
    }

    candidates
        .into_iter()
        .filter(|p| is_pr_install_dir(p))
        .collect()
}

#[cfg(windows)]
fn discover_windows(out: &mut BTreeSet<PathBuf>) {
    use winreg::enums::*;
    use winreg::RegKey;

    let roots = [
        (HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Project Reality\PRBF2"),
        (HKEY_LOCAL_MACHINE, r"SOFTWARE\Project Reality\PRBF2"),
        (HKEY_CURRENT_USER, r"SOFTWARE\Project Reality\PRBF2"),
        (
            HKEY_LOCAL_MACHINE,
            r"SOFTWARE\WOW6432Node\Microsoft\Windows\CurrentVersion\Uninstall\Project Reality: BF2",
        ),
        (
            HKEY_LOCAL_MACHINE,
            r"SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\Project Reality: BF2",
        ),
    ];

    for (hkey, subkey) in roots {
        if let Ok(key) = RegKey::predef(hkey).open_subkey(subkey) {
            for val_name in ["InstallDir", "InstallLocation", "Path"] {
                if let Ok(val) = key.get_value::<String, _>(val_name) {
                    let trimmed = val.trim().trim_matches('"').trim_end_matches(['\\', '/']);
                    if !trimmed.is_empty() {
                        out.insert(PathBuf::from(trimmed));
                    }
                }
            }
        }
    }

    for drive in 'C'..='Z' {
        let root = format!(r"{}:\", drive);
        if !Path::new(&root).is_dir() {
            continue;
        }
        for suffix in [
            r"Program Files (x86)\Project Reality\Project Reality BF2",
            r"Program Files\Project Reality\Project Reality BF2",
            r"Games\Project Reality BF2",
            r"Games\PRBF2",
            r"Games\prbf2",
            r"Project Reality\Project Reality BF2",
            r"PRBF2",
        ] {
            let p = PathBuf::from(format!(r"{}:\{}", drive, suffix));
            if p.is_dir() {
                out.insert(p);
            }
        }
    }
}

#[cfg(not(windows))]
fn discover_linux(out: &mut BTreeSet<PathBuf>) {
    let mut search_roots = Vec::new();
    if let Some(home) = dirs::home_dir() {
        search_roots.push(home.join("Games"));
        search_roots.push(home.join("games"));
        search_roots.push(home.join(".wine/drive_c/Program Files (x86)/Project Reality"));
        search_roots.push(home.join(".wine/drive_c/Program Files/Project Reality"));
        search_roots.push(home.join(".local/share/Steam/steamapps/common"));
    }

    // Check mounted disks under /run/media/<user>/* and /mnt/*
    if let Ok(user) = std::env::var("USER") {
        let media_user = PathBuf::from("/run/media").join(user);
        if let Ok(mounts) = fs::read_dir(media_user) {
            for m in mounts.flatten() {
                let p = m.path();
                search_roots.push(p.join("games"));
                search_roots.push(p.join("Games"));
                search_roots.push(p.join("SteamLibrary/steamapps/common"));
                search_roots.push(p);
            }
        }
    }
    if let Ok(mounts) = fs::read_dir("/mnt") {
        for m in mounts.flatten() {
            let p = m.path();
            if p.is_dir() {
                search_roots.push(p.join("games"));
                search_roots.push(p.join("Games"));
                search_roots.push(p.join("SteamLibrary/steamapps/common"));
                search_roots.push(p);
            }
        }
    }

    let common_names = [
        "prbf2",
        "PRBF2",
        "Project Reality BF2",
        "Project Reality",
        "project-reality",
        "project-reality-bf2",
    ];

    for root in search_roots {
        if !root.is_dir() {
            continue;
        }
        if is_pr_install_dir(&root) {
            out.insert(root.clone());
        }
        for name in common_names {
            let child = root.join(name);
            if child.is_dir() {
                out.insert(child.clone());
                let nested = child.join("Project Reality BF2");
                if nested.is_dir() {
                    out.insert(nested);
                }
            }
        }
    }
}

/// Best-effort check whether PRBF2.exe is currently running.
pub fn is_prbf2_running(game_dir: &Path) -> bool {
    #[cfg(not(windows))]
    {
        let _ = game_dir;
        let my_pid = std::process::id();
        if let Ok(entries) = fs::read_dir("/proc") {
            for entry in entries.flatten() {
                let fname = entry.file_name();
                let Some(s) = fname.to_str() else { continue };
                let Ok(pid) = s.parse::<u32>() else { continue };
                if pid == my_pid {
                    continue;
                }
                if let Ok(comm) = fs::read_to_string(entry.path().join("comm")) {
                    if comm.trim().eq_ignore_ascii_case("PRBF2.exe") {
                        return true;
                    }
                }
                if let Ok(cmdline) = fs::read(entry.path().join("cmdline")) {
                    if let Some(arg0) = cmdline.split(|&b| b == 0).next() {
                        if let Ok(arg0_str) = std::str::from_utf8(arg0) {
                            let base = arg0_str
                                .rsplit(['/', '\\'])
                                .next()
                                .unwrap_or(arg0_str);
                            if base.eq_ignore_ascii_case("PRBF2.exe") {
                                return true;
                            }
                        }
                    }
                }
            }
        }
        false
    }

    #[cfg(windows)]
    {
        let _ = game_dir;
        crate::platform::is_prbf2_running_windows()
    }
}
