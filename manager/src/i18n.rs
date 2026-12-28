use serde::{Deserialize, Serialize};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash, Default, Serialize, Deserialize)]
pub enum Language {
    #[default]
    En,
    Pt,
    Ru,
}

impl Language {
    pub const ALL: [Self; 3] = [Self::En, Self::Pt, Self::Ru];

    pub const fn code(self) -> &'static str {
        match self {
            Self::En => "EN",
            Self::Pt => "PT",
            Self::Ru => "RU",
        }
    }

    pub const fn native_name(self) -> &'static str {
        match self {
            Self::En => "English",
            Self::Pt => "Português",
            Self::Ru => "Русский",
        }
    }
}

#[derive(Debug, Clone, Copy)]
pub struct SettingText {
    pub title: &'static str,
    pub desc: &'static str,
}

#[derive(Debug, Clone, Copy)]
pub struct Strings {
    // Banner & readout
    pub brand_sub: &'static str,
    pub target_lbl: &'static str,
    pub release_lbl: &'static str,
    pub target_unverified: &'static str,
    pub target_invalid: &'static str,
    pub target_none: &'static str,
    pub release_checking: &'static str,
    pub release_offline: &'static str,

    // Path bar & tabs
    pub dir_label: &'static str,
    pub dir_hint: &'static str,
    pub dir_dialog_title: &'static str,
    pub browse: &'static str,
    pub detected: &'static str,
    pub rescan: &'static str,
    pub tab_install: &'static str,
    pub tab_opti: &'static str,
    pub tab_qol: &'static str,
    pub tab_diag_linux: &'static str,
    pub tab_diag: &'static str,
    pub check_updates: &'static str,

    // Footer & status bar
    pub busy_prefix: &'static str,
    pub status_prefix: &'static str,
    pub ready_default: &'static str,
    pub footer_hint_ini: &'static str,
    pub footer_hint_default: &'static str,

    // Self-update banner
    pub update_and_restart: &'static str,

    // Worker / status messages
    pub checking_updates: &'static str,
    pub checking_manifest: &'static str,
    pub offline_github_msg: &'static str,
    pub runtime_installed_ok: &'static str,
    pub uninstalled_ok: &'static str,
    pub copied_full_log: &'static str,
    pub copied_wine_launch: &'static str,

    // Install tab — Runtime Components
    pub sec_components: &'static str,
    pub sec_components_sub: &'static str,
    pub invalid_dir_callout: &'static str,
    pub comp_opti_title: &'static str,
    pub comp_opti_desc: &'static str,
    pub comp_qol_title: &'static str,
    pub comp_qol_desc: &'static str,
    pub comp_oal_title: &'static str,
    pub comp_oal_desc: &'static str,
    pub comp_oal_missing_desc: &'static str,
    pub st_not_installed: &'static str,
    pub st_up_to_date: &'static str,
    pub st_update: &'static str,
    pub st_new_build: &'static str,
    pub st_modified: &'static str,
    pub st_manual_install: &'static str,
    pub st_not_in_source: &'static str,
    pub st_all_up_to_date: &'static str,
    pub btn_install: &'static str,
    pub btn_reinstall: &'static str,
    pub btn_update: &'static str,
    pub btn_repair: &'static str,
    pub btn_adopt: &'static str,
    pub btn_uninstall: &'static str,
    pub btn_restore_stock: &'static str,
    pub whats_new_prefix: &'static str,
    pub chain_active_msg: &'static str,
    pub chain_detected_msg: &'static str,
    pub btn_install_update_all: &'static str,
    pub btn_install_update_both: &'static str,
    pub btn_uninstall_all: &'static str,
    pub chk_purge_ini: &'static str,
    pub chk_purge_ini_tip: &'static str,

    // Install tab — Update Source & Startup
    pub sec_source: &'static str,
    pub latest_prefix: &'static str,
    pub btn_configure: &'static str,
    pub btn_hide: &'static str,
    pub chk_check_on_launch: &'static str,
    pub chk_auto_update_mgr: &'static str,
    pub chk_auto_update_mgr_tip: &'static str,
    pub active_source_prefix: &'static str,
    pub btn_open_releases_arrows: &'static str,
    pub btn_open_releases: &'static str,
    pub src_github: &'static str,
    pub src_local_dir: &'static str,
    pub src_local_zip: &'static str,
    pub src_custom_url: &'static str,
    pub lbl_repo: &'static str,
    pub lbl_dll_folder: &'static str,
    pub lbl_zip_bundle: &'static str,
    pub lbl_manifest_url: &'static str,
    pub hint_local_dir: &'static str,
    pub hint_local_zip: &'static str,
    pub available_lbl: &'static str,

    // Install tab — Activity Log
    pub sec_activity: &'static str,
    pub btn_clear: &'static str,

    // Shared INI toolbar
    pub presets_lbl: &'static str,
    pub preset_recommended: &'static str,
    pub preset_safe_1t: &'static str,
    pub preset_load_time: &'static str,
    pub preset_off: &'static str,
    pub preset_off_tip: &'static str,
    pub preset_bugfixes_only: &'static str,
    pub preset_disable_all: &'static str,
    pub unsaved_tag: &'static str,
    pub btn_reload: &'static str,
    pub btn_save_opti: &'static str,
    pub btn_save_qol: &'static str,
    pub opti_filter_hint: &'static str,
    pub qol_filter_hint: &'static str,
    pub on_word: &'static str,

    // QoL categories
    pub cat_all: &'static str,
    pub cat_graphics: &'static str,
    pub cat_audio: &'static str,
    pub cat_input: &'static str,
    pub cat_network: &'static str,
    pub cat_bugfixes: &'static str,

    // Opti sections & warnings
    pub opti_master_disabled: &'static str,
    pub opti_sec_general: &'static str,
    pub opti_sec_general_sub: &'static str,
    pub opti_sec_tier1: &'static str,
    pub opti_sec_tier1_sub: &'static str,
    pub opti_sec_tier2: &'static str,
    pub opti_sec_tier2_sub: &'static str,
    pub opti_sec_load: &'static str,
    pub opti_sec_load_sub: &'static str,
    pub opti_general: [SettingText; 3],
    pub opti_tier1: [SettingText; 7],
    pub opti_tier2_bools: [SettingText; 4],
    pub opti_threads: SettingText,
    pub opti_load: [SettingText; 11],

    // QoL sections & warnings
    pub qol_master_disabled: &'static str,
    pub qol_sec_general: &'static str,
    pub qol_sec_general_sub: &'static str,
    pub qol_general: [SettingText; 3],

    pub qol_sec_graphics: &'static str,
    pub qol_sec_graphics_sub: &'static str,
    pub qol_graphics: [SettingText; 5],
    pub combo_vanilla_af: &'static str,
    pub combo_16x_rec: &'static str,
    pub combo_stock_1024: &'static str,
    pub combo_2048_rec: &'static str,
    pub combo_4096_ultra: &'static str,

    pub qol_sec_pacing: &'static str,
    pub qol_sec_pacing_sub: &'static str,
    pub qol_pacing: [SettingText; 8],
    pub combo_pacer_fixed: &'static str,
    pub combo_pacer_reflex: &'static str,
    pub combo_pacer_latent: &'static str,
    pub combo_ra_default: &'static str,
    pub combo_ra_strict: &'static str,

    pub qol_sec_audio: &'static str,
    pub qol_sec_audio_sub: &'static str,
    pub oal_detected_banner: &'static str,
    pub oal_stock_banner: &'static str,
    pub btn_open_install: &'static str,
    pub qol_audio: [SettingText; 8],
    pub combo_hrtf_auto: &'static str,
    pub combo_hrtf_on: &'static str,
    pub combo_hrtf_on_rec: &'static str,
    pub combo_hrtf_off: &'static str,
    pub combo_voices_stock: &'static str,
    pub combo_voices_64: &'static str,
    pub combo_voices_128_rec: &'static str,
    pub voices_unit: &'static str,

    pub qol_sec_volume: &'static str,
    pub qol_sec_volume_sub: &'static str,
    pub qol_volume: [SettingText; 4],
    pub combo_disabled: &'static str,

    pub qol_sec_input: &'static str,
    pub qol_sec_input_sub: &'static str,
    pub qol_input_bools: [SettingText; 6],
    pub qol_hw_cursor: SettingText,
    pub combo_hc_auto: &'static str,
    pub combo_hc_on: &'static str,
    pub combo_hc_off: &'static str,

    pub qol_sec_aim: &'static str,
    pub qol_sec_aim_sub: &'static str,
    pub qol_aim: [SettingText; 3],

    pub qol_sec_net: &'static str,
    pub qol_sec_net_sub: &'static str,
    pub qol_net: [SettingText; 10],

    pub qol_sec_bugs: &'static str,
    pub qol_sec_bugs_sub: &'static str,
    pub qol_bugs: [SettingText; 10],

    // Diagnostics tab
    pub sec_support: &'static str,
    pub btn_export_bundle: &'static str,
    pub support_desc: &'static str,
    pub crash_detected_banner: &'static str,
    pub crash_rotate_note: &'static str,
    pub btn_clear_crash: &'static str,
    pub logs_rotate_note: &'static str,

    pub sec_wine: &'static str,
    pub sec_wine_sub: &'static str,
    pub btn_copy: &'static str,
    pub wine_hint: &'static str,
    pub wine_ok_tag: &'static str,
    pub wine_missing_tag: &'static str,
    pub btn_add_wine_override: &'static str,
    pub btn_set_native_builtin: &'static str,
    pub wine_not_found_tag: &'static str,

    pub sec_verify: &'static str,
    pub sec_verify_sub: &'static str,
    pub btn_open_game_folder: &'static str,
    pub col_file: &'static str,
    pub col_sha: &'static str,
    pub col_identity: &'static str,
    pub tag_pr_verified: &'static str,
    pub tag_stock_retail: &'static str,
    pub tag_stock_creative: &'static str,
    pub tag_openal_soft: &'static str,
    pub tag_propti_loader: &'static str,
    pub tag_chained: &'static str,
    pub hash_present: &'static str,
    pub hash_not_present: &'static str,
    pub no_game_folder: &'static str,
    pub chk_allow_unverified: &'static str,

    pub sec_log: &'static str,
    pub btn_copy_full_log: &'static str,
    pub btn_refresh: &'static str,
}

impl Strings {
    pub fn no_settings_match(lang: Language, file: &str, query: &str) -> String {
        match lang {
            Language::En => format!("No {} settings match \"{}\".", file, query),
            Language::Pt => format!("Nenhuma opção de {} corresponde a \"{}\".", file, query),
            Language::Ru => format!("В {} нет параметров по запросу \"{}\".", file, query),
        }
    }

    pub fn mgr_update_avail(lang: Language, app: &str, new_ver: &str, cur_ver: &str) -> String {
        match lang {
            Language::En => format!("{} v{} is available (current: v{})", app, new_ver, cur_ver),
            Language::Pt => format!("{} v{} disponível (atual: v{})", app, new_ver, cur_ver),
            Language::Ru => format!("Доступна {} v{} (текущая: v{})", app, new_ver, cur_ver),
        }
    }

    pub fn status_mgr_avail(lang: Language, app: &str, new_ver: &str) -> String {
        match lang {
            Language::En => format!("{} v{} is available.", app, new_ver),
            Language::Pt => format!("{} v{} disponível.", app, new_ver),
            Language::Ru => format!("Доступна {} v{}.", app, new_ver),
        }
    }

    pub fn status_updates_avail(lang: Language, ver: &str) -> String {
        match lang {
            Language::En => format!("Updates available (PR Opti v{}).", ver),
            Language::Pt => format!("Atualizações disponíveis (PR Opti v{}).", ver),
            Language::Ru => format!("Доступны обновления (PR Opti v{}).", ver),
        }
    }

    pub fn status_up_to_date(lang: Language, ver: &str) -> String {
        match lang {
            Language::En => format!("Up to date (PR Opti v{}).", ver),
            Language::Pt => format!("Atualizado (PR Opti v{}).", ver),
            Language::Ru => format!("Всё актуально (PR Opti v{}).", ver),
        }
    }

    pub fn status_latest_release(lang: Language, ver: &str) -> String {
        match lang {
            Language::En => format!("Latest release: PR Opti v{}.", ver),
            Language::Pt => format!("Versão mais recente: PR Opti v{}.", ver),
            Language::Ru => format!("Последний релиз: PR Opti v{}.", ver),
        }
    }

