use serde::{Deserialize, Serialize};
use std::fs;
use std::path::PathBuf;

use crate::constants::{APP_VERSION, DEFAULT_GITHUB_REPO};
use crate::i18n::Language;
use crate::manifest::{is_prerelease_version, ReleaseChannel};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum SourceKind {
    GitHub,
    CustomManifestUrl,
    LocalDir,
    LocalZip,
}

const CURRENT_PREFS_VERSION: u32 = 2;

fn default_true() -> bool {
    true
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct AppPreferences {
    #[serde(default)]
    pub prefs_version: u32,
    pub game_dir: String,
    pub source_kind: SourceKind,
    #[serde(default)]
    pub release_channel: ReleaseChannel,
    pub github_repo: String,
    pub custom_manifest_url: String,
    pub local_dir: String,
    pub local_zip: String,
    pub wine_prefix: String,
    pub allow_unverified_game: bool,
    #[serde(default = "default_true")]
    pub auto_check_on_startup: bool,
    #[serde(default = "default_true")]
    pub auto_update_manager_on_startup: bool,
    #[serde(default)]
    pub language: Language,
}

impl Default for AppPreferences {
    fn default() -> Self {
        let github_repo = std::env::var("PR_OPTI_REPO")
            .ok()
            .filter(|s| !s.trim().is_empty())
            .unwrap_or_else(|| DEFAULT_GITHUB_REPO.to_string());

        let custom_manifest_url = std::env::var("PR_OPTI_MANIFEST_URL")
            .ok()
            .filter(|s| !s.trim().is_empty())
            .unwrap_or_default();

        // If launched inside/next to a checkout with runtime/build/pr_opti.dll, prefill local_dir for convenience.
        let detected_local = detect_repo_runtime_build();

        let source_kind = if !custom_manifest_url.is_empty() {
            SourceKind::CustomManifestUrl
        } else if detected_local.is_some() {
            SourceKind::LocalDir
        } else {
            SourceKind::GitHub
        };

        let release_channel = std::env::var("PR_OPTI_CHANNEL")
            .ok()
            .and_then(|s| ReleaseChannel::parse(&s).ok())
            .unwrap_or_else(|| {
                if is_prerelease_version(APP_VERSION) {
                    ReleaseChannel::Beta
                } else {
                    ReleaseChannel::Stable
                }
            });

        Self {
            prefs_version: CURRENT_PREFS_VERSION,
            game_dir: String::new(),
            source_kind,
            release_channel,
            github_repo,
            custom_manifest_url,
            local_dir: detected_local
                .map(|p| p.to_string_lossy().into_owned())
                .unwrap_or_default(),
            local_zip: String::new(),
            wine_prefix: String::new(),
            allow_unverified_game: false,
            auto_check_on_startup: true,
            auto_update_manager_on_startup: true,
            language: Language::En,
        }
    }
}

fn detect_repo_runtime_build() -> Option<PathBuf> {
    let mut probes = Vec::new();
    if let Ok(cwd) = std::env::current_dir() {
        probes.push(cwd.join("runtime/build"));
        probes.push(cwd.join("../runtime/build"));
    }
    if let Ok(exe) = std::env::current_exe() {
        if let Some(parent) = exe.parent() {
            probes.push(parent.join("runtime/build"));
            probes.push(parent.join("../../runtime/build"));
            probes.push(parent.join("../../../runtime/build"));
        }
    }
    for p in probes {
        if p.join("pr_opti.dll").is_file() && p.join("d3d9.dll").is_file() {
            return p.canonicalize().ok().or(Some(p));
        }
    }
    None
}

fn prefs_path() -> Option<PathBuf> {
    dirs::config_dir().map(|d| d.join("pr-opti-manager").join("prefs.json"))
}

impl AppPreferences {
    #[allow(dead_code)]
    pub fn from_json_str(text: &str) -> (Self, bool) {
        match Self::parse_json_str(text) {
            Ok(pair) => pair,
            Err(_) => (Self::default(), false),
        }
    }

    pub fn parse_json_str(text: &str) -> Result<(Self, bool), String> {
        let mut prefs: Self = serde_json::from_str(text)
            .map_err(|e| format!("Invalid preferences JSON: {}", e))?;
        let mut migrated = false;
        if prefs.prefs_version < CURRENT_PREFS_VERSION {
            // v0.2.6 enabled startup update checks and manager auto-update by default.
            // Migrate legacy v0/v1 prefs once so existing installs pick up the new defaults;
            // any subsequent opt-out stays persisted under prefs_version == 2.
            prefs.auto_check_on_startup = true;
            prefs.auto_update_manager_on_startup = true;
            prefs.prefs_version = CURRENT_PREFS_VERSION;
            migrated = true;
        }
        Ok((prefs, migrated))
    }

    pub fn load_with_warning() -> (Self, Option<String>) {
        let Some(p) = prefs_path() else {
            return (Self::default(), None);
        };
        if !p.exists() {
            return (Self::default(), None);
        }
        let text = match fs::read_to_string(&p) {
            Ok(t) => t,
            Err(e) => {
                return (
                    Self::default(),
                    Some(format!(
                        "Could not read preferences ({}); using defaults.",
                        e
                    )),
                );
            }
        };
        match Self::parse_json_str(&text) {
            Ok((prefs, migrated)) => {
                if migrated {
                    let _ = prefs.try_save();
                }
                (prefs, None)
            }
            Err(e) => (
                Self::default(),
                Some(format!(
                    "Preferences file {} was corrupted ({}); reset to defaults.",
                    p.display(),
                    e
                )),
            ),
        }
    }

    #[allow(dead_code)]
    pub fn load() -> Self {
        Self::load_with_warning().0
    }

    pub fn try_save(&self) -> Result<(), String> {
        let Some(p) = prefs_path() else {
            return Ok(());
        };
        if let Some(parent) = p.parent() {
            fs::create_dir_all(parent).map_err(|e| {
                crate::platform::format_io_error("Failed creating preferences folder", parent, &e)
            })?;
        }
        let json = serde_json::to_string_pretty(self)
            .map_err(|e| format!("Failed serializing preferences: {}", e))?;
        crate::platform::write_atomic(&p, json.as_bytes())
    }

    pub fn save(&self) {
        let _ = self.try_save();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn migrates_legacy_prefs_to_enable_startup_checks_and_preserves_v2_opt_out() {
        let legacy = r#"{
            "game_dir": "C:\\PRBF2",
            "source_kind": "GitHub",
            "github_repo": "eonflux7/prbf2-opti",
            "custom_manifest_url": "",
            "local_dir": "",
            "local_zip": "",
            "wine_prefix": "",
            "allow_unverified_game": false,
            "auto_check_on_startup": false
        }"#;
        let (migrated, did_migrate) = AppPreferences::from_json_str(legacy);
        assert!(did_migrate);
        assert_eq!(migrated.prefs_version, CURRENT_PREFS_VERSION);
        assert!(migrated.auto_check_on_startup);
        assert!(migrated.auto_update_manager_on_startup);

        let v2_opt_out = r#"{
            "prefs_version": 2,
            "game_dir": "C:\\PRBF2",
            "source_kind": "GitHub",
            "github_repo": "eonflux7/prbf2-opti",
            "custom_manifest_url": "",
            "local_dir": "",
            "local_zip": "",
            "wine_prefix": "",
            "allow_unverified_game": false,
            "auto_check_on_startup": false,
            "auto_update_manager_on_startup": false
        }"#;
        let (v2, did_migrate_v2) = AppPreferences::from_json_str(v2_opt_out);
        assert!(!did_migrate_v2);
        assert!(!v2.auto_check_on_startup);
        assert!(!v2.auto_update_manager_on_startup);
        assert_eq!(v2.language, Language::En);
    }

    #[test]
    fn persists_selected_language() {
        let json = r#"{
            "prefs_version": 2,
            "game_dir": "C:\\PRBF2",
            "source_kind": "GitHub",
            "github_repo": "eonflux7/prbf2-opti",
            "custom_manifest_url": "",
            "local_dir": "",
            "local_zip": "",
            "wine_prefix": "",
            "allow_unverified_game": false,
            "auto_check_on_startup": true,
            "auto_update_manager_on_startup": true,
            "language": "Ru"
        }"#;
        let (prefs, _) = AppPreferences::from_json_str(json);
        assert_eq!(prefs.language, Language::Ru);
        assert_eq!(prefs.release_channel, ReleaseChannel::Stable);
    }

    #[test]
    fn persists_selected_release_channel() {
        let json = r#"{
            "prefs_version": 2,
            "game_dir": "C:\\PRBF2",
            "source_kind": "GitHub",
            "release_channel": "beta",
            "github_repo": "eonflux7/prbf2-opti",
            "custom_manifest_url": "",
            "local_dir": "",
            "local_zip": "",
            "wine_prefix": "",
            "allow_unverified_game": false,
            "auto_check_on_startup": true,
            "auto_update_manager_on_startup": true
        }"#;
        let (prefs, _) = AppPreferences::from_json_str(json);
        assert_eq!(prefs.release_channel, ReleaseChannel::Beta);
    }
}
