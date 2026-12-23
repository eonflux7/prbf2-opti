pub const APP_NAME: &str = "PR Opti Manager";
pub const APP_VERSION: &str = env!("CARGO_PKG_VERSION");

/// Default GitHub repo slug (`owner/repo`). Update the owner once published on GitHub.
/// Can be overridden at runtime via `PR_OPTI_REPO`, `PR_OPTI_MANIFEST_URL`, CLI flags, or Settings.
pub const DEFAULT_GITHUB_REPO: &str = "prbf2-opti/prbf2-opti";

pub const MANIFEST_ASSET_NAME: &str = "manifest.json";
pub const STATE_FILE_NAME: &str = ".pr_opti_state.json";
pub const BACKUP_DIR_NAME: &str = ".pr_opti_backup";
pub const MEMORY_BACKUP_NAME: &str = "Memory.dll.stock";

pub const DLL_PR_OPTI: &str = "pr_opti.dll";
pub const DLL_PR_QOL: &str = "pr_qol.dll";
pub const DLL_MEMORY: &str = "Memory.dll";
pub const DLL_D3D9: &str = "d3d9.dll";
pub const DLL_D3D9_CHAIN: &str = "d3d9_chain.dll";
pub const INI_FILE_NAME: &str = "pr_opti.ini";
pub const LOG_FILE_NAME: &str = "pr_opti.log";
pub const QOL_INI_FILE_NAME: &str = "pr_qol.ini";
pub const QOL_LOG_FILE_NAME: &str = "pr_qol.log";

pub const MANAGED_DLLS: [&str; 3] = [DLL_PR_OPTI, DLL_MEMORY, DLL_D3D9];
pub const OPTIONAL_DLLS: [&str; 1] = [DLL_PR_QOL];

/// Verified retail binary SHA-256 hashes for Project Reality: BF2 v1.9.0.1.
pub struct KnownGameVersion {
    pub label: &'static str,
    pub prbf2_exe_sha256: &'static str,
    pub renddx9_dll_sha256: &'static str,
    pub stock_memory_dll_sha256: &'static str,
}

pub const KNOWN_GAME_VERSIONS: &[KnownGameVersion] = &[KnownGameVersion {
    label: "PR:BF2 v1.9.0.1 (Retail)",
    prbf2_exe_sha256: "aa27cf11a1f6710109c41fe9894f6fce8491dc1391fe909e9ec89aa7a53c384d",
    renddx9_dll_sha256: "96d95a5753abd02ce48e8c06f63fe20a8d98353bbc96f39fcfaa9257df210e8e",
    stock_memory_dll_sha256: "db02f11f2213e95079f4c948ae8c3ced3a0f7b536f39d00f888739930b2328be",
}];

pub fn github_latest_manifest_url(repo: &str) -> String {
    let trimmed = repo.trim().trim_matches('/');
    format!(
        "https://github.com/{}/releases/latest/download/{}",
        trimmed, MANIFEST_ASSET_NAME
    )
}

pub fn github_releases_page_url(repo: &str) -> String {
    let trimmed = repo.trim().trim_matches('/');
    format!("https://github.com/{}/releases", trimmed)
}