    pub fn saved_file(lang: Language, path: &str) -> String {
        match lang {
            Language::En => format!("Saved {}", path),
            Language::Pt => format!("Salvo em {}", path),
            Language::Ru => format!("Сохранено: {}", path),
        }
    }

    pub fn cleared_crash(lang: Language, count: usize) -> String {
        match lang {
            Language::En => format!("Cleared {} crash report file(s).", count),
            Language::Pt => format!("{} arquivo(s) de relatório de crash removido(s).", count),
            Language::Ru => format!("Удалено файлов краш-репортов: {}.", count),
        }
    }

    pub fn no_log_found(lang: Language, fname: &str) -> String {
        match lang {
            Language::En => format!("No {} found in game folder or fallback logs yet.", fname),
            Language::Pt => format!("Nenhum {} encontrado na pasta do jogo ou nos logs alternativos.", fname),
            Language::Ru => format!("Файл {} пока не найден в папке игры или в резервных логах.", fname),
        }
    }

    pub fn log_lines_partial(lang: Language, shown: usize, total: usize, where_str: &str) -> String {
        match lang {
            Language::En => format!(
                "Showing last {} of {} lines ({}) — Copy Full Log copies all lines.",
                shown, total, where_str
            ),
            Language::Pt => format!(
                "Exibindo últimas {} de {} linhas ({}) — Copiar Log Completo copia tudo.",
                shown, total, where_str
            ),
            Language::Ru => format!(
                "Показаны последние {} из {} строк ({}) — «Копировать всё» копирует целиком.",
                shown, total, where_str
            ),
        }
    }

    pub fn log_lines_all(lang: Language, total: usize, where_str: &str) -> String {
        match lang {
            Language::En => format!("{} lines ({})", total, where_str),
            Language::Pt => format!("{} linhas ({})", total, where_str),
            Language::Ru => format!("{} строк ({})", total, where_str),
        }
    }
}

pub const fn strings(lang: Language) -> &'static Strings {
    match lang {
        Language::En => &EN,
        Language::Pt => &PT,
        Language::Ru => &RU,
    }
}

