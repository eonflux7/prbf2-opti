use serde::{Deserialize, Serialize};
use std::cmp::Ordering;
use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};

use crate::constants::{
    DLL_BF2_OPENAL, KNOWN_GAME_VERSIONS, MANAGED_DLLS, OPENAL_SOFT_VERSION, OPTIONAL_DLLS,
};
use crate::hash::sha256_file;
use crate::updater::{read_to_end_capped, MAX_MANIFEST_BYTES, MAX_ZIP_ENTRY_BYTES};

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct CompatibleTarget {
    pub label: String,
    pub prbf2_exe_sha256: String,
    pub renddx9_dll_sha256: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct RuntimeBundleInfo {
    /// Download URL for `pr-opti-runtime-vX.Y.Z.zip` (empty when sourced from a local directory).
    pub url: String,
    /// Expected SHA-256 of the zip archive (empty when sourced from a local directory).
    #[serde(default)]
    pub sha256: String,
    /// Expected per-DLL SHA-256 hashes (keyed by filename: `pr_opti.dll`, `d3d9.dll`, plus optional `pr_qol.dll` / `BF2OpenAL.dll`).
    #[serde(default)]
    pub files: BTreeMap<String, String>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ManagerBinaryInfo {
    pub version: String,
    pub url: String,
    pub sha256: String,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ManagerReleases {
    #[serde(default)]
    pub windows_x64: Option<ManagerBinaryInfo>,
    #[serde(default)]
    pub linux_x64: Option<ManagerBinaryInfo>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum ReleaseChannel {
    #[default]
    Stable,
    Beta,
}

impl ReleaseChannel {
    pub const fn as_str(self) -> &'static str {
        match self {
            Self::Stable => "stable",
            Self::Beta => "beta",
        }
    }

    pub fn parse(s: &str) -> Result<Self, String> {
        match s.trim().to_ascii_lowercase().as_str() {
            "stable" | "release" | "latest" => Ok(Self::Stable),
            "beta" | "prerelease" | "pre-release" | "preview" => Ok(Self::Beta),
            other => Err(format!(
                "Invalid release channel '{}' (expected 'stable' or 'beta').",
                other
            )),
        }
    }
}

/// Returns `true` for SemVer pre-release versions such as `1.7.0-beta.1` or `0.5.0-rc.1`.
pub fn is_prerelease_version(ver: &str) -> bool {
    ver.trim().contains('-')
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ReleaseManifest {
    pub schema_version: u32,
    /// Release channel (`stable` or `beta`). Defaults to `stable` in legacy manifests.
    #[serde(default)]
    pub channel: ReleaseChannel,
    /// PR Opti runtime version (e.g. `1.6.6` or `1.7.0-beta.1`).
    pub version: String,
    /// Independent PR QoL runtime version (e.g. `0.7.4`). Empty in legacy manifests.
    #[serde(default)]
    pub qol_version: String,
    /// Optional OpenAL Soft version (defaults to `OPENAL_SOFT_VERSION` when `BF2OpenAL.dll` is present).
    #[serde(default)]
    pub openal_version: String,
    #[serde(default)]
    pub released_at: String,
    #[serde(default)]
    pub notes: String,
    #[serde(default)]
    pub compatible_targets: Vec<CompatibleTarget>,
    pub runtime: RuntimeBundleInfo,
    #[serde(default)]
    pub manager: Option<ManagerReleases>,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum UpdateSource {
    GitHubRepo {
        repo: String,
        channel: ReleaseChannel,
    },
    ManifestUrl(String),
    LocalDir(PathBuf),
    LocalZip(PathBuf),
}

impl ReleaseManifest {
    pub fn from_local_dir(dir: &Path) -> Result<Self, String> {
        if !dir.is_dir() {
            return Err(format!("Local DLL directory does not exist: {}", dir.display()));
        }
        let mut files = BTreeMap::new();
        for name in MANAGED_DLLS {
            let p = dir.join(name);
            if !p.is_file() {
                return Err(format!(
                    "Missing {} in local directory {}",
                    name,
                    dir.display()
                ));
            }
            let h = sha256_file(&p)
                .map_err(|e| format!("Failed to hash {}: {}", p.display(), e))?;
            files.insert(name.to_string(), h);
        }
        for name in OPTIONAL_DLLS {
            let p = dir.join(name);
            if p.is_file() {
                if let Ok(h) = sha256_file(&p) {
                    files.insert(name.to_string(), h);
                }
            }
        }

        // Optional version.txt (PR Opti) and qol_version.txt (PR QoL) next to built DLLs.
        let version = fs::read_to_string(dir.join("version.txt"))
            .ok()
            .map(|s| s.trim().to_string())
            .filter(|s| !s.is_empty())
            .unwrap_or_else(|| "0.0.0-local".to_string());
        let qol_version = fs::read_to_string(dir.join("qol_version.txt"))
            .ok()
            .map(|s| s.trim().to_string())
            .filter(|s| !s.is_empty())
            .unwrap_or_else(|| "0.1.0-local".to_string());

        let channel = if is_prerelease_version(&version) {
            ReleaseChannel::Beta
        } else {
            ReleaseChannel::Stable
        };

        Ok(Self {
            schema_version: 1,
            channel,
            version,
            qol_version,
            openal_version: String::new(),
            released_at: "local build".to_string(),
            notes: format!("Local DLLs from {}", dir.display()),
            compatible_targets: default_compatible_targets(),
            runtime: RuntimeBundleInfo {
                url: String::new(),
                sha256: String::new(),
                files,
            },
            manager: None,
        })
    }

    pub fn from_local_zip(zip_path: &Path) -> Result<Self, String> {
        if !zip_path.is_file() {
            return Err(format!("Local bundle zip does not exist: {}", zip_path.display()));
        }
        let zip_sha = sha256_file(zip_path)
            .map_err(|e| format!("Failed to hash {}: {}", zip_path.display(), e))?;
        let file = fs::File::open(zip_path)
            .map_err(|e| format!("Failed to open {}: {}", zip_path.display(), e))?;
        let mut archive = zip::ZipArchive::new(file)
            .map_err(|e| format!("Invalid ZIP archive {}: {}", zip_path.display(), e))?;

        // If the zip contains manifest.json, use it; otherwise inspect the managed DLLs directly.
        if let Ok(mut mf) = archive.by_name("manifest.json") {
            let bytes = read_to_end_capped(&mut mf, MAX_MANIFEST_BYTES, "manifest.json")?;
            let text = String::from_utf8(bytes)
                .map_err(|e| format!("manifest.json inside zip is not valid UTF-8: {}", e))?;
            let mut parsed: ReleaseManifest = serde_json::from_str(&text)
                .map_err(|e| format!("Invalid manifest.json inside zip: {}", e))?;
            parsed.runtime.sha256 = zip_sha;
            return Ok(parsed);
        }

        let mut files = BTreeMap::new();
        for name in MANAGED_DLLS {
            let mut found = None;
            for i in 0..archive.len() {
                let mut entry = archive
                    .by_index(i)
                    .map_err(|e| format!("ZIP read error: {}", e))?;
                let entry_name = Path::new(entry.name())
                    .file_name()
                    .and_then(|s| s.to_str())
                    .unwrap_or("");
                if entry_name.eq_ignore_ascii_case(name) {
                    let buf = read_to_end_capped(&mut entry, MAX_ZIP_ENTRY_BYTES, name)?;
                    found = Some(crate::hash::sha256_bytes(&buf));
                    break;
                }
            }
            let h = found.ok_or_else(|| {
                format!("Bundle {} is missing {}", zip_path.display(), name)
            })?;
            files.insert(name.to_string(), h);
        }
        for name in OPTIONAL_DLLS {
            for i in 0..archive.len() {
                let mut entry = archive
                    .by_index(i)
                    .map_err(|e| format!("ZIP read error: {}", e))?;
                let entry_name = Path::new(entry.name())
                    .file_name()
                    .and_then(|s| s.to_str())
                    .unwrap_or("");
                if entry_name.eq_ignore_ascii_case(name) {
                    let buf = read_to_end_capped(&mut entry, MAX_ZIP_ENTRY_BYTES, name)?;
                    files.insert(name.to_string(), crate::hash::sha256_bytes(&buf));
                    break;
                }
            }
        }

        let version = zip_path
            .file_stem()
            .and_then(|s| s.to_str())
            .and_then(|stem| stem.rsplit_once("-v").map(|(_, v)| v.to_string()))
            .unwrap_or_else(|| "0.0.0-localzip".to_string());

        let channel = if is_prerelease_version(&version) {
            ReleaseChannel::Beta
        } else {
            ReleaseChannel::Stable
        };

        Ok(Self {
            schema_version: 1,
            channel,
            version: version.clone(),
            qol_version: version,
            openal_version: String::new(),
            released_at: "local zip".to_string(),
            notes: format!("Local ZIP bundle: {}", zip_path.display()),
            compatible_targets: default_compatible_targets(),
            runtime: RuntimeBundleInfo {
                url: String::new(),
                sha256: zip_sha,
                files,
            },
            manager: None,
        })
    }

    pub fn effective_channel(&self) -> ReleaseChannel {
        if self.channel == ReleaseChannel::Beta || is_prerelease_version(&self.version) {
            ReleaseChannel::Beta
        } else {
            ReleaseChannel::Stable
        }
    }

    pub fn effective_qol_version(&self) -> Option<&str> {
        if !self.runtime.files.contains_key(crate::constants::DLL_PR_QOL) {
            return None;
        }
        if !self.qol_version.trim().is_empty() {
            Some(self.qol_version.trim())
        } else {
            Some(self.version.trim())
        }
    }

    pub fn effective_openal_version(&self) -> Option<&str> {
        if !self.runtime.files.contains_key(DLL_BF2_OPENAL) {
            return None;
        }
        if !self.openal_version.trim().is_empty() {
            Some(self.openal_version.trim())
        } else {
            Some(OPENAL_SOFT_VERSION)
        }
    }

    pub fn current_platform_manager_binary(&self) -> Option<&ManagerBinaryInfo> {
        let mgr = self.manager.as_ref()?;
        #[cfg(windows)]
        {
            mgr.windows_x64.as_ref()
        }
        #[cfg(not(windows))]
        {
            mgr.linux_x64.as_ref()
        }
    }
}

pub fn default_compatible_targets() -> Vec<CompatibleTarget> {
    KNOWN_GAME_VERSIONS
        .iter()
        .map(|v| CompatibleTarget {
            label: v.label.to_string(),
            prbf2_exe_sha256: v.prbf2_exe_sha256.to_string(),
            renddx9_dll_sha256: v.renddx9_dll_sha256.to_string(),
        })
        .collect()
}

/// Compare version strings like `"0.2.1"`, `"v1.0.0a"`, `"1.0.0b"`, `"1.0.0-beta.1"`.
pub fn compare_versions(a: &str, b: &str) -> Ordering {
    let parse = |s: &str| -> (Vec<u64>, bool, String) {
        let trimmed = s.trim().trim_start_matches(['v', 'V']);
        let (core, dash_pre) = match trimmed.split_once('-') {
            Some((c, p)) => (c, Some(p.to_string())),
            None => (trimmed, None),
        };
        let mut nums = Vec::new();
        let mut trailing_alpha = String::new();
        for part in core.split('.') {
            let digits_end = part
                .find(|c: char| !c.is_ascii_digit())
                .unwrap_or(part.len());
            let num = part[..digits_end].parse::<u64>().unwrap_or(0);
            nums.push(num);
            if digits_end < part.len() {
                trailing_alpha.push_str(&part[digits_end..]);
            }
        }
        let pre = match (trailing_alpha.is_empty(), dash_pre) {
            (true, None) => None,
            (false, None) => Some(trailing_alpha),
            (true, Some(p)) => Some(p),
            (false, Some(p)) => Some(format!("{}-{}", trailing_alpha, p)),
        };
        (nums, pre.is_none(), pre.unwrap_or_default())
    };

    let (an, a_stable, a_pre) = parse(a);
    let (bn, b_stable, b_pre) = parse(b);
    let max_len = an.len().max(bn.len());
    for i in 0..max_len {
        let av = *an.get(i).unwrap_or(&0);
        let bv = *bn.get(i).unwrap_or(&0);
        match av.cmp(&bv) {
            Ordering::Equal => continue,
            other => return other,
        }
    }
    match a_stable.cmp(&b_stable) {
        Ordering::Equal => a_pre.cmp(&b_pre),
        other => other,
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn semver_ordering() {
        assert_eq!(compare_versions("0.2.0", "0.1.9"), Ordering::Greater);
        assert_eq!(compare_versions("v1.0.0", "1.0.0"), Ordering::Equal);
        assert_eq!(compare_versions("1.0.0", "1.0.0-beta.1"), Ordering::Greater);
        assert_eq!(compare_versions("1.0.0-beta.2", "1.0.0-beta.1"), Ordering::Greater);
        assert_eq!(compare_versions("1.0.0", "1.0.0a"), Ordering::Greater);
        assert_eq!(compare_versions("1.0.0b", "1.0.0a"), Ordering::Greater);
        assert_eq!(compare_versions("1.0.0a", "0.9.9"), Ordering::Greater);
        assert_eq!(compare_versions("0.1.0", "0.1.1"), Ordering::Less);
    }

    #[test]
    fn release_channel_parsing_and_prerelease_detection() {
        assert_eq!(ReleaseChannel::parse("stable"), Ok(ReleaseChannel::Stable));
        assert_eq!(ReleaseChannel::parse("BETA"), Ok(ReleaseChannel::Beta));
        assert_eq!(ReleaseChannel::parse("prerelease"), Ok(ReleaseChannel::Beta));
        assert!(ReleaseChannel::parse("nightly").is_err());

        assert!(is_prerelease_version("1.7.0-beta.1"));
        assert!(is_prerelease_version("0.5.0-rc.1"));
        assert!(!is_prerelease_version("1.6.6"));
        assert!(!is_prerelease_version("1.0.0a"));
    }
}
