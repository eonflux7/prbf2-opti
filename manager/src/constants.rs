pub const APP_NAME: &str = "PR Opti Manager";
pub const APP_VERSION: &str = env!("CARGO_PKG_VERSION");
pub const OPENAL_SOFT_VERSION: &str = "1.25.2";

/// Default GitHub repo slug (`owner/repo`).
/// Can be overridden at runtime via `PR_OPTI_REPO`, `PR_OPTI_MANIFEST_URL`, CLI flags, or Settings.
pub const DEFAULT_GITHUB_REPO: &str = "eonflux7/prbf2-opti";

pub const MANIFEST_ASSET_NAME: &str = "manifest.json";
pub const BETA_CHANNEL_TAG: &str = "beta-channel";
pub const STATE_FILE_NAME: &str = ".pr_opti_state.json";
pub const UPDATE_CACHE_FILE_NAME: &str = ".pr_opti_update_cache.json";
pub const BACKUP_DIR_NAME: &str = ".pr_opti_backup";
pub const MEMORY_BACKUP_NAME: &str = "Memory.dll.stock";
pub const OPENAL_BACKUP_NAME: &str = "BF2OpenAL.dll.stock";

pub const DLL_PR_OPTI: &str = "pr_opti.dll";
pub const DLL_PR_QOL: &str = "pr_qol.dll";
pub const DLL_MEMORY: &str = "Memory.dll";
pub const DLL_D3D9: &str = "d3d9.dll";
pub const DLL_D3D9_CHAIN: &str = "d3d9_chain.dll";
pub const DLL_D3D9_DXVK: &str = "d3d9_dxvk.dll";
pub const DLL_BF2_OPENAL: &str = "BF2OpenAL.dll";
pub const DXVK_CONF_FILE_NAME: &str = "dxvk.conf";
pub const DXVK_VERSION: &str = "2.7.1";
pub const DXVK_DOWNLOAD_URL: &str =
    "https://github.com/doitsujin/dxvk/releases/download/v2.7.1/dxvk-2.7.1.tar.gz";
pub const DXVK_TARBALL_SHA256: &str =
    "d85ce7c79f57ecd765aaa1b9e7007cb875e6fde9f6d331df799bce73d513ce87";
pub const DXVK_MANAGED_MARKER: &str = "# Managed by PR Opti Manager";
pub const INI_FILE_NAME: &str = "pr_opti.ini";
pub const LOG_FILE_NAME: &str = "pr_opti.log";
pub const LOG_PREV_FILE_NAME: &str = "pr_opti.prev.log";
pub const QOL_INI_FILE_NAME: &str = "pr_qol.ini";
pub const QOL_LOG_FILE_NAME: &str = "pr_qol.log";
pub const QOL_LOG_PREV_FILE_NAME: &str = "pr_qol.prev.log";
pub const LOADER_LOG_FILE_NAME: &str = "d3d9_loader.log";
pub const LOADER_LOG_PREV_FILE_NAME: &str = "d3d9_loader.prev.log";
pub const CRASH_LOG_FILE_NAME: &str = "pr_opti_crash.log";
pub const CRASH_PREV_LOG_FILE_NAME: &str = "pr_opti_crash.prev.log";
pub const CRASH_DUMP_FILE_NAME: &str = "pr_opti_crash.dmp";
pub const CRASH_PREV_DUMP_FILE_NAME: &str = "pr_opti_crash.prev.dmp";

pub const MANAGED_DLLS: [&str; 2] = [DLL_PR_OPTI, DLL_D3D9];
pub const OPTIONAL_DLLS: [&str; 2] = [DLL_PR_QOL, DLL_BF2_OPENAL];

/// Verified retail binary SHA-256 hashes for Project Reality: BF2 v1.9.0.1.
pub struct KnownGameVersion {
    pub label: &'static str,
    pub prbf2_exe_sha256: &'static str,
    pub renddx9_dll_sha256: &'static str,
    pub stock_memory_dll_sha256: &'static str,
    pub stock_bf2openal_dll_sha256: &'static str,
}

pub const KNOWN_GAME_VERSIONS: &[KnownGameVersion] = &[KnownGameVersion {
    label: "PR:BF2 v1.9.0.1 (Retail)",
    prbf2_exe_sha256: "aa27cf11a1f6710109c41fe9894f6fce8491dc1391fe909e9ec89aa7a53c384d",
    renddx9_dll_sha256: "96d95a5753abd02ce48e8c06f63fe20a8d98353bbc96f39fcfaa9257df210e8e",
    stock_memory_dll_sha256: "db02f11f2213e95079f4c948ae8c3ced3a0f7b536f39d00f888739930b2328be",
    stock_bf2openal_dll_sha256: "b4c9787c1250b7b73260b95aeddd74c60602f55592f740c5fcb40845b6ddc74d",
}];

pub fn github_latest_manifest_url(repo: &str) -> String {
    let trimmed = repo.trim().trim_matches('/');
    format!(
        "https://github.com/{}/releases/latest/download/{}",
        trimmed, MANIFEST_ASSET_NAME
    )
}

pub fn github_beta_manifest_url(repo: &str) -> String {
    let trimmed = repo.trim().trim_matches('/');
    format!(
        "https://github.com/{}/releases/download/{}/{}",
        trimmed, BETA_CHANNEL_TAG, MANIFEST_ASSET_NAME
    )
}

pub fn github_releases_page_url(repo: &str) -> String {
    let trimmed = repo.trim().trim_matches('/');
    format!("https://github.com/{}/releases", trimmed)
}