pub const EN: Strings = Strings {
    brand_sub: "Client-Side Runtime Installer, Updater & .INI Configurator",
    target_lbl: "TARGET: ",
    release_lbl: "RELEASE: ",
    target_unverified: "UNVERIFIED BUILD",
    target_invalid: "INVALID FOLDER",
    target_none: "NO FOLDER",
    release_checking: "CHECKING...",
    release_offline: "OFFLINE",

    dir_label: "PR:BF2 DIR ::",
    dir_hint: "Select folder containing PRBF2.exe and RendDX9.dll",
    dir_dialog_title: "Select Project Reality: BF2 Directory",
    browse: "Browse...",
    detected: "Detected",
    rescan: "Rescan",
    tab_install: "Install & Update",
    tab_opti: "Opti (pr_opti.ini)",
    tab_qol: "QoL (pr_qol.ini)",
    tab_diag_linux: "Diagnostics & Linux",
    tab_diag: "Diagnostics",
    check_updates: "Check Updates",

    busy_prefix: "BUSY :: ",
    status_prefix: "STATUS :: ",
    ready_default: "READY :: 100% client-side runtime DLL manager",
    footer_hint_ini: "Ctrl+S Save · Esc Clear Filter · 100% Client-Side",
    footer_hint_default: "100% Client-Side · Unmodified Retail PR:BF2",

    update_and_restart: "Update & Restart",

    checking_updates: "Checking for updates...",
    checking_manifest: "Checking release manifest...",
    offline_github_msg: "Offline — couldn't reach GitHub Releases (click Check Updates to retry).",
    runtime_installed_ok: "Runtime DLLs installed successfully.",
    uninstalled_ok: "Uninstalled and restored vanilla files.",
    copied_full_log: "Copied full log to clipboard.",
    copied_wine_launch: "Copied Steam/Proton launch option.",

    sec_components: "Runtime Components",
    sec_components_sub: "Toggleable · Stock DLLs backed up automatically",
    invalid_dir_callout: "Select a valid Project Reality: BF2 folder above containing PRBF2.exe and RendDX9.dll.",
    comp_opti_title: "PR Opti — Performance",
    comp_opti_desc: "SM 3.0 hardware instancing, physical-core MT culling/OverGrowth, thread-safe allocator & ~4x faster loads.",
    comp_qol_title: "PR QoL — Graphics, Audio & Fixes",
    comp_qol_desc: "Raw Input, net interp, frame pacer, 16x AF, MSAA ATOC, 2048-4096px shadows, 3D audio & verified bugfixes.",
    comp_oal_title: "OpenAL Soft 3D Audio + HRTF",
    comp_oal_desc: "OpenAL Soft 1.25.2 — cuts audio frametime spikes, adds EAX 3.0/5.0, binaural HRTF & hot-plug; backs up stock Creative DLL.",
    comp_oal_missing_desc: "OpenAL Soft 1.25.2 (cuts audio frametime spikes, adds HRTF & EAX 3/5) — build runtime/openal/build_openal.sh for local install.",
    st_not_installed: "NOT INSTALLED",
    st_up_to_date: "UP TO DATE",
    st_update: "UPDATE",
    st_new_build: "new build",
    st_modified: "MODIFIED",
    st_manual_install: "MANUAL INSTALL",
    st_not_in_source: "NOT IN SOURCE",
    st_all_up_to_date: "ALL UP TO DATE",
    btn_install: "Install",
    btn_reinstall: "Reinstall",
    btn_update: "Update",
    btn_repair: "Repair",
    btn_adopt: "Adopt",
    btn_uninstall: "Uninstall",
    btn_restore_stock: "Restore Stock",
    whats_new_prefix: "What's new in v",
    chain_active_msg: "Chaining active: existing third-party d3d9.dll -> d3d9_chain.dll",
    chain_detected_msg: "Detected an existing third-party d3d9.dll (e.g. DXVK/ReShade). On install it will be preserved as d3d9_chain.dll and chained automatically.",
    btn_install_update_all: "INSTALL / UPDATE ALL",
    btn_install_update_both: "INSTALL / UPDATE BOTH",
    btn_uninstall_all: "Uninstall All / Restore Stock",
    chk_purge_ini: "Purge .ini / .log",
    chk_purge_ini_tip: "Also delete pr_opti.ini, pr_qol.ini, and runtime .log files on uninstall.",

    sec_source: "Update Source & Startup",
    latest_prefix: "Latest v",
    btn_configure: "Configure",
    btn_hide: "Hide",
    chk_check_on_launch: "Check for updates on launch",
    chk_auto_update_mgr: "Auto-update Manager on launch",
    chk_auto_update_mgr_tip: "Automatically download, verify SHA-256, and relaunch when a newer PR Opti Manager is released.",
    active_source_prefix: "Active source: ",
    btn_open_releases_arrows: "Open Releases »",
    btn_open_releases: "Open Releases",
    src_github: "GitHub Releases",
    src_local_dir: "Local DLL Folder",
    src_local_zip: "Local ZIP Bundle",
    src_custom_url: "Custom Manifest URL",
    lbl_repo: "Repository:",
    lbl_dll_folder: "DLL Folder:",
    lbl_zip_bundle: "ZIP Bundle:",
    lbl_manifest_url: "Manifest URL:",
    hint_local_dir: "Path to runtime/build containing the DLLs",
    hint_local_zip: "Path to pr-opti-runtime-vX.Y.Z.zip",
    available_lbl: "AVAILABLE:",

    sec_activity: "Activity Log",
    btn_clear: "Clear",

    presets_lbl: "PRESETS:",
    preset_recommended: "Recommended",
    preset_safe_1t: "Safe (1T)",
    preset_load_time: "Load-Time",
    preset_off: "Off",
    preset_off_tip: "Disable PR Opti master switch",
    preset_bugfixes_only: "Bugfixes Only",
    preset_disable_all: "Disable All",
    unsaved_tag: "UNSAVED",
    btn_reload: "Reload",
    btn_save_opti: "Save pr_opti.ini",
    btn_save_qol: "Save pr_qol.ini",
    opti_filter_hint: "Filter name or key...",
    qol_filter_hint: "Filter (hrtf, shadow, af)...",
    on_word: "ON",

    cat_all: "[ ALL ]",
    cat_graphics: "GRAPHICS",
    cat_audio: "AUDIO",
    cat_input: "INPUT",
    cat_network: "NETWORK",
    cat_bugfixes: "BUGFIXES",

    opti_master_disabled: "PR Opti master switch is disabled — the options below will not take effect until enabled.",
    opti_sec_general: "General",
    opti_sec_general_sub: "Master runtime controls for pr_opti.dll",
    opti_sec_tier1: "Tier 1 — Single-Threaded CPU Optimizations",
    opti_sec_tier1_sub: "Zero threading overhead",
    opti_sec_tier2: "Tier 2 — Worker-Thread Parallelization",
    opti_sec_tier2_sub: "Physical-core-aware worker pool",
    opti_sec_load: "Load-Time Optimizations",
    opti_sec_load_sub: "~80s -> ~20s map loads",
    opti_general: [
        SettingText { title: "Enable PR Opti runtime hooks", desc: "Master switch for all CPU, renderer, and load-time hooks in pr_opti.dll." },
        SettingText { title: "Write startup & shutdown stats to pr_opti.log", desc: "Logs active hooks, hardware/overlay census, and load timings (rotates per session)." },
        SettingText { title: "Write crash report & minidump on unexpected crash", desc: "Captures pr_opti_crash.log + compact pr_opti_crash.dmp on CTD for troubleshooting." },
    ],
    opti_tier1: [
        SettingText { title: "Occluder culling prep & flat plane arena", desc: "Flattens occluder plane storage for faster cache-friendly visibility tests." },
        SettingText { title: "Flat ObjectMgr / PhysicsNode / FrameInterp updates", desc: "Replaces pointer-chasing traversal in simulation and frame interpolation loops." },
        SettingText { title: "Fast-skip empty visible light gather", desc: "Skips redundant per-object dynamic light gather work when no lights are active." },
        SettingText { title: "Direct D3D9 shader constant binding", desc: "Bypasses redundant wrapper indirection during renderer shader constant uploads." },
        SettingText { title: "D3D9 SM 3.0 hardware instancing (StaticMesh & OverGrowth)", desc: "Collapses repeated opaque static/foliage draws into single instanced draw calls (-62% to -72% DCs)." },
        SettingText { title: "Terrain drawDetailPass & effect param dedup", desc: "Caches terrain effect techniques and deduplicates redundant parameter uploads." },
        SettingText { title: "Fast HUD & split/cull node rendering", desc: "Optimizes per-frame Ref2, HudManager, SplitNode, and CullNode render paths." },
    ],
    opti_tier2_bools: [
        SettingText { title: "Parallel occluder culling", desc: "Splits scene occluder visibility checks across worker threads." },
        SettingText { title: "Parallel ObjectDrawer enqueue & queue merge", desc: "Builds per-worker draw lists in parallel and merges them before submission." },
        SettingText { title: "Async ParticleMgr / BfSound overlap", desc: "Overlaps particle and sound frame updates with renderer work." },
        SettingText { title: "Parallel OverGrowth culling & StaticMesh enqueue", desc: "Parallelizes foliage/overgrowth culling and static mesh enqueue passes." },
    ],
    opti_threads: SettingText {
        title: "Worker thread count",
        desc: "0 = auto (based on physical CPU cores, max 4); recommended for all CPUs.",
    },
    opti_load: [
        SettingText { title: "Bypass dead GameSpy availability timeout", desc: "Eliminates the startup stall waiting on deprecated GameSpy endpoints." },
        SettingText { title: "Skip redundant first-load shader reload", desc: "Avoids compiling the full shader set twice during initial boot." },
        SettingText { title: "Fix double-read .cfx shader cache bug", desc: "Reads each cached .cfx shader file once instead of twice per map load." },
        SettingText { title: "Unified O(1) archive hash index", desc: "Replaces linear ZIP archive scans with a single O(1) hash table lookup." },
        SettingText { title: "Zero-alloc console parser & O(1) lookup", desc: "Speeds up parsing thousands of .con script commands during map load." },
        SettingText { title: "Parallel ZIP asset inflate prefetch during load", desc: "Decompresses textures, meshes, and audio asynchronously ahead of upload." },
        SettingText { title: "O(1) HUD texture & NameTree cache", desc: "Eliminates quadratic HUD template and texture lookups at map start." },
        SettingText { title: "Fast startup CPU frequency probe", desc: "Shortens the 1000ms startup CPU MHz Sleep probe to 20ms (~1.0s saved)." },
        SettingText { title: "Persistent binary .fx shader cache", desc: "Caches compiled D3DX .fx shaders on disk to cut startup black screen by ~4.4s." },
        SettingText { title: "Fast Swiff/UI texture loader", desc: "Skips unnecessary CPU mipmap generation and dithering on UI textures (~1.2s saved)." },
        SettingText { title: "Lazy deferred shader compile (opt-in)", desc: "Off by default to prevent mid-match shader compilation hitches." },
    ],

    qol_master_disabled: "PR QoL master switch is disabled — enable it in [ ALL ] -> General for changes to take effect.",
    qol_sec_general: "General",
    qol_sec_general_sub: "Master controls for pr_qol.dll · Changes apply on next launch",
    qol_general: [
        SettingText { title: "Enable PR QoL hooks", desc: "Master switch for all Graphics, Audio, Input, Network, and Bugfix hooks." },
        SettingText { title: "Write hook status & telemetry to pr_qol.log", desc: "Records detected modules, OpenAL parity stats, and active fixes (rotates per session)." },
        SettingText { title: "Write crash report & minidump on unexpected crash", desc: "Captures pr_opti_crash.log + compact pr_opti_crash.dmp on CTD for troubleshooting." },
    ],

    qol_sec_graphics: "Graphics & Visual Fidelity",
    qol_sec_graphics_sub: "Texture filtering, MSAA ATOC & sun shadows",
    qol_graphics: [
        SettingText { title: "World anisotropic filtering", desc: "Lifts retail 2x terrain/static & 4x road/vehicle texture filtering caps." },
        SettingText { title: "Texture mipmap LOD bias", desc: "0.00 = stock mip selection; -0.25 to -0.50 yields crisper ground & road detail." },
        SettingText { title: "MSAA Alpha-to-Coverage & AMD/Intel vendor fix", desc: "Smooths chain-link fences, wires, and foliage cutouts under MSAA on all GPUs." },
        SettingText { title: "Dynamic shadow map resolution", desc: "Raises dynamic sun shadow map resolution above stock PR's 1024px." },
        SettingText { title: "World-space texel-snapped sun shadows", desc: "Eliminates shimmering and edge-crawling on dynamic sun shadows while moving." },
    ],
    combo_vanilla_af: "Vanilla (2x/4x)",
    combo_16x_rec: "16x AF (Recommended)",
    combo_stock_1024: "Stock (1024px)",
    combo_2048_rec: "2048px (Recommended)",
    combo_4096_ultra: "4096px (Ultra)",

    qol_sec_pacing: "Display Latency & Frame Pacing",
    qol_sec_pacing_sub: "Precision frame-time pacing, FPS limits & GPU queue control",
    qol_pacing: [
        SettingText { title: "Hybrid WaitableTimer + QPC frame pacer", desc: "Replaces coarse engine sleep with low-jitter pacing and polite GPU fence waits." },
        SettingText { title: "Pacing mode", desc: "Fixed = QPC cap; Reflex = trims GPU-bound queue bloat; Latent VSync = aligns wake to DWM VBlank." },
        SettingText { title: "In-game FPS cap", desc: "0 = use engine lockFPS; set to monitor refresh or preferred cap." },
        SettingText { title: "Menu FPS cap", desc: "0 = uncapped; limits GPU power and coil whine in main/spawn menus." },
        SettingText { title: "Unfocused / Alt-Tab FPS cap", desc: "0 = default behavior; throttles framerate while game window is in background." },
        SettingText { title: "GPU render-ahead limit", desc: "Controls maximum queued frames; Strict reduces click-to-photon latency." },
        SettingText { title: "Double-precision frame-interpolation clock", desc: "Prevents float32 clock precision stutter after 2+ hours of continuous play." },
        SettingText { title: "3D frame-interp teleport guard & seated-soldier snapshot fix", desc: "Keeps fast climbing/diving jets smooth, blocks horizontal teleport smears, and anchors seated soldiers." },
    ],
    combo_pacer_fixed: "Fixed (Default)",
    combo_pacer_reflex: "Reflex (GPU Anti-Bloat)",
    combo_pacer_latent: "Latent VSync (DWM VBlank)",
    combo_ra_default: "Default (2, Best FPS)",
    combo_ra_strict: "Strict 0-Queue (Lowest Latency)",

    qol_sec_audio: "Audio & OpenAL Soft 3D Engine",
    qol_sec_audio_sub: "Binaural HRTF, 128 voices, listener smoothing & hot-plug",
    oal_detected_banner: "OpenAL Soft BF2OpenAL.dll detected — HRTF, EAX 3.0/5.0, peak limiter & live hot-plug are active.",
    oal_stock_banner: "Stock Creative 2005 BF2OpenAL.dll detected — install OpenAL Soft on the Install tab to reduce audio frametime spikes and enable HRTF & peak limiter.",
    btn_open_install: "Open Install",
    qol_audio: [
        SettingText { title: "OpenAL Soft binaural HRTF", desc: "3D directional headphone spatialization (requires OpenAL Soft BF2OpenAL.dll)." },
        SettingText { title: "HRTF profile ID", desc: "-1 = default / alsoft.ini; 0–64 = specific OpenAL Soft ALC_HRTF_ID_SOFT index." },
        SettingText { title: "Simultaneous 3D audio voices", desc: "Lifts retail High preset's 32-voice cap to prevent gunfire & explosions cutting out." },
        SettingText { title: "Render-rate 3D listener orientation", desc: "Updates listener head rotation every render frame, eliminating 33ms HRTF stepping on 120-240Hz displays." },
        SettingText { title: "OpenAL Soft output peak limiter", desc: "Prevents harsh digital clipping during dense artillery barrages and vehicle explosions." },
        SettingText { title: "Audio output hot-plug monitor & auto-reopen", desc: "Automatically switches OpenAL Soft to newly connected USB/Bluetooth headsets without restarting." },
        SettingText { title: "Doppler teleport & supersonic velocity clamp", desc: "Fixes ear-piercing pitch spikes on spawn, vehicle exit, or fast camera cuts." },
        SettingText { title: "4 GB+ RAM audio detection wrap fix", desc: "Fixes 32-bit RAM overflow that forced modern systems onto Low audio buffer settings." },
    ],
    combo_hrtf_auto: "Auto / alsoft.ini",
    combo_hrtf_on: "On — Headphones",
    combo_hrtf_on_rec: "On — Headphones (Recommended)",
    combo_hrtf_off: "Off — Speakers",
    combo_voices_stock: "Stock (16/32/32/128)",
    combo_voices_64: "64 voices",
    combo_voices_128_rec: "128 voices (Recommended)",
    voices_unit: "voices",

    qol_sec_volume: "Volume Ergonomics & Earplugs",
    qol_sec_volume_sub: "Game-only WASAPI attenuation · PRMumble stays untouched",
    qol_volume: [
        SettingText { title: "Unfocused / Alt-Tab game volume", desc: "1.00 = disabled; smoothly fades game audio while tabbed out." },
        SettingText { title: "Menu / loading-screen volume", desc: "1.00 = disabled; lowers loud menu/loading audio while waiting for maps." },
        SettingText { title: "Earplugs toggle hotkey", desc: "Instantly attenuates loud vehicles/choppers while keeping squad comms clear." },
        SettingText { title: "Earplugs volume level", desc: "Attenuated game volume while earplugs are toggled on (0.25 = 25%)." },
    ],
    combo_disabled: "Disabled",

    qol_sec_input: "Input Modernization",
    qol_sec_input_sub: "Eliminates high-polling DirectInput drops & deadzone snap-back",
    qol_input_bools: [
        SettingText { title: "Raw Input (WM_INPUT) mouse aiming", desc: "Eliminates 1k-8kHz DirectInput buffer overflow and 15.6ms polling jitter." },
        SettingText { title: "Keyboard DirectInput overflow fix", desc: "Expands keyboard queue to 1024 events with non-destructive buffer draining." },
        SettingText { title: "Remove 0.001 sim-tick look deadzone", desc: "Fixes micro-aim snap-back on high-DPI mice and precision sniping." },
        SettingText { title: "Carry 1/2048 look quantization residual", desc: "Preserves sub-quantum mouse movement across 30 Hz simulation ticks." },
        SettingText { title: "Preserve sub-33ms clicks & key taps", desc: "Ensures rapid single-frame mouse clicks and key taps register at 30 Hz sim." },
        SettingText { title: "Fix joystick / HOTAS disconnect freeze", desc: "Prevents infinite DirectInput Acquire() loops when peripherals disconnect." },
    ],
    qol_hw_cursor: SettingText {
        title: "PR hardware OS cursor (rhooks.dll)",
        desc: "Auto respects PRLauncher; Force ON/OFF executes pr.hardwaremouse 1/0 once in-game.",
    },
    combo_hc_auto: "Auto (PRLauncher)",
    combo_hc_on: "Force ON (pr.hardwaremouse 1)",
    combo_hc_off: "Force OFF (pr.hardwaremouse 0)",

    qol_sec_aim: "Aiming & Optic Scaling (Opt-In)",
    qol_sec_aim_sub: "Strictly clamped <= retail turn-rate caps",
    qol_aim: [
        SettingText { title: "Uniform Soldier Aiming / focal-length optic scaling", desc: "Matches mouse feel across magnification levels (clamped <= retail cap)." },
        SettingText { title: "USA monitor distance coefficient", desc: "0.00 = focal-length (0% MD), 1.00 = linear FOV, 1.33 = BF4 USA default." },
        SettingText { title: "ADS sensitivity multiplier", desc: "1.00 = retail; scales iron-sight, RDS, and optic sensitivity (<= retail cap)." },
    ],

    qol_sec_net: "Network Compensation, Socket & Remote Interpolation",
    qol_sec_net_sub: "Remote soldier smoothing ON by default; remaining options opt-in",
    qol_net: [
        SettingText { title: "Protect GSInterpolationTime from setConnectionType", desc: "Prevents server join scripts from clobbering your interpolation settings." },
        SettingText { title: "Promote connection tier to Tier 5 / LAN rates", desc: "Uses highest client network update tier regardless of legacy connection preset." },
        SettingText { title: "Interpolation time", desc: "Client snapshot interpolation window (50-200 ms, default 100 ms)." },
        SettingText { title: "Extrapolation time", desc: "Maximum dead-reckoning window on packet delay (0 = preserve retail, or 50-1200 ms, default 200 ms)." },
        SettingText { title: "Raise UDP socket buffers & disable SIO_UDP_CONNRESET", desc: "Increases recv/send buffers to 512 KB / 256 KB to prevent burst packet drops." },
        SettingText { title: "Windows qWave QoS / WMM AudioVideo priority (opt-in)", desc: "Tags game UDP traffic for router/Wi-Fi low-latency prioritization." },
        SettingText { title: "Smooth remote soldier yaw, floor-sink & warp-snap fix", desc: "Fixes remote infantry turning seams, stationary floor-sinking, and ring-underflow warp snaps." },
        SettingText { title: "Fix remote turret & emplacement extrapolation & wrap", desc: "Fixes remote vehicle turret and fixed-weapon freeze-snaps under jitter and 360-degree seam jumps." },
        SettingText { title: "Smooth remote vehicle extrapolation & warp-snap fix", desc: "Fixes vehicle ring-underflow forward warps, rotational extrapolation, velocity spikes, and overshoot settle." },
        SettingText { title: "Fix remote projectile warp snaps & bracket rejection", desc: "Clamps projectile ring underflow, fixes lag-spike bracket rejection, and guards bunched-packet spikes." },
    ],

    qol_sec_bugs: "Verified Retail PR Bugfixes & Window",
    qol_sec_bugs_sub: "Surgical fixes for confirmed retail PR:BF2 engine defects",
    qol_bugs: [
        SettingText { title: "8km map border visual wobble fix", desc: "Uses double-precision camera-relative WVP transforms to stop distant vertex jitter." },
        SettingText { title: "Minimap LAA (>2 GB) icon fix", desc: "Fixes signed pointer comparisons that broke minimap icons above 2 GB address space." },
        SettingText { title: "3D water 25-30s animation snap fix", desc: "Prevents periodic 3D water mesh phase jump every ~25-30 seconds." },
        SettingText { title: "Double-precision shader GlobalTime & per-map reset", desc: "Prevents foliage, cloud, and water shader stutter in long sessions." },
        SettingText { title: "256-cell water ring buffer overflow guard", desc: "Guards against crashes on large naval maps with >256 active water cells." },
        SettingText { title: "GroundEffectBundle raycast hit-material fix", desc: "Restores accurate surface material lookup for tire dust and rotor wash FX." },
        SettingText { title: "ServerLogoManager URL path-traversal filter", desc: "Blocks unsafe relative path characters in server-supplied logo URLs." },
        SettingText { title: "First-spawn kit selection desync fix", desc: "Fixes first-spawn UI desync where the wrong kit could appear selected." },
        SettingText { title: "Video mode fallback guard", desc: "Prevents startup display-mode fallback failures on modern refresh rates." },
        SettingText { title: "Flash taskbar icon when map load completes", desc: "Alerts you when a map finishes loading while tabbed out." },
    ],

    sec_support: "Issue Reporting & Support Bundle",
    btn_export_bundle: "Export Support Bundle (.zip)",
    support_desc: "Bundles all runtime logs (current & previous session), loader log, crash reports/minidumps, .ini configs, and SHA-256 verification into one ZIP archive for bug reports.",
    crash_detected_banner: "Crash report detected (pr_opti_crash.log). Export a Support Bundle above and attach it when reporting the issue.",
    crash_rotate_note: "Crash reports rotate automatically after one clean launch.",
    btn_clear_crash: "Dismiss / Clear Crash Report",
    logs_rotate_note: "Logs rotate cleanly each launch (current + .prev.log) and fall back to %LOCALAPPDATA%\\PROpti\\logs if PR:BF2 is inside Program Files.",

    sec_wine: "Linux / Wine / Proton DLL Override Helper",
    sec_wine_sub: "Set Steam/Proton launch option or patch user.reg",
    btn_copy: "Copy",
    wine_hint: "Folder containing user.reg",
    wine_ok_tag: "user.reg: d3d9=native,builtin OK",
    wine_missing_tag: "user.reg: d3d9 override missing",
    btn_add_wine_override: "Add d3d9=native,builtin to user.reg",
    btn_set_native_builtin: "Set to native,builtin",
    wine_not_found_tag: "user.reg not found in selected prefix",

    sec_verify: "File Verification (SHA-256)",
    sec_verify_sub: "Hover any digest for full SHA-256",
    btn_open_game_folder: "Open Game Folder",
    col_file: "FILE",
    col_sha: "SHA-256 (SHORT)",
    col_identity: "IDENTITY",
    tag_pr_verified: "PR VERIFIED",
    tag_stock_retail: "STOCK RETAIL",
    tag_stock_creative: "STOCK CREATIVE 2005",
    tag_openal_soft: "OPENAL SOFT",
    tag_propti_loader: "PR OPTI LOADER",
    tag_chained: "CHAINED",
    hash_present: "present",
    hash_not_present: "(not present)",
    no_game_folder: "No game folder selected.",
    chk_allow_unverified: "Allow installing on unverified PRBF2.exe / RendDX9.dll builds (advanced)",

    sec_log: "Runtime Log Preview",
    btn_copy_full_log: "Copy Full Log",
    btn_refresh: "Refresh",
};

