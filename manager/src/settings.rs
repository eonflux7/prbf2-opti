use serde::{Deserialize, Serialize};
use std::fs;
use std::path::PathBuf;

use crate::constants::DEFAULT_GITHUB_REPO;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum SourceKind {
    GitHub,
    CustomManifestUrl,
    LocalDir,
    LocalZip,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct AppPreferences {
    pub game_dir: String,
    pub source_kind: SourceKind,
    pub github_repo: String,
    pub custom_manifest_url: String,
    pub local_dir: String,
    pub local_zip: String,
    pub wine_prefix: String,
    pub allow_unverified_game: bool,
    pub auto_check_on_startup: bool,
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

        Self {
            game_dir: String::new(),
            source_kind,
            github_repo,
            custom_manifest_url,
            local_dir: detected_local
                .map(|p| p.to_string_lossy().into_owned())
                .unwrap_or_default(),
            local_zip: String::new(),
            wine_prefix: String::new(),
            allow_unverified_game: false,
            auto_check_on_startup: false,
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
        if p.join("pr_opti.dll").is_file()
            && p.join("Memory.dll").is_file()
            && p.join("d3d9.dll").is_file()
        {
            return p.canonicalize().ok().or(Some(p));
        }
    }
    None
}

fn prefs_path() -> Option<PathBuf> {
    dirs::config_dir().map(|d| d.join("pr-opti-manager").join("prefs.json"))
}

impl AppPreferences {
    pub fn load() -> Self {
        let Some(p) = prefs_path() else {
            return Self::default();
        };
        let Ok(text) = fs::read_to_string(p) else {
            return Self::default();
        };
        serde_json::from_str(&text).unwrap_or_default()
    }

    pub fn save(&self) {
        let Some(p) = prefs_path() else {
            return;
        };
        if let Some(parent) = p.parent() {
            let _ = fs::create_dir_all(parent);
        }
        if let Ok(json) = serde_json::to_string_pretty(self) {
            let _ = fs::write(p, json);
        }
    }
}