pub const PT: Strings = Strings {
    brand_sub: "Instalador, Atualizador e Configurador .INI (100% Cliente)",
    target_lbl: "ALVO: ",
    release_lbl: "VERSÃO: ",
    target_unverified: "BUILD NÃO VERIFICADO",
    target_invalid: "PASTA INVÁLIDA",
    target_none: "SEM PASTA",
    release_checking: "VERIFICANDO...",
    release_offline: "OFFLINE",

    dir_label: "PASTA PR:BF2 ::",
    dir_hint: "Selecione a pasta contendo PRBF2.exe e RendDX9.dll",
    dir_dialog_title: "Selecionar Pasta do Project Reality: BF2",
    browse: "Procurar...",
    detected: "Detectado",
    rescan: "Reexaminar",
    tab_install: "Instalar e Atualizar",
    tab_opti: "Opti (pr_opti.ini)",
    tab_qol: "QoL (pr_qol.ini)",
    tab_diag_linux: "Diagnóstico e Linux",
    tab_diag: "Diagnóstico",
    check_updates: "Buscar Atualizações",

    busy_prefix: "OCUPADO :: ",
    status_prefix: "STATUS :: ",
    ready_default: "PRONTO :: Gerenciador de DLLs 100% cliente",
    footer_hint_ini: "Ctrl+S Salvar · Esc Limpar Filtro · 100% Cliente",
    footer_hint_default: "100% Cliente · PR:BF2 Original Intacto",

    update_and_restart: "Atualizar e Reiniciar",

    checking_updates: "Verificando atualizações...",
    checking_manifest: "Verificando manifesto de versão...",
    offline_github_msg: "Offline — não foi possível acessar o GitHub Releases (clique em Buscar Atualizações).",
    runtime_installed_ok: "DLLs de runtime instaladas com sucesso.",
    uninstalled_ok: "Desinstalado e arquivos originais restaurados.",
    copied_full_log: "Log completo copiado para a área de transferência.",
    copied_wine_launch: "Opção de inicialização Steam/Proton copiada.",

    sec_components: "Componentes de Runtime",
    sec_components_sub: "Alternáveis · DLLs originais salvos automaticamente",
    invalid_dir_callout: "Selecione acima uma pasta válida do Project Reality: BF2 contendo PRBF2.exe e RendDX9.dll.",
    comp_opti_title: "PR Opti — Desempenho",
    comp_opti_desc: "Instancing SM 3.0 por hardware, culling/OverGrowth multi-thread em núcleos físicos, alocador seguro e ~4x carregamentos mais rápidos.",
    comp_qol_title: "PR QoL — Gráficos, Áudio e Correções",
    comp_qol_desc: "Raw Input, interpolação de rede, frame pacer, AF 16x, MSAA ATOC, sombras 2048-4096px, áudio 3D e correções verificadas.",
    comp_oal_title: "OpenAL Soft Áudio 3D + HRTF",
    comp_oal_desc: "OpenAL Soft 1.25.2 — reduz travamentos de áudio, adiciona EAX 3.0/5.0, HRTF binaural e hot-plug; faz backup da DLL Creative original.",
    comp_oal_missing_desc: "OpenAL Soft 1.25.2 (reduz picos de áudio, adiciona HRTF e EAX 3/5) — compile runtime/openal/build_openal.sh para instalar localmente.",
    st_not_installed: "NÃO INSTALADO",
    st_up_to_date: "ATUALIZADO",
    st_update: "ATUALIZAR",
    st_new_build: "nova compilação",
    st_modified: "MODIFICADO",
    st_manual_install: "INSTALAÇÃO MANUAL",
    st_not_in_source: "AUSENTE NA FONTE",
    st_all_up_to_date: "TUDO ATUALIZADO",
    btn_install: "Instalar",
    btn_reinstall: "Reinstalar",
    btn_update: "Atualizar",
    btn_repair: "Reparar",
    btn_adopt: "Adotar",
    btn_uninstall: "Desinstalar",
    btn_restore_stock: "Restaurar Original",
    whats_new_prefix: "Novidades na v",
    chain_active_msg: "Encadeamento ativo: d3d9.dll de terceiros -> d3d9_chain.dll",
    chain_detected_msg: "Detectada d3d9.dll de terceiros (ex.: DXVK/ReShade). Ao instalar, ela será preservada como d3d9_chain.dll e encadeada automaticamente.",
    btn_install_update_all: "INSTALAR / ATUALIZAR TUDO",
    btn_install_update_both: "INSTALAR / ATUALIZAR AMBOS",
    btn_uninstall_all: "Desinstalar Tudo / Restaurar",
    chk_purge_ini: "Remover .ini / .log",
    chk_purge_ini_tip: "Também apaga pr_opti.ini, pr_qol.ini e arquivos .log ao desinstalar.",

    sec_source: "Fonte de Atualização e Início",
    latest_prefix: "Recente v",
    btn_configure: "Configurar",
    btn_hide: "Ocultar",
    chk_check_on_launch: "Verificar atualizações ao iniciar",
    chk_auto_update_mgr: "Auto-atualizar Gerenciador ao iniciar",
    chk_auto_update_mgr_tip: "Baixa automaticamente, verifica SHA-256 e reinicia quando sair uma nova versão do PR Opti Manager.",
    active_source_prefix: "Fonte ativa: ",
    btn_open_releases_arrows: "Abrir Releases »",
    btn_open_releases: "Abrir Releases",
    src_github: "GitHub Releases",
    src_local_dir: "Pasta Local de DLLs",
    src_local_zip: "Pacote ZIP Local",
    src_custom_url: "URL de Manifesto",
    lbl_repo: "Repositório:",
    lbl_dll_folder: "Pasta DLL:",
    lbl_zip_bundle: "Pacote ZIP:",
    lbl_manifest_url: "URL Manifesto:",
    hint_local_dir: "Caminho para runtime/build com as DLLs",
    hint_local_zip: "Caminho para pr-opti-runtime-vX.Y.Z.zip",
    available_lbl: "DISPONÍVEL:",

    sec_activity: "Registro de Atividades",
    btn_clear: "Limpar",

    presets_lbl: "PERFIS:",
    preset_recommended: "Recomendado",
    preset_safe_1t: "Seguro (1T)",
    preset_load_time: "Carregamento",
    preset_off: "Desligar",
    preset_off_tip: "Desativar chave geral do PR Opti",
    preset_bugfixes_only: "Só Correções",
    preset_disable_all: "Desativar Tudo",
    unsaved_tag: "NÃO SALVO",
    btn_reload: "Recarregar",
    btn_save_opti: "Salvar pr_opti.ini",
    btn_save_qol: "Salvar pr_qol.ini",
    opti_filter_hint: "Filtrar nome ou chave...",
    qol_filter_hint: "Filtrar (hrtf, sombra, af)...",
    on_word: "ON",

    cat_all: "[ TODOS ]",
    cat_graphics: "GRÁFICOS",
    cat_audio: "ÁUDIO",
    cat_input: "ENTRADA",
    cat_network: "REDE",
    cat_bugfixes: "CORREÇÕES",

    opti_master_disabled: "A chave geral do PR Opti está desativada — as opções abaixo não terão efeito até serem ativadas.",
    opti_sec_general: "Geral",
    opti_sec_general_sub: "Controles principais do pr_opti.dll",
    opti_sec_tier1: "Nível 1 — Otimizações de CPU Single-Thread",
    opti_sec_tier1_sub: "Zero sobrecarga de threads",
    opti_sec_tier2: "Nível 2 — Paralelização com Worker Threads",
    opti_sec_tier2_sub: "Pool otimizado para núcleos físicos",
    opti_sec_load: "Otimizações de Carregamento",
    opti_sec_load_sub: "Carregamento de mapas de ~80s para ~20s",
    opti_general: [
        SettingText { title: "Ativar hooks de runtime do PR Opti", desc: "Chave geral para todos os hooks de CPU, renderizador e carregamento do pr_opti.dll." },
        SettingText { title: "Gravar estatísticas em pr_opti.log", desc: "Registra hooks ativos, censo de hardware/overlays e tempos de carregamento (rotaciona por sessão)." },
        SettingText { title: "Gravar relatório de crash e minidump em CTD", desc: "Captura pr_opti_crash.log + pr_opti_crash.dmp compacto em caso de fechamento inesperado." },
    ],
    opti_tier1: [
        SettingText { title: "Preparo de oclusão e arena plana de planos", desc: "Achata o armazenamento de planos de oclusão para testes de visibilidade mais rápidos em cache." },
        SettingText { title: "Atualizações planas de ObjectMgr / PhysicsNode / FrameInterp", desc: "Substitui travessias de ponteiros encadeados nos loops de simulação e interpolação." },
        SettingText { title: "Pular coleta vazia de luzes dinâmicas visíveis", desc: "Evita trabalho redundante por objeto quando não há luzes dinâmicas ativas." },
        SettingText { title: "Vinculação direta de constantes de shader D3D9", desc: "Elimina indireções extras de wrappers ao enviar constantes de shader." },
        SettingText { title: "Instancing por hardware D3D9 SM 3.0 (StaticMesh e OverGrowth)", desc: "Agrupa objetos estáticos e vegetação repetidos em draw calls instanciados (-62% a -72% DCs)." },
        SettingText { title: "Cache de Terrain drawDetailPass e deduplicação de parâmetros", desc: "Armazena técnicas de efeito de terreno em cache e evita envios repetidos." },
        SettingText { title: "Renderização rápida de HUD e nós Split/Cull", desc: "Otimiza caminhos por quadro do Ref2, HudManager, SplitNode e CullNode." },
    ],
    opti_tier2_bools: [
        SettingText { title: "Oclusão (culling) paralela", desc: "Divide testes de visibilidade de oclusores entre threads auxiliares." },
        SettingText { title: "Enfileiramento paralelo de ObjectDrawer e fusão de filas", desc: "Constrói listas de desenho em paralelo e mescla antes do envio." },
        SettingText { title: "Sobreposição assíncrona de ParticleMgr / BfSound", desc: "Executa atualizações de partículas e áudio em paralelo com o renderizador." },
        SettingText { title: "Culling paralelo de OverGrowth e enfileiramento de StaticMesh", desc: "Paraleliza a visibilidade da vegetação e o enfileiramento de malhas estáticas." },
    ],
    opti_threads: SettingText {
        title: "Quantidade de worker threads",
        desc: "0 = automático (baseado nos núcleos físicos da CPU, máx. 4); recomendado para todas as CPUs.",
    },
    opti_load: [
        SettingText { title: "Ignorar timeout do antigo GameSpy", desc: "Remove a pausa inicial aguardando servidores GameSpy desativados." },
        SettingText { title: "Pular recarga redundante de shaders no boot", desc: "Evita compilar todo o conjunto de shaders duas vezes na inicialização." },
        SettingText { title: "Corrigir leitura dupla do cache .cfx", desc: "Lê cada arquivo de shader .cfx em cache apenas uma vez por mapa." },
        SettingText { title: "Índice hash unificado O(1) de arquivos", desc: "Substitui varreduras lineares de arquivos ZIP por uma tabela hash O(1)." },
        SettingText { title: "Parser de console sem alocações e busca O(1)", desc: "Acelera a leitura de milhares de comandos .con durante o carregamento." },
        SettingText { title: "Pré-descompressão paralela de assets ZIP", desc: "Descomprime texturas, malhas e áudio em paralelo antes do envio à GPU." },
        SettingText { title: "Cache O(1) de texturas de HUD e NameTree", desc: "Elimina buscas quadráticas de templates e texturas de HUD ao iniciar o mapa." },
        SettingText { title: "Sondagem rápida de frequência da CPU no boot", desc: "Reduz o Sleep de 1000ms da detecção de MHz na inicialização para 20ms (~1,0s economizado)." },
        SettingText { title: "Cache binário persistente de shaders .fx", desc: "Salva shaders D3DX .fx compilados em disco para reduzir ~4,4s da tela preta inicial." },
        SettingText { title: "Carregador rápido de texturas Swiff/UI", desc: "Pula geração desnecessária de mipmaps e dithering por CPU na UI (~1,2s economizado)." },
        SettingText { title: "Compilação tardia de shaders sob demanda (opcional)", desc: "Desligado por padrão para evitar engasgos durante a partida." },
    ],

    qol_master_disabled: "A chave geral do PR QoL está desativada — ative-a em [ TODOS ] -> Geral para aplicar alterações.",
    qol_sec_general: "Geral",
    qol_sec_general_sub: "Controles principais do pr_qol.dll · Efeito na próxima inicialização",
    qol_general: [
        SettingText { title: "Ativar hooks do PR QoL", desc: "Chave geral para todos os hooks de Gráficos, Áudio, Entrada, Rede e Correções." },
        SettingText { title: "Gravar status e telemetria em pr_qol.log", desc: "Registra módulos detectados, estatísticas do OpenAL e correções ativas (rotaciona por sessão)." },
        SettingText { title: "Gravar relatório de crash e minidump em CTD", desc: "Captura pr_opti_crash.log + pr_opti_crash.dmp compacto em caso de crash." },
    ],

    qol_sec_graphics: "Gráficos e Fidelidade Visual",
    qol_sec_graphics_sub: "Filtragem anisotrópica, MSAA ATOC e sombras solares",
    qol_graphics: [
        SettingText { title: "Filtragem anisotrópica do mundo", desc: "Remove os limites originais de 2x em terreno/estáticos e 4x em estradas/veículos." },
        SettingText { title: "Desvio (LOD bias) de mipmap de texturas", desc: "0.00 = padrão; -0.25 a -0.50 deixa o solo e estradas mais nítidos." },
        SettingText { title: "MSAA Alpha-to-Coverage e correção AMD/Intel", desc: "Suaviza cercas, arames e folhagens recortadas com MSAA em todas as GPUs." },
        SettingText { title: "Resolução do mapa de sombras dinâmicas", desc: "Aumenta a resolução das sombras solares dinâmicas acima dos 1024px originais." },
        SettingText { title: "Sombras solares travadas em texels do mundo", desc: "Elimina cintilação e serrilhado móvel nas bordas das sombras ao movimentar a câmera." },
    ],
    combo_vanilla_af: "Original (2x/4x)",
    combo_16x_rec: "16x AF (Recomendado)",
    combo_stock_1024: "Original (1024px)",
    combo_2048_rec: "2048px (Recomendado)",
    combo_4096_ultra: "4096px (Ultra)",

    qol_sec_pacing: "Latência de Exibição e Frame Pacing",
    qol_sec_pacing_sub: "Ritmo preciso de quadros, limites de FPS e fila da GPU",
    qol_pacing: [
        SettingText { title: "Frame pacer híbrido WaitableTimer + QPC", desc: "Substitui o sleep impreciso da engine por ritmo de baixo jitter e esperas limpas de GPU." },
        SettingText { title: "Modo de pacing", desc: "Fixo = limite QPC; Reflex = reduz fila da GPU; Latent VSync = sincroniza com DWM VBlank." },
        SettingText { title: "Limite de FPS em jogo", desc: "0 = usa lockFPS da engine; ajuste para a taxa do monitor ou valor preferido." },
        SettingText { title: "Limite de FPS nos menus", desc: "0 = sem limite; reduz consumo da GPU e coil whine nos menus." },
        SettingText { title: "Limite de FPS em segundo plano (Alt-Tab)", desc: "0 = comportamento padrão; reduz FPS quando a janela está minimizada/inativa." },
        SettingText { title: "Limite de quadros pré-renderizados da GPU", desc: "Controla a fila máxima de quadros; Estrito reduz a latência de clique até a tela." },
        SettingText { title: "Relógio de interpolação em precisão dupla", desc: "Evita engasgos de precisão float32 após 2+ horas contínuas de jogo." },
        SettingText { title: "Proteção de teleporte 3D e soldados sentados", desc: "Mantém caças suaves em mergulho/subida, bloqueia arrastos horizontais e ancora passageiros." },
    ],
    combo_pacer_fixed: "Fixo (Padrão)",
    combo_pacer_reflex: "Reflex (Anti-Fila GPU)",
    combo_pacer_latent: "Latent VSync (DWM VBlank)",
    combo_ra_default: "Padrão (2, Melhor FPS)",
    combo_ra_strict: "Estrito 0-Fila (Menor Latência)",

    qol_sec_audio: "Áudio e Motor 3D OpenAL Soft",
    qol_sec_audio_sub: "HRTF binaural, 128 vozes, suavização do ouvinte e hot-plug",
    oal_detected_banner: "OpenAL Soft BF2OpenAL.dll detectada — HRTF, EAX 3.0/5.0, limitador de pico e hot-plug estão ativos.",
    oal_stock_banner: "BF2OpenAL.dll Creative 2005 original detectada — instale o OpenAL Soft na aba Instalar para reduzir travamentos de áudio e habilitar HRTF.",
    btn_open_install: "Ir p/ Instalar",
    qol_audio: [
        SettingText { title: "HRTF binaural do OpenAL Soft", desc: "Espacialização 3D direcional para fones de ouvido (requer OpenAL Soft BF2OpenAL.dll)." },
        SettingText { title: "ID do perfil HRTF", desc: "-1 = padrão / alsoft.ini; 0–64 = índice específico ALC_HRTF_ID_SOFT." },
        SettingText { title: "Vozes de áudio 3D simultâneas", desc: "Eleva o limite de 32 vozes do perfil Alto para evitar corte de tiros e explosões." },
        SettingText { title: "Orientação 3D do ouvinte na taxa de quadros", desc: "Atualiza a rotação da cabeça a cada quadro, eliminando degraus de 33ms em 120-240Hz." },
        SettingText { title: "Limitador de pico de saída do OpenAL Soft", desc: "Evita distorção digital severa em barragens de artilharia e explosões próximas." },
        SettingText { title: "Monitor de hot-plug e reabertura automática de áudio", desc: "Alterna automaticamente o OpenAL Soft para headsets USB/Bluetooth recém-conectados." },
        SettingText { title: "Limitador Doppler para teleporte e velocidade supersônica", desc: "Corrige estalos agudos ao nascer, sair de veículos ou trocar de câmera." },
        SettingText { title: "Correção de overflow de detecção de RAM >4 GB no áudio", desc: "Corrige o erro de 32 bits que forçava PCs modernos ao buffer de áudio Baixo." },
    ],
    combo_hrtf_auto: "Auto / alsoft.ini",
    combo_hrtf_on: "Ligado — Fones",
    combo_hrtf_on_rec: "Ligado — Fones (Recomendado)",
    combo_hrtf_off: "Desligado — Caixas",
    combo_voices_stock: "Original (16/32/32/128)",
    combo_voices_64: "64 vozes",
    combo_voices_128_rec: "128 vozes (Recomendado)",
    voices_unit: "vozes",

    qol_sec_volume: "Ergonomia de Volume e Protetores Auriculares",
    qol_sec_volume_sub: "Atenuação WASAPI só no jogo · PRMumble permanece intacto",
    qol_volume: [
        SettingText { title: "Volume do jogo em Alt-Tab / segundo plano", desc: "1.00 = desativado; reduz suavemente o áudio do jogo ao alternar de janela." },
        SettingText { title: "Volume nos menus / tela de carregamento", desc: "1.00 = desativado; abaixa o som alto dos menus enquanto aguarda o mapa." },
        SettingText { title: "Tecla de atalho dos protetores auriculares (Earplugs)", desc: "Atenua instantaneamente veículos e helicópteros mantendo o rádio do esquadrão claro." },
        SettingText { title: "Nível de volume dos protetores auriculares", desc: "Volume do jogo quando os protetores estão ativos (0.25 = 25%)." },
    ],
    combo_disabled: "Desativado",

    qol_sec_input: "Modernização de Entrada",
    qol_sec_input_sub: "Elimina perdas de DirectInput em alto polling e travas de zona morta",
    qol_input_bools: [
        SettingText { title: "Mira de mouse por Raw Input (WM_INPUT)", desc: "Elimina estouro de buffer DirectInput em 1k-8kHz e jitter de 15,6ms." },
        SettingText { title: "Correção de estouro do DirectInput no teclado", desc: "Expande a fila do teclado para 1024 eventos sem descartar teclas pressionadas." },
        SettingText { title: "Remover zona morta de mira de 0.001 por tick", desc: "Corrige o retorno de micro-ajustes em mouses de alto DPI e tiros de precisão." },
        SettingText { title: "Preservar resíduo de quantização de mira 1/2048", desc: "Mantém movimentos sub-quânticos do mouse entre ticks de simulação de 30 Hz." },
        SettingText { title: "Preservar cliques e toques rápidos (<33ms)", desc: "Garante que cliques rápidos de um quadro sejam registrados na simulação de 30 Hz." },
        SettingText { title: "Corrigir congelamento ao desconectar joystick / HOTAS", desc: "Evita loops infinitos de DirectInput Acquire() ao desconectar periféricos." },
    ],
    qol_hw_cursor: SettingText {
        title: "Cursor de hardware do SO no PR (rhooks.dll)",
        desc: "Auto respeita o PRLauncher; Forçar ON/OFF executa pr.hardwaremouse 1/0 no jogo.",
    },
    combo_hc_auto: "Auto (PRLauncher)",
    combo_hc_on: "Forçar ON (pr.hardwaremouse 1)",
    combo_hc_off: "Forçar OFF (pr.hardwaremouse 0)",

    qol_sec_aim: "Escala de Mira e Óptica (Opcional)",
    qol_sec_aim_sub: "Limitado estritamente aos limites originais de rotação",
    qol_aim: [
        SettingText { title: "Uniform Soldier Aiming / escala focal de óptica", desc: "Iguala a sensação do mouse entre diferentes aumentos (respeitando o limite original)." },
        SettingText { title: "Coeficiente de distância de monitor USA", desc: "0.00 = distância focal (0% MD), 1.00 = FOV linear, 1.33 = padrão BF4 USA." },
        SettingText { title: "Multiplicador de sensibilidade em ADS", desc: "1.00 = original; ajusta mira metálica, red dot e lunetas (<= limite original)." },
    ],

    qol_sec_net: "Compensação de Rede, Socket e Interpolação Remota",
    qol_sec_net_sub: "Suavização de infantaria remota ligada por padrão; demais opções opcionais",
    qol_net: [
        SettingText { title: "Proteger GSInterpolationTime contra setConnectionType", desc: "Impede que scripts de entrada do servidor sobrescrevam sua interpolação." },
        SettingText { title: "Promover perfil de conexão para Nível 5 / LAN", desc: "Usa a taxa máxima de atualização de rede do cliente independente do perfil legado." },
        SettingText { title: "Tempo de interpolação", desc: "Janela de interpolação de snapshots no cliente (50-200 ms, padrão 100 ms)." },
        SettingText { title: "Tempo de extrapolação", desc: "Janela máxima de predição em atraso de pacotes (0 = padrão, ou 50-1200 ms, padrão 200 ms)." },
        SettingText { title: "Aumentar buffers UDP e desativar SIO_UDP_CONNRESET", desc: "Eleva buffers recv/send para 512 KB / 256 KB contra perda em rajadas." },
        SettingText { title: "Prioridade Windows qWave QoS / WMM AudioVideo (opcional)", desc: "Marca o tráfego UDP do jogo para prioridade de baixa latência no roteador/Wi-Fi." },
        SettingText { title: "Suavizar rotação, afundamento e saltos de soldados remotos", desc: "Corrige travadas ao girar, afundamento no chão e warps em infantaria remota." },
        SettingText { title: "Corrigir extrapolação e salto 360° de torres e armas fixas", desc: "Corrige travamentos sob jitter e saltos na emenda de 360° em torres remotas." },
        SettingText { title: "Suavizar extrapolação e warps de veículos remotos", desc: "Corrige saltos para frente, picos de velocidade e correção brusca em veículos remotos." },
        SettingText { title: "Corrigir saltos e rejeição de pacotes em projéteis remotos", desc: "Limita underflow do buffer de projéteis e corrige rejeição em picos de latência." },
    ],

    qol_sec_bugs: "Correções Verificadas do PR Original e Janela",
    qol_sec_bugs_sub: "Correções cirúrgicas para falhas confirmadas na engine do PR:BF2",
    qol_bugs: [
        SettingText { title: "Correção de tremor visual nas bordas de mapas de 8km", desc: "Usa transformações WVP relativas à câmera em precisão dupla para eliminar tremor distante." },
        SettingText { title: "Correção de ícones do minimapa em LAA (>2 GB)", desc: "Corrige comparações com sinal que quebravam ícones do minimapa acima de 2 GB." },
        SettingText { title: "Correção do salto de animação da água 3D (25-30s)", desc: "Impede o salto periódico de fase na malha de água 3D a cada ~25-30 segundos." },
        SettingText { title: "GlobalTime de shader em precisão dupla e reset por mapa", desc: "Evita engasgos de shaders de folhagem, nuvens e água em sessões longas." },
        SettingText { title: "Proteção do buffer circular de água (256 células)", desc: "Previne crashes em grandes mapas navais com mais de 256 células de água ativas." },
        SettingText { title: "Correção do material de impacto no GroundEffectBundle", desc: "Restaura a detecção correta de superfície para poeira de pneus e downwash." },
        SettingText { title: "Filtro de path-traversal em URLs do ServerLogoManager", desc: "Bloqueia caracteres de caminho relativo inseguros em URLs de logo de servidor." },
        SettingText { title: "Correção de dessincronia de kit no primeiro spawn", desc: "Corrige o erro de UI onde o kit errado aparecia selecionado no primeiro spawn." },
        SettingText { title: "Proteção de fallback de modo de vídeo", desc: "Evita falhas de inicialização de modo de vídeo em taxas de atualização modernas." },
        SettingText { title: "Piscar ícone na barra de tarefas ao carregar mapa", desc: "Avisa quando o carregamento do mapa termina enquanto você está em Alt-Tab." },
    ],

    sec_support: "Relatório de Erros e Pacote de Suporte",
    btn_export_bundle: "Exportar Pacote (.zip)",
    support_desc: "Reúne todos os logs de runtime (sessão atual e anterior), log do loader, relatórios de crash/minidumps, arquivos .ini e verificação SHA-256 em um único ZIP.",
    crash_detected_banner: "Relatório de crash detectado (pr_opti_crash.log). Exporte um Pacote de Suporte acima e anexe-o ao reportar o problema.",
    crash_rotate_note: "Relatórios de crash rotacionam automaticamente após uma execução limpa.",
    btn_clear_crash: "Dispensar / Limpar Crash",
    logs_rotate_note: "Logs rotacionam a cada execução (atual + .prev.log) e usam %LOCALAPPDATA%\\PROpti\\logs se o PR:BF2 estiver em Arquivos de Programas.",

    sec_wine: "Assistente de Override DLL Linux / Wine / Proton",
    sec_wine_sub: "Defina opção de inicialização Steam/Proton ou aplique no user.reg",
    btn_copy: "Copiar",
    wine_hint: "Pasta contendo user.reg",
    wine_ok_tag: "user.reg: d3d9=native,builtin OK",
    wine_missing_tag: "user.reg: override d3d9 ausente",
    btn_add_wine_override: "Adicionar d3d9=native,builtin ao user.reg",
    btn_set_native_builtin: "Definir native,builtin",
    wine_not_found_tag: "user.reg não encontrado no prefixo",

    sec_verify: "Verificação de Arquivos (SHA-256)",
    sec_verify_sub: "Passe o mouse no resumo para ver o SHA-256 completo",
    btn_open_game_folder: "Abrir Pasta do Jogo",
    col_file: "ARQUIVO",
    col_sha: "SHA-256 (CURTO)",
    col_identity: "IDENTIDADE",
    tag_pr_verified: "PR VERIFICADO",
    tag_stock_retail: "ORIGINAL RETAIL",
    tag_stock_creative: "CREATIVE 2005 ORIGINAL",
    tag_openal_soft: "OPENAL SOFT",
    tag_propti_loader: "LOADER PR OPTI",
    tag_chained: "ENCADEADO",
    hash_present: "presente",
    hash_not_present: "(ausente)",
    no_game_folder: "Nenhuma pasta do jogo selecionada.",
    chk_allow_unverified: "Permitir instalar em builds não verificados de PRBF2.exe / RendDX9.dll (avançado)",

    sec_log: "Prévia do Log de Runtime",
    btn_copy_full_log: "Copiar Log Completo",
    btn_refresh: "Atualizar",
};

pub const RU: Strings = Strings {
    brand_sub: "Клиентский установщик, обновлятор и редактор .INI",
    target_lbl: "ЦЕЛЬ: ",
    release_lbl: "РЕЛИЗ: ",
    target_unverified: "НЕПРОВЕРЕННАЯ СБОРКА",
    target_invalid: "НЕВЕРНАЯ ПАПКА",
    target_none: "НЕТ ПАПКИ",
    release_checking: "ПРОВЕРКА...",
    release_offline: "ОФФЛАЙН",

    dir_label: "ПАПКА PR:BF2 ::",
    dir_hint: "Выберите папку с PRBF2.exe и RendDX9.dll",
    dir_dialog_title: "Выберите папку Project Reality: BF2",
    browse: "Обзор...",
    detected: "Найдено",
    rescan: "Обновить",
    tab_install: "Установка и обн.",
    tab_opti: "Opti (pr_opti.ini)",
    tab_qol: "QoL (pr_qol.ini)",
    tab_diag_linux: "Диагностика и Linux",
    tab_diag: "Диагностика",
    check_updates: "Проверить обн.",

    busy_prefix: "ВЫПОЛНЕНИЕ :: ",
    status_prefix: "СТАТУС :: ",
    ready_default: "ГОТОВО :: Клиентский менеджер runtime DLL",
    footer_hint_ini: "Ctrl+S Сохранить · Esc Сброс фильтра · 100% Клиент",
    footer_hint_default: "100% Клиент · Оригинальный PR:BF2 не изменён",

    update_and_restart: "Обновить и перезапустить",

    checking_updates: "Проверка обновлений...",
    checking_manifest: "Загрузка манифеста релиза...",
    offline_github_msg: "Оффлайн — не удалось связаться с GitHub Releases (нажмите «Проверить обн.»).",
    runtime_installed_ok: "Runtime DLL успешно установлены.",
    uninstalled_ok: "Удалено, оригинальные файлы восстановлены.",
    copied_full_log: "Полный лог скопирован в буфер обмена.",
    copied_wine_launch: "Параметр запуска Steam/Proton скопирован.",

    sec_components: "Компоненты Runtime",
    sec_components_sub: "Переключаемые · Оригинальные DLL сохраняются автоматически",
    invalid_dir_callout: "Укажите выше корректную папку Project Reality: BF2 с файлами PRBF2.exe и RendDX9.dll.",
    comp_opti_title: "PR Opti — Производительность",
    comp_opti_desc: "Аппаратный инстансинг SM 3.0, многопоточный culling/OverGrowth на физ. ядрах, потокобезопасный аллокатор и ~4x ускорение загрузок.",
    comp_qol_title: "PR QoL — Графика, звук и фиксы",
    comp_qol_desc: "Raw Input, сетевая интерполяция, фрейм-пейсер, 16x AF, MSAA ATOC, тени 2048-4096px, 3D-звук и проверенные фиксы.",
    comp_oal_title: "OpenAL Soft 3D-звук + HRTF",
    comp_oal_desc: "OpenAL Soft 1.25.2 — убирает фризы звука, добавляет EAX 3.0/5.0, бинауральный HRTF и hot-plug; сохраняет бэкап Creative DLL.",
    comp_oal_missing_desc: "OpenAL Soft 1.25.2 (убирает звуковые фризы, добавляет HRTF и EAX 3/5) — соберите runtime/openal/build_openal.sh для локальной установки.",
    st_not_installed: "НЕ УСТАНОВЛЕНО",
    st_up_to_date: "АКТУАЛЬНО",
    st_update: "ОБНОВЛЕНИЕ",
    st_new_build: "новая сборка",
    st_modified: "ИЗМЕНЕНО",
    st_manual_install: "РУЧНАЯ УСТАНОВКА",
    st_not_in_source: "НЕТ В ИСТОЧНИКЕ",
    st_all_up_to_date: "ВСЁ АКТУАЛЬНО",
    btn_install: "Установить",
    btn_reinstall: "Переустан.",
    btn_update: "Обновить",
    btn_repair: "Починить",
    btn_adopt: "Принять",
    btn_uninstall: "Удалить",
    btn_restore_stock: "Вернуть оригинал",
    whats_new_prefix: "Новое в v",
    chain_active_msg: "Цепочка активна: сторонний d3d9.dll -> d3d9_chain.dll",
    chain_detected_msg: "Обнаружен сторонний d3d9.dll (напр., DXVK/ReShade). При установке он сохранится как d3d9_chain.dll и подключится цепочкой.",
    btn_install_update_all: "УСТАНОВИТЬ / ОБНОВИТЬ ВСЁ",
    btn_install_update_both: "УСТАНОВИТЬ / ОБНОВИТЬ ОБА",
    btn_uninstall_all: "Удалить всё / Восстановить",
    chk_purge_ini: "Удалять .ini / .log",
    chk_purge_ini_tip: "Также удалять pr_opti.ini, pr_qol.ini и файлы .log при удалении.",

    sec_source: "Источник обновлений и запуск",
    latest_prefix: "Релиз v",
    btn_configure: "Настроить",
    btn_hide: "Скрыть",
    chk_check_on_launch: "Проверять обновления при запуске",
    chk_auto_update_mgr: "Автообновление менеджера при запуске",
    chk_auto_update_mgr_tip: "Автоматически скачивает, проверяет SHA-256 и перезапускает менеджер при выходе новой версии.",
    active_source_prefix: "Активный источник: ",
    btn_open_releases_arrows: "Релизы GitHub »",
    btn_open_releases: "Релизы GitHub",
    src_github: "GitHub Releases",
    src_local_dir: "Локальная папка DLL",
    src_local_zip: "Локальный ZIP-архив",
    src_custom_url: "Свой URL манифеста",
    lbl_repo: "Репозиторий:",
    lbl_dll_folder: "Папка DLL:",
    lbl_zip_bundle: "ZIP-архив:",
    lbl_manifest_url: "URL манифеста:",
    hint_local_dir: "Путь к runtime/build с файлами DLL",
    hint_local_zip: "Путь к pr-opti-runtime-vX.Y.Z.zip",
    available_lbl: "ДОСТУПНО:",

    sec_activity: "Журнал действий",
    btn_clear: "Очистить",

    presets_lbl: "ПРЕСЕТЫ:",
    preset_recommended: "Рекомендуемый",
    preset_safe_1t: "Безопасный (1T)",
    preset_load_time: "Загрузка",
    preset_off: "Выкл",
    preset_off_tip: "Отключить главный переключатель PR Opti",
    preset_bugfixes_only: "Только фиксы",
    preset_disable_all: "Отключить всё",
    unsaved_tag: "НЕ СОХРАНЕНО",
    btn_reload: "Сбросить",
    btn_save_opti: "Сохранить pr_opti.ini",
    btn_save_qol: "Сохранить pr_qol.ini",
    opti_filter_hint: "Фильтр / ключ...",
    qol_filter_hint: "Поиск (hrtf, тени, af)...",
    on_word: "ВКЛ",

    cat_all: "[ ВСЕ ]",
    cat_graphics: "ГРАФИКА",
    cat_audio: "ЗВУК",
    cat_input: "УПРАВЛЕНИЕ",
    cat_network: "СЕТЬ",
    cat_bugfixes: "ФИКСЫ",

    opti_master_disabled: "Главный переключатель PR Opti отключён — параметры ниже не будут действовать до включения.",
    opti_sec_general: "Общие",
    opti_sec_general_sub: "Основные переключатели pr_opti.dll",
    opti_sec_tier1: "Уровень 1 — Однопоточные оптимизации CPU",
    opti_sec_tier1_sub: "Нулевые накладные расходы на потоки",
    opti_sec_tier2: "Уровень 2 — Многопоточность (Worker Pool)",
    opti_sec_tier2_sub: "Пул потоков с учётом физических ядер",
    opti_sec_load: "Ускорение загрузки карт и игры",
    opti_sec_load_sub: "Загрузка карт с ~80 с до ~20 с",
    opti_general: [
        SettingText { title: "Включить runtime-хуки PR Opti", desc: "Главный переключатель всех оптимизаций CPU, рендера и загрузки в pr_opti.dll." },
        SettingText { title: "Писать статистику запуска и работы в pr_opti.log", desc: "Логирует активные хуки, железо/оверлеи и время загрузки (ротация каждый запуск)." },
        SettingText { title: "Создавать краш-репорт и минидамп при вылете", desc: "Сохраняет pr_opti_crash.log и компактный pr_opti_crash.dmp при CTD для диагностики." },
    ],
    opti_tier1: [
        SettingText { title: "Подготовка окклюдеров и плоская арена плоскостей", desc: "Укладывает плоскости окклюзии в линейную память для быстрого кэшируемого отсечения." },
        SettingText { title: "Плоские проходы ObjectMgr / PhysicsNode / FrameInterp", desc: "Заменяет обход связных списков линейным в циклах симуляции и интерполяции." },
        SettingText { title: "Быстрый пропуск пустого сбора динамических источников света", desc: "Пропускает лишний сбор освещения на объектах, когда активных ламп нет." },
        SettingText { title: "Прямая передача констант шейдеров D3D9", desc: "Убирает лишние прослойки при загрузке констант шейдеров в рендере." },
        SettingText { title: "Аппаратный инстансинг D3D9 SM 3.0 (StaticMesh и OverGrowth)", desc: "Объединяет повторяющиеся статики и растительность в инстансированные draw call (-62%..-72% DCs)." },
        SettingText { title: "Кэш Terrain drawDetailPass и дедупликация параметров", desc: "Кэширует техники эффектов ландшафта и убирает повторную отправку параметров." },
        SettingText { title: "Ускорение рендера HUD и узлов Split/Cull", desc: "Оптимизирует покадровые пути Ref2, HudManager, SplitNode и CullNode." },
    ],
    opti_tier2_bools: [
        SettingText { title: "Параллельное отсечение окклюдеров", desc: "Распределяет проверки видимости окклюдеров по рабочим потокам." },
        SettingText { title: "Параллельная сборка очередей ObjectDrawer", desc: "Формирует списки отрисовки в потоках и сливает перед отправкой в GPU." },
        SettingText { title: "Асинхронное перекрытие ParticleMgr / BfSound", desc: "Выполняет обновление частиц и звука параллельно с работой рендера." },
        SettingText { title: "Параллельный culling OverGrowth и очередь StaticMesh", desc: "Распараллеливает отсечение листвы и постановку статических мешей в очередь." },
    ],
    opti_threads: SettingText {
        title: "Количество рабочих потоков",
        desc: "0 = авто (по физическим ядрам CPU, макс. 4); рекомендуется для всех процессоров.",
    },
    opti_load: [
        SettingText { title: "Пропуск мёртвого таймаута GameSpy", desc: "Убирает зависание при запуске из-за ожидания закрытых серверов GameSpy." },
        SettingText { title: "Пропуск повторной компиляции шейдеров при старте", desc: "Исключает двойную компиляцию всего набора шейдеров на первом запуске." },
        SettingText { title: "Фикс двойного чтения кэша шейдеров .cfx", desc: "Читает каждый кэшированный .cfx один раз вместо двух при загрузке карты." },
        SettingText { title: "Единый O(1) хэш-индекс архивов", desc: "Заменяет линейный перебор ZIP-архивов мгновенным поиском O(1)." },
        SettingText { title: "Парсер консоли без аллокаций и O(1)-поиск", desc: "Ускоряет разбор тысяч команд .con при загрузке карты." },
        SettingText { title: "Параллельная распаковка ассетов из ZIP при загрузке", desc: "Распаковывает текстуры, меши и звук в фоне заранее перед загрузкой." },
        SettingText { title: "O(1)-кэш текстур HUD и NameTree", desc: "Устраняет квадратичный поиск шаблонов и текстур HUD на старте карты." },
        SettingText { title: "Быстрый замер частоты CPU при запуске", desc: "Сокращает стартовую паузу Sleep(1000мс) замера МГц до 20мс (~1,0 с экономии)." },
        SettingText { title: "Постоянный бинарный кэш шейдеров .fx", desc: "Кэширует скомпилированные D3DX .fx на диске, сокращая чёрный экран на ~4,4 с." },
        SettingText { title: "Быстрый загрузчик UI-текстур Swiff", desc: "Пропускает лишнюю генерацию мипмапов и дизеринг на CPU для UI (~1,2 с экономии)." },
        SettingText { title: "Отложенная ленивая компиляция шейдеров (опция)", desc: "Отключено по умолчанию во избежание фризов в середине матча." },
    ],

    qol_master_disabled: "Главный переключатель PR QoL отключён — включите его в [ ВСЕ ] -> Общие для применения настроек.",
    qol_sec_general: "Общие",
    qol_sec_general_sub: "Основные параметры pr_qol.dll · Применяются при следующем запуске",
    qol_general: [
        SettingText { title: "Включить хуки PR QoL", desc: "Главный переключатель всех улучшений графики, звука, управления, сети и фиксов." },
        SettingText { title: "Писать статус хуков и телеметрию в pr_qol.log", desc: "Записывает найденные модули, статистику OpenAL и активные фиксы (ротация каждый запуск)." },
        SettingText { title: "Создавать краш-репорт и минидамп при вылете", desc: "Сохраняет pr_opti_crash.log + компактный pr_opti_crash.dmp при CTD." },
    ],

    qol_sec_graphics: "Графика и визуальное качество",
    qol_sec_graphics_sub: "Анизотропная фильтрация, MSAA ATOC и тени солнца",
    qol_graphics: [
        SettingText { title: "Анизотропная фильтрация мира", desc: "Снимает штатные лимиты 2x для ландшафта/статики и 4x для дорог/техники." },
        SettingText { title: "Смещение мипмапов текстур (LOD bias)", desc: "0.00 = стандарт; -0.25..-0.50 делает землю и дороги заметно чётче." },
        SettingText { title: "MSAA Alpha-to-Coverage и фикс для AMD/Intel", desc: "Сглаживает сетки, провода и листву с MSAA на всех видеокартах." },
        SettingText { title: "Разрешение динамических теней от солнца", desc: "Повышает разрешение карты теней выше штатных 1024px." },
        SettingText { title: "Привязка теней солнца к мировым текселям", desc: "Убирает мерцание и «лесенку» на краях динамических теней при движении." },
    ],
    combo_vanilla_af: "Штатно (2x/4x)",
    combo_16x_rec: "16x AF (Рекомендуется)",
    combo_stock_1024: "Штатно (1024px)",
    combo_2048_rec: "2048px (Рекомендуется)",
    combo_4096_ultra: "4096px (Ультра)",

    qol_sec_pacing: "Задержка вывода и фрейм-пейсинг",
    qol_sec_pacing_sub: "Точный ритм кадров, лимиты FPS и контроль очереди GPU",
    qol_pacing: [
        SettingText { title: "Гибридный фрейм-пейсер WaitableTimer + QPC", desc: "Заменяет грубый sleep движка точным ритмом кадров с низким джиттером." },
        SettingText { title: "Режим фрейм-пейсера", desc: "Fixed = лимит QPC; Reflex = режет очередь GPU; Latent VSync = синхронизация с DWM VBlank." },
        SettingText { title: "Лимит FPS в игре", desc: "0 = использовать lockFPS движка; задайте частоту монитора или нужный предел." },
        SettingText { title: "Лимит FPS в меню", desc: "0 = без лимита; снижает нагрев GPU и свист дросселей в главном меню." },
        SettingText { title: "Лимит FPS в фоне (Alt-Tab)", desc: "0 = стандартно; ограничивает кадры, когда окно игры свёрнуто или неактивно." },
        SettingText { title: "Лимит очереди кадров GPU (render-ahead)", desc: "Ограничивает очередь кадров; «Строгий» снижает задержку отклика." },
        SettingText { title: "Часы интерполяции кадров двойной точности", desc: "Устраняет подёргивания из-за точности float32 спустя 2+ часа непрерывной игры." },
        SettingText { title: "Защита от телепортов в 3D-интерполяции и фикс пассажиров", desc: "Делает пикирование/набор высоты авиации плавным и фиксирует сидящих бойцов." },
    ],
    combo_pacer_fixed: "Fixed (По умолчанию)",
    combo_pacer_reflex: "Reflex (Анти-очередь GPU)",
    combo_pacer_latent: "Latent VSync (DWM VBlank)",
    combo_ra_default: "Стандарт (2, макс. FPS)",
    combo_ra_strict: "Строгий 0 (мин. задержка)",

    qol_sec_audio: "Звук и 3D-движок OpenAL Soft",
    qol_sec_audio_sub: "Бинауральный HRTF, 128 каналов, сглаживание слушателя и hot-plug",
    oal_detected_banner: "Обнаружен OpenAL Soft BF2OpenAL.dll — HRTF, EAX 3.0/5.0, лимитер пиков и hot-plug активны.",
    oal_stock_banner: "Обнаружен оригинальный Creative 2005 BF2OpenAL.dll — установите OpenAL Soft на вкладке «Установка» для HRTF и устранения фризов звука.",
    btn_open_install: "К установке",
    qol_audio: [
        SettingText { title: "Бинауральный HRTF (OpenAL Soft)", desc: "Точное 3D-позиционирование звука для наушников (требуется OpenAL Soft BF2OpenAL.dll)." },
        SettingText { title: "ID профиля HRTF", desc: "-1 = по умолчанию / alsoft.ini; 0–64 = конкретный индекс ALC_HRTF_ID_SOFT." },
        SettingText { title: "Одновременные 3D-голоса звука", desc: "Снимает лимит 32 голосов (High), чтобы выстрелы и взрывы не пропадали в бою." },
        SettingText { title: "Поворот 3D-слушателя на частоте рендера", desc: "Обновляет ориентацию головы каждый кадр, убирая ступеньки HRTF 33мс на 120-240Гц." },
        SettingText { title: "Пиковый лимитер выхода OpenAL Soft", desc: "Убирает резкий цифровой клиппинг при артналётах и взрывах техники." },
        SettingText { title: "Отслеживание hot-plug и автопереподключение звука", desc: "Автоматически переключает OpenAL Soft на подключённые USB/Bluetooth-наушники без перезапуска." },
        SettingText { title: "Ограничитель Доплера при телепортах и резких скачках", desc: "Убирает режущие слух скачки тона при спавне, выходе из техники и смене камеры." },
        SettingText { title: "Фикс переполнения определения ОЗУ >4 ГБ в звуке", desc: "Исправляет 32-битный баг ОЗУ, сбрасывавший аудиобуфер современных ПК в Low." },
    ],
    combo_hrtf_auto: "Авто / alsoft.ini",
    combo_hrtf_on: "Вкл — Наушники",
    combo_hrtf_on_rec: "Вкл — Наушники (Реком.)",
    combo_hrtf_off: "Выкл — Колонки",
    combo_voices_stock: "Штатно (16/32/32/128)",
    combo_voices_64: "64 голоса",
    combo_voices_128_rec: "128 голосов (Реком.)",
    voices_unit: "гол.",

    qol_sec_volume: "Эргономика громкости и беруши",
    qol_sec_volume_sub: "Затухание WASAPI только для игры · PRMumble не затрагивается",
    qol_volume: [
        SettingText { title: "Громкость игры при Alt-Tab / в фоне", desc: "1.00 = выкл; плавно приглушает звук игры, когда окно не в фокусе." },
        SettingText { title: "Громкость в меню и на экране загрузки", desc: "1.00 = выкл; снижает громкость меню во время ожидания загрузки карты." },
        SettingText { title: "Клавиша берушей (Earplugs)", desc: "Мгновенно приглушает рёв техники и вертолётов, оставляя связь отряда чёткой." },
        SettingText { title: "Уровень громкости с берушами", desc: "Громкость игры при включённых берушах (0.25 = 25%)." },
    ],
    combo_disabled: "Отключено",

    qol_sec_input: "Модернизация управления",
    qol_sec_input_sub: "Устраняет потери DirectInput при высоком polling и мёртвую зону",
    qol_input_bools: [
        SettingText { title: "Ввод мыши через Raw Input (WM_INPUT)", desc: "Устраняет переполнение буфера DirectInput на 1-8 кГц и джиттер опроса 15,6мс." },
        SettingText { title: "Фикс переполнения буфера DirectInput клавиатуры", desc: "Расширяет очередь клавиатуры до 1024 событий без потери нажатий." },
        SettingText { title: "Убрать мёртвую зону обзора 0.001 на тик", desc: "Устраняет «прилипание» микродвижений прицела на мышах с высоким DPI." },
        SettingText { title: "Перенос остатка квантования обзора 1/2048", desc: "Сохраняет субквантовые смещения мыши между тиками симуляции 30 Гц." },
        SettingText { title: "Сохранять короткие клики и нажатия (<33мс)", desc: "Гарантирует регистрацию быстрых одиночных кликов на тикрейте 30 Гц." },
        SettingText { title: "Фикс зависания при отключении джойстика / HOTAS", desc: "Предотвращает бесконечный цикл DirectInput Acquire() при отключении периферии." },
    ],
    qol_hw_cursor: SettingText {
        title: "Аппаратный курсор ОС в PR (rhooks.dll)",
        desc: "Авто учитывает PRLauncher; Принудительно ВКЛ/ВЫКЛ выполняет pr.hardwaremouse 1/0.",
    },
    combo_hc_auto: "Авто (PRLauncher)",
    combo_hc_on: "Принуд. ВКЛ (pr.hardwaremouse 1)",
    combo_hc_off: "Принуд. ВЫКЛ (pr.hardwaremouse 0)",

    qol_sec_aim: "Масштабирование прицеливания и оптики (опция)",
    qol_sec_aim_sub: "Строго ограничено штатными лимитами скорости поворота",
    qol_aim: [
        SettingText { title: "Uniform Soldier Aiming / фокусное масштабирование оптики", desc: "Выравнивает ощущение мыши на разной кратности (в пределах штатного лимита)." },
        SettingText { title: "Коэффициент дистанции монитора USA", desc: "0.00 = фокусное (0% MD), 1.00 = линейный FOV, 1.33 = стандарт BF4 USA." },
        SettingText { title: "Множитель чувствительности в прицеле (ADS)", desc: "1.00 = штатно; регулирует чувствительность мушки, коллиматора и оптики." },
    ],

    qol_sec_net: "Сетевая компенсация, сокеты и интерполяция",
    qol_sec_net_sub: "Сглаживание пехоты включено по умолчанию; остальное опционально",
    qol_net: [
        SettingText { title: "Защитить GSInterpolationTime от setConnectionType", desc: "Не даёт скриптам подключения к серверу сбрасывать ваши настройки интерполяции." },
        SettingText { title: "Повысить профиль сети до Tier 5 / LAN", desc: "Использует максимальный клиентский профиль обновления независимо от устаревших настроек." },
        SettingText { title: "Время интерполяции", desc: "Окно клиентской интерполяции снимков (50-200 мс, по умолчанию 100 мс)." },
        SettingText { title: "Время экстраполяции", desc: "Макс. окно предсказания при задержке пакетов (0 = штатно, или 50-1200 мс, стандарт 200 мс)." },
        SettingText { title: "Увеличить буферы UDP-сокета и отключить SIO_UDP_CONNRESET", desc: "Поднимает буферы recv/send до 512 КБ / 256 КБ против потерь при всплесках." },
        SettingText { title: "Приоритет Windows qWave QoS / WMM AudioVideo (опция)", desc: "Маркирует игровой UDP-трафик для приоритета низкой задержки на роутере/Wi-Fi." },
        SettingText { title: "Сглаживание поворота, проседания и рывков пехоты", desc: "Исправляет рывки поворота, проседание стоящей пехоты и телепорты при нехватке буфера." },
        SettingText { title: "Фикс экстраполяции и скачка 360° турелей и станков", desc: "Убирает залипания башен и станкового оружия при джиттере и переходе через 360°." },
        SettingText { title: "Сглаживание экстраполяции и рывков техники", desc: "Исправляет рывки вперёд, скачки скорости и перелёты удалённой техники." },
        SettingText { title: "Фикс рывков и сброса кадров удалённых снарядов", desc: "Ограничивает андерфлоу буфера снарядов и устраняет откаты при лаг-спайках." },
    ],

    qol_sec_bugs: "Проверенные фиксы багов PR и окна",
    qol_sec_bugs_sub: "Точечные исправления подтверждённых дефектов движка PR:BF2",
    qol_bugs: [
        SettingText { title: "Фикс дрожания геометрии на краях карт 8 км", desc: "Использует матрицы WVP двойной точности относительно камеры против дрожания вершин." },
        SettingText { title: "Фикс иконок миникарты при LAA (>2 ГБ)", desc: "Исправляет знаковое сравнение указателей, ломавшее иконки выше 2 ГБ памяти." },
        SettingText { title: "Фикс скачка анимации 3D-воды каждые 25-30 с", desc: "Устраняет периодический сброс фазы волн на сетке 3D-воды." },
        SettingText { title: "GlobalTime шейдеров двойной точности и сброс по карте", desc: "Убирает рывки анимации листвы, облаков и воды в долгих сессиях." },
        SettingText { title: "Защита кольцевого буфера воды (256 ячеек)", desc: "Предотвращает вылеты на крупных морских картах с >256 активных ячеек воды." },
        SettingText { title: "Фикс определения материала поверхности GroundEffectBundle", desc: "Восстанавливает корректный материал земли для пыли из-под колёс и винтов." },
        SettingText { title: "Фильтр path-traversal в URL ServerLogoManager", desc: "Блокирует небезопасные относительные пути в URL логотипов серверов." },
        SettingText { title: "Фикс рассинхрона выбора кита на первом спавне", desc: "Исправляет баг интерфейса, когда при первом спавне выделялся неверный кит." },
        SettingText { title: "Защита отката видеорежима при старте", desc: "Предотвращает ошибки инициализации экрана на современных герцовках." },
        SettingText { title: "Мигать иконкой на панели задач по завершении загрузки карты", desc: "Уведомляет об окончании загрузки карты, если игра свёрнута." },
    ],

    sec_support: "Сообщение об ошибке и пакет поддержки",
    btn_export_bundle: "Экспорт пакета (.zip)",
    support_desc: "Собирает все логи runtime (текущей и предыдущей сессии), лог загрузчика, краш-репорты/минидампы, .ini-файлы и проверку SHA-256 в один ZIP-архив.",
    crash_detected_banner: "Обнаружен краш-репорт (pr_opti_crash.log). Экспортируйте пакет поддержки выше и приложите его к сообщению об ошибке.",
    crash_rotate_note: "Краш-репорты автоматически очищаются после одного чистого запуска.",
    btn_clear_crash: "Скрыть / удалить краш-репорт",
    logs_rotate_note: "Логи ротируются при каждом запуске (текущий + .prev.log) и пишутся в %LOCALAPPDATA%\\PROpti\\logs, если PR:BF2 в Program Files.",

    sec_wine: "Помощник переопределения DLL для Linux / Wine / Proton",
    sec_wine_sub: "Параметр запуска Steam/Proton или патч user.reg",
    btn_copy: "Копировать",
    wine_hint: "Папка с файлом user.reg",
    wine_ok_tag: "user.reg: d3d9=native,builtin OK",
    wine_missing_tag: "user.reg: override d3d9 отсутствует",
    btn_add_wine_override: "Добавить d3d9=native,builtin в user.reg",
    btn_set_native_builtin: "Задать native,builtin",
    wine_not_found_tag: "user.reg не найден в выбранном префиксе",

    sec_verify: "Проверка файлов (SHA-256)",
    sec_verify_sub: "Наведите на хэш для просмотра полного SHA-256",
    btn_open_game_folder: "Открыть папку игры",
    col_file: "ФАЙЛ",
    col_sha: "SHA-256 (КРАТКО)",
    col_identity: "СТАТУС",
    tag_pr_verified: "PR ПРОВЕРЕН",
    tag_stock_retail: "ОРИГИНАЛ RETAIL",
    tag_stock_creative: "ОРИГИНАЛ CREATIVE 2005",
    tag_openal_soft: "OPENAL SOFT",
    tag_propti_loader: "ЗАГРУЗЧИК PR OPTI",
    tag_chained: "ЦЕПОЧКА",
    hash_present: "присутствует",
    hash_not_present: "(отсутствует)",
    no_game_folder: "Папка игры не выбрана.",
    chk_allow_unverified: "Разрешить установку на непроверенные сборки PRBF2.exe / RendDX9.dll (для опытных)",

    sec_log: "Просмотр логов Runtime",
    btn_copy_full_log: "Копировать весь лог",
    btn_refresh: "Обновить",
};

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn all_languages_have_non_empty_core_strings() {
        for lang in Language::ALL {
            let s = strings(lang);
            assert!(!s.brand_sub.is_empty());
            assert!(!s.tab_install.is_empty());
            assert!(!s.sec_components.is_empty());
            assert!(!s.btn_install_update_all.is_empty());
            assert!(!s.sec_support.is_empty());
            for item in s.opti_general.iter()
                .chain(s.opti_tier1.iter())
                .chain(s.opti_tier2_bools.iter())
                .chain(s.opti_load.iter())
                .chain(s.qol_general.iter())
                .chain(s.qol_graphics.iter())
                .chain(s.qol_pacing.iter())
                .chain(s.qol_audio.iter())
                .chain(s.qol_volume.iter())
                .chain(s.qol_input_bools.iter())
                .chain(s.qol_aim.iter())
                .chain(s.qol_net.iter())
                .chain(s.qol_bugs.iter())
            {
                assert!(!item.title.is_empty(), "empty title in {:?}", lang);
                assert!(!item.desc.is_empty(), "empty desc in {:?}", lang);
            }
        }
    }
}
