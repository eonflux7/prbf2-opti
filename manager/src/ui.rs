use eframe::egui::{self, Color32, CornerRadius, RichText, Stroke, StrokeKind, Vec2};
use std::path::{Path, PathBuf};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::Arc;

use crate::config_ini::{ConfigPreset, PrOptiConfig};
use crate::constants::{
    github_releases_page_url, APP_NAME, APP_VERSION, CRASH_LOG_FILE_NAME,
    CRASH_PREV_LOG_FILE_NAME, DLL_BF2_OPENAL, DLL_D3D9, DLL_D3D9_CHAIN, DLL_D3D9_DXVK, DLL_MEMORY,
    DLL_PR_OPTI, DLL_PR_QOL, DXVK_DOWNLOAD_URL, DXVK_TARBALL_SHA256, DXVK_VERSION, INI_FILE_NAME,
    LOADER_LOG_FILE_NAME, LOG_FILE_NAME, QOL_INI_FILE_NAME, QOL_LOG_FILE_NAME,
};
use crate::detect::discover_pr_installs;
use crate::dxvk::{
    download_dxvk_d3d9, install_dxvk_bytes, probe_vulkan_support, uninstall_dxvk, VulkanPreflight,
    VulkanSupportStatus,
};
use crate::hash::short_hash;
use crate::i18n::{strings, Language, SettingText, Strings, EN};
use crate::installer::{
    inspect_install, install_components, resolve_target_path, uninstall_components,
    ComponentHealth, InstallComponents, InstallReport,
};
use crate::manifest::{
    compare_versions, is_prerelease_version, ManagerBinaryInfo, ReleaseChannel, ReleaseManifest,
    UpdateSource,
};
use crate::platform::{
    catch_worker_panic, is_elevated, probe_dir_writable, relaunch_as_admin, DirWriteAccess,
};
use crate::qol_ini::{PrQolConfig, QolPreset};
use crate::settings::{AppPreferences, SourceKind};
use crate::support::{
    clear_crash_reports, export_support_bundle, read_runtime_log, resolve_runtime_log,
};
use crate::updater::{
    can_self_update_in_place, fetch_manifest, relaunch_manager, self_update_manager,
    source_allows_file_urls, stage_payload, write_update_cache,
};
use crate::wine::{
    apply_d3d9_override, check_d3d9_override, discover_wine_prefixes, WineOverrideStatus,
};

// Site-Native Tactical 2005 Palette Tokens (matching site/index.html & option1_tactical_2005.html)
const BG_OUTER: Color32 = Color32::from_rgb(16, 19, 17); // #101311
const BG_CANVAS: Color32 = Color32::from_rgb(18, 21, 19); // #121513
const BG_CHROME: Color32 = Color32::from_rgb(21, 25, 22); // #151916
const BG_BANNER_TOP: Color32 = Color32::from_rgb(43, 50, 43); // #2b322b
const BG_BANNER_BOT: Color32 = Color32::from_rgb(22, 26, 23); // #161a17
const BG_CARD: Color32 = Color32::from_rgb(23, 27, 24); // #171b18 (.box)
const BG_BOX_HEAD_TOP: Color32 = Color32::from_rgb(43, 50, 44); // #2b322c
const BG_BOX_HEAD_BOT: Color32 = Color32::from_rgb(31, 36, 32); // #1f2420
const BG_BULK_BAR: Color32 = Color32::from_rgb(29, 34, 30); // #1d221e (.bulk-bar)
const BG_SUBCARD: Color32 = Color32::from_rgb(27, 31, 28); // #1b1f1c (.toolbar)
const BG_ROW_ALT: Color32 = Color32::from_rgb(26, 31, 27); // #1a1f1b
const BG_INSET: Color32 = Color32::from_rgb(18, 22, 19); // #121613 (status well)
const BG_CODE: Color32 = Color32::from_rgb(16, 20, 17); // #101411 (log well)

const BORDER_SUBTLE: Color32 = Color32::from_rgb(53, 61, 54); // #353d36 (.box border)
const BORDER_DIM: Color32 = Color32::from_rgb(41, 48, 42); // #29302a
const BORDER_STRONG: Color32 = Color32::from_rgb(76, 86, 77); // #4c564d (bevel hi)
const BEVEL_LO: Color32 = Color32::from_rgb(30, 35, 31); // #1e231f (bevel lo)

const TEXT_PRIMARY: Color32 = Color32::from_rgb(239, 244, 238); // #eff4ee
const TEXT_SECONDARY: Color32 = Color32::from_rgb(207, 214, 206); // #cfd6ce
const TEXT_MUTED: Color32 = Color32::from_rgb(147, 158, 148); // #939e94
const TEXT_DIM: Color32 = Color32::from_rgb(111, 122, 112); // #6f7a70

const ACCENT_GOLD: Color32 = Color32::from_rgb(226, 177, 74); // #e2b14a
const ACCENT_GOLD_BAR: Color32 = Color32::from_rgb(212, 161, 60); // #d4a13c
const ACCENT_GOLD_TOP: Color32 = Color32::from_rgb(236, 192, 94); // #ecc05e
const ACCENT_GOLD_BOT: Color32 = Color32::from_rgb(184, 135, 41); // #b88729
const ACCENT_GOLD_HI: Color32 = Color32::from_rgb(250, 224, 158); // #fae09e
const ACCENT_GOLD_LO: Color32 = Color32::from_rgb(110, 79, 18); // #6e4f12
const GOLD_BTN_TEXT: Color32 = Color32::from_rgb(17, 20, 17); // #111411

const ACCENT_GREEN: Color32 = Color32::from_rgb(114, 212, 126); // #72d47e
const GREEN_BG: Color32 = Color32::from_rgb(23, 43, 27); // #172b1b
const GREEN_BD: Color32 = Color32::from_rgb(46, 93, 54); // #2e5d36
const FILE_SAGE: Color32 = Color32::from_rgb(141, 184, 143); // #8db88f

const ACCENT_BLUE: Color32 = Color32::from_rgb(126, 196, 245); // #7ec4f5
const BLUE_BG: Color32 = Color32::from_rgb(22, 37, 51); // #162533
const BLUE_BD: Color32 = Color32::from_rgb(49, 86, 120); // #315678

const AMBER_BG: Color32 = Color32::from_rgb(44, 36, 20); // #2c2414
const AMBER_BD: Color32 = Color32::from_rgb(105, 80, 34); // #695022

const ACCENT_RED: Color32 = Color32::from_rgb(229, 122, 116); // #e57a74
const RED_BG: Color32 = Color32::from_rgb(46, 24, 24); // #2e1818
const RED_BD: Color32 = Color32::from_rgb(109, 49, 49); // #6d3131

const RIGHT_CONTROL_W: f32 = 196.0;
const SCROLL_BAR_W: f32 = 9.0;
const SCROLL_INNER_MARGIN: f32 = 4.0;
const SCROLL_CONTENT_RIGHT_PAD: i8 = 4;
// Sticky toolbars align pixel-for-pixel with scrolled section_box cards:
// ScrollArea reserves SCROLL_BAR_W + SCROLL_INNER_MARGIN (13) + content right pad (4) = 17px.
const STICKY_BAR_RIGHT_PAD: i8 = 17;

const ICON_W: u32 = 32;
const ICON_H: u32 = 32;
const ICON_RGBA: &[u8] = include_bytes!("../assets/icon/dogtags_32.rgba");

pub fn app_icon_data() -> egui::IconData {
    egui::IconData {
        rgba: ICON_RGBA.to_vec(),
        width: ICON_W,
        height: ICON_H,
    }
}

fn load_logo_texture(ctx: &egui::Context) -> egui::TextureHandle {
    let image =
        egui::ColorImage::from_rgba_unmultiplied([ICON_W as usize, ICON_H as usize], ICON_RGBA);
    ctx.load_texture("pr-opti-dogtags-logo", image, egui::TextureOptions::NEAREST)
}

const FONT_INTER_REGULAR: &str = "inter-regular";
const FONT_INTER_SEMIBOLD: &str = "inter-semibold";
const FONT_PLEX_MONO_REGULAR: &str = "plex-mono-regular";
const FONT_PLEX_MONO_SEMIBOLD: &str = "plex-mono-semibold";
const FONT_FAMILY_SEMIBOLD: &str = "semibold";
const FONT_FAMILY_MONO_SEMIBOLD: &str = "mono-semibold";

fn semibold_family() -> egui::FontFamily {
    egui::FontFamily::Name(FONT_FAMILY_SEMIBOLD.into())
}

fn mono_semibold_family() -> egui::FontFamily {
    egui::FontFamily::Name(FONT_FAMILY_MONO_SEMIBOLD.into())
}

fn configure_fonts(ctx: &egui::Context) {
    let mut fonts = egui::FontDefinitions::default();

    // Match FreeType crispness: full vertical+horizontal grid-fitting (normal hinting) with
    // integer-fitted advance metrics + whole-pixel placement (no subpixel blur).
    let crisp_hint = egui::epaint::text::FontTweak {
        hinting: Some(true),
        hinting_target: egui::epaint::text::HintingTarget::Smooth(
            egui::epaint::text::SmoothHinting {
                light: false,
                symmetric_rendering: false,
                preserve_linear_metrics: false,
            },
        ),
        subpixel_binning: Some(false),
        ..Default::default()
    };

    fonts.font_data.insert(
        FONT_INTER_REGULAR.to_owned(),
        Arc::new(
            egui::FontData::from_static(include_bytes!("../assets/fonts/Inter-Regular.ttf"))
                .tweak(crisp_hint.clone()),
        ),
    );
    fonts.font_data.insert(
        FONT_INTER_SEMIBOLD.to_owned(),
        Arc::new(
            egui::FontData::from_static(include_bytes!("../assets/fonts/Inter-SemiBold.ttf"))
                .tweak(crisp_hint.clone()),
        ),
    );
    fonts.font_data.insert(
        FONT_PLEX_MONO_REGULAR.to_owned(),
        Arc::new(
            egui::FontData::from_static(include_bytes!("../assets/fonts/IBMPlexMono-Regular.ttf"))
                .tweak(crisp_hint.clone()),
        ),
    );
    fonts.font_data.insert(
        FONT_PLEX_MONO_SEMIBOLD.to_owned(),
        Arc::new(
            egui::FontData::from_static(include_bytes!("../assets/fonts/IBMPlexMono-SemiBold.ttf"))
                .tweak(crisp_hint),
        ),
    );

    let fallback_proportional = fonts
        .families
        .get(&egui::FontFamily::Proportional)
        .cloned()
        .unwrap_or_default();

    let mut proportional = Vec::with_capacity(1 + fallback_proportional.len());
    proportional.push(FONT_INTER_REGULAR.to_owned());
    proportional.extend(fallback_proportional.iter().cloned());
    fonts
        .families
        .insert(egui::FontFamily::Proportional, proportional);

    let mut semibold = Vec::with_capacity(2 + fallback_proportional.len());
    semibold.push(FONT_INTER_SEMIBOLD.to_owned());
    semibold.push(FONT_INTER_REGULAR.to_owned());
    semibold.extend(fallback_proportional);
    fonts.families.insert(semibold_family(), semibold);

    let fallback_monospace = fonts
        .families
        .get(&egui::FontFamily::Monospace)
        .cloned()
        .unwrap_or_default();

    let mut monospace = Vec::with_capacity(1 + fallback_monospace.len());
    monospace.push(FONT_PLEX_MONO_REGULAR.to_owned());
    monospace.extend(fallback_monospace.iter().cloned());
    fonts
        .families
        .insert(egui::FontFamily::Monospace, monospace);

    let mut mono_semibold = Vec::with_capacity(2 + fallback_monospace.len());
    mono_semibold.push(FONT_PLEX_MONO_SEMIBOLD.to_owned());
    mono_semibold.push(FONT_PLEX_MONO_REGULAR.to_owned());
    mono_semibold.extend(fallback_monospace);
    fonts
        .families
        .insert(mono_semibold_family(), mono_semibold);

    ctx.set_fonts(fonts);
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
enum Tab {
    Install,
    Settings,
    Qol,
    Diagnostics,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
enum QolCategory {
    All,
    Graphics,
    Audio,
    Input,
    Network,
    Bugfixes,
}

impl QolCategory {
    const ALL: [Self; 6] = [
        Self::All,
        Self::Graphics,
        Self::Audio,
        Self::Input,
        Self::Network,
        Self::Bugfixes,
    ];

    fn label(self, s: &Strings) -> &'static str {
        match self {
            Self::All => s.cat_all,
            Self::Graphics => s.cat_graphics,
            Self::Audio => s.cat_audio,
            Self::Input => s.cat_input,
            Self::Network => s.cat_network,
            Self::Bugfixes => s.cat_bugfixes,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum LogView {
    Opti,
    Qol,
    Loader,
    Crash,
}

enum WorkerMsg {
    ManifestFetched(Result<ReleaseManifest, String>),
    InstallFinished(Result<Vec<String>, String>),
    UninstallFinished(Result<Vec<String>, String>),
    DxvkInstallFinished(Result<Vec<String>, String>),
    DxvkUninstallFinished(Result<Vec<String>, String>),
    SelfUpdateFinished(Result<(PathBuf, String), String>),
}

pub struct ManagerApp {
    prefs: AppPreferences,
    tab: Tab,
    qol_cat: QolCategory,
    discovered_dirs: Vec<PathBuf>,
    discovered_prefixes: Vec<PathBuf>,

    report: Option<InstallReport>,
    manifest: Option<ReleaseManifest>,
    manifest_error: Option<String>,

    ini_cfg: PrOptiConfig,
    ini_dirty: bool,
    ini_loaded_from: Option<PathBuf>,
    ini_load_error: Option<String>,
    opti_filter: String,

    qol_cfg: PrQolConfig,
    qol_dirty: bool,
    qol_loaded_from: Option<PathBuf>,
    qol_load_error: Option<String>,
    qol_filter: String,

    log_view: LogView,
    log_preview: String,
    log_full: String,
    log_source_note: String,
    crash_log_present: bool,
    activity_log: Vec<String>,
    status_banner: Option<(Color32, String)>,
    active_error_banner: Option<String>,

    is_elevated: bool,
    dir_write_access: DirWriteAccess,
    exe_write_access: DirWriteAccess,
    vulkan_preflight: VulkanPreflight,
    game_dir_edit_pending: bool,

    purge_config_on_uninstall: bool,
    last_check_was_startup: bool,
    auto_self_update_attempted: bool,
    update_source_expanded: bool,
    busy: Option<String>,
    logo_tex: egui::TextureHandle,

    tx: Sender<WorkerMsg>,
    rx: Receiver<WorkerMsg>,
}

impl ManagerApp {
    pub fn new(cc: &eframe::CreationContext<'_>, initial_game_dir: Option<PathBuf>) -> Self {
        configure_visuals(&cc.egui_ctx);
        let logo_tex = load_logo_texture(&cc.egui_ctx);

        let (mut prefs, prefs_warning) = AppPreferences::load_with_warning();
        let discovered_dirs = discover_pr_installs();
        if let Some(cli_dir) = initial_game_dir {
            prefs.game_dir = cli_dir.to_string_lossy().into_owned();
            prefs.save();
        } else if prefs.game_dir.trim().is_empty() {
            if let Some(first) = discovered_dirs.first() {
                prefs.game_dir = first.to_string_lossy().into_owned();
            }
        }

        let discovered_prefixes = discover_wine_prefixes();
        if prefs.wine_prefix.trim().is_empty() {
            if let Some(first) = discovered_prefixes.first() {
                prefs.wine_prefix = first.to_string_lossy().into_owned();
            }
        }

        let update_source_expanded = prefs.source_kind != SourceKind::GitHub;
        let elevated = is_elevated();
        let exe_write_access = can_self_update_in_place();
        let vulkan_preflight = probe_vulkan_support();
        let (tx, rx) = mpsc::channel();
        let mut app = Self {
            prefs,
            tab: Tab::Install,
            qol_cat: QolCategory::All,
            discovered_dirs,
            discovered_prefixes,
            report: None,
            manifest: None,
            manifest_error: None,
            ini_cfg: PrOptiConfig::recommended(),
            ini_dirty: false,
            ini_loaded_from: None,
            ini_load_error: None,
            opti_filter: String::new(),
            qol_cfg: PrQolConfig::recommended(),
            qol_dirty: false,
            qol_loaded_from: None,
            qol_load_error: None,
            qol_filter: String::new(),
            log_view: LogView::Opti,
            log_preview: String::new(),
            log_full: String::new(),
            log_source_note: String::new(),
            crash_log_present: false,
            activity_log: Vec::new(),
            status_banner: None,
            active_error_banner: None,
            is_elevated: elevated,
            dir_write_access: DirWriteAccess::Writable,
            exe_write_access,
            vulkan_preflight,
            game_dir_edit_pending: false,
            purge_config_on_uninstall: false,
            last_check_was_startup: false,
            auto_self_update_attempted: false,
            update_source_expanded,
            busy: None,
            logo_tex,
            tx,
            rx,
        };

        if let Some(w) = prefs_warning {
            app.push_log(format!("Warning: {}", w));
        }

        app.refresh_local_state();
        if app.prefs.source_kind == SourceKind::LocalDir
            && !app.prefs.local_dir.trim().is_empty()
        {
            app.trigger_check_updates(true);
        } else if app.prefs.auto_check_on_startup {
            app.trigger_check_updates(true);
        }

        app
    }

    fn lang(&self) -> Language {
        self.prefs.language
    }

    fn tr(&self) -> &'static Strings {
        strings(self.prefs.language)
    }

    fn current_source(&self) -> Result<UpdateSource, String> {
        match self.prefs.source_kind {
            SourceKind::GitHub => {
                let r = self.prefs.github_repo.trim();
                if r.is_empty() {
                    return Err("GitHub repository is empty (expected owner/repo).".to_string());
                }
                Ok(UpdateSource::GitHubRepo {
                    repo: r.to_string(),
                    channel: self.prefs.release_channel,
                })
            }
            SourceKind::CustomManifestUrl => {
                let u = self.prefs.custom_manifest_url.trim();
                if u.is_empty() {
                    return Err("Manifest URL is empty.".to_string());
                }
                Ok(UpdateSource::ManifestUrl(u.to_string()))
            }
            SourceKind::LocalDir => {
                let p = self.prefs.local_dir.trim();
                if p.is_empty() {
                    return Err("Local DLL folder is empty.".to_string());
                }
                Ok(UpdateSource::LocalDir(PathBuf::from(p)))
            }
            SourceKind::LocalZip => {
                let p = self.prefs.local_zip.trim();
                if p.is_empty() {
                    return Err("Local ZIP bundle path is empty.".to_string());
                }
                Ok(UpdateSource::LocalZip(PathBuf::from(p)))
            }
        }
    }

    fn game_dir_path(&self) -> PathBuf {
        PathBuf::from(self.prefs.game_dir.trim())
    }

    fn valid_game_dir(&self) -> bool {
        self.report.as_ref().is_some_and(|r| r.check.valid_dir)
    }

    fn set_error(&mut self, msg: impl Into<String>) {
        let msg = msg.into();
        self.push_log(format!("Error: {}", msg));
        self.status_banner = Some((ACCENT_RED, msg.clone()));
        self.active_error_banner = Some(msg);
    }

    fn restart_elevated(&mut self, ctx: &egui::Context) {
        let mut args = vec!["gui".to_string()];
        let dir = self.prefs.game_dir.trim();
        if !dir.is_empty() {
            args.push("--path".to_string());
            args.push(dir.to_string());
        }
        match relaunch_as_admin(&args) {
            Ok(()) => {
                ctx.send_viewport_cmd(egui::ViewportCommand::Close);
            }
            Err(e) => {
                self.set_error(e);
            }
        }
    }

    fn refresh_local_state(&mut self) {
        let dir = self.game_dir_path();
        if !self.prefs.game_dir.trim().is_empty() {
            let report = inspect_install(&dir, self.manifest.as_ref());
            if let Some(w) = &report.state_warning {
                if !self.activity_log.iter().any(|l| l.contains(w.as_str())) {
                    self.push_log(format!("Warning: {}", w));
                }
            }
            self.dir_write_access = if report.check.valid_dir {
                probe_dir_writable(&dir)
            } else {
                DirWriteAccess::Writable
            };
            self.report = Some(report);
            self.reload_ini_if_needed(&dir);
            self.reload_qol_if_needed(&dir);
            self.refresh_log_preview(&dir);
        } else {
            self.report = None;
            self.dir_write_access = DirWriteAccess::Writable;
            self.ini_load_error = None;
            self.qol_load_error = None;
            self.log_preview.clear();
            self.log_full.clear();
            self.log_source_note.clear();
            self.crash_log_present = false;
        }
    }

    fn reload_qol_if_needed(&mut self, dir: &Path) {
        let qol_path = resolve_target_path(dir, QOL_INI_FILE_NAME);
        if self.qol_dirty && self.qol_loaded_from.as_deref() == Some(qol_path.as_path()) {
            return;
        }
        if qol_path.is_file() {
            match PrQolConfig::load_from_file(&qol_path) {
                Ok(cfg) => {
                    self.qol_cfg = cfg;
                    self.qol_dirty = false;
                    self.qol_loaded_from = Some(qol_path);
                    self.qol_load_error = None;
                    return;
                }
                Err(e) => {
                    self.qol_load_error = Some(e.clone());
                    self.push_log(format!("Warning: {}", e));
                }
            }
        } else {
            self.qol_load_error = None;
        }
        self.qol_cfg = PrQolConfig::recommended();
        self.qol_dirty = false;
        self.qol_loaded_from = Some(qol_path);
    }

    fn reload_ini_if_needed(&mut self, dir: &Path) {
        let ini_path = resolve_target_path(dir, INI_FILE_NAME);
        if self.ini_dirty && self.ini_loaded_from.as_deref() == Some(ini_path.as_path()) {
            return;
        }
        if ini_path.is_file() {
            match PrOptiConfig::load_from_file(&ini_path) {
                Ok(cfg) => {
                    self.ini_cfg = cfg;
                    self.ini_dirty = false;
                    self.ini_loaded_from = Some(ini_path);
                    self.ini_load_error = None;
                    return;
                }
                Err(e) => {
                    self.ini_load_error = Some(e.clone());
                    self.push_log(format!("Warning: {}", e));
                }
            }
        } else {
            self.ini_load_error = None;
        }
        self.ini_cfg = PrOptiConfig::recommended();
        self.ini_dirty = false;
        self.ini_loaded_from = Some(ini_path);
    }

    fn flush_pending_game_dir_edit(&mut self) -> bool {
        if self.game_dir_edit_pending {
            self.game_dir_edit_pending = false;
            self.prefs.save();
            self.refresh_local_state();
            return true;
        }
        false
    }

    fn save_opti_ini(&mut self) {
        if self.flush_pending_game_dir_edit() {
            return;
        }
        if !self.valid_game_dir() {
            return;
        }
        if let Some(err) = self.ini_load_error.clone() {
            self.set_error(format!(
                "Refusing to overwrite {} while existing file could not be read ({}). Resolve the issue and click Reload first.",
                INI_FILE_NAME, err
            ));
            return;
        }
        let ini_path = resolve_target_path(&self.game_dir_path(), INI_FILE_NAME);
        match self.ini_cfg.save_to_file(&ini_path) {
            Ok(()) => {
                self.ini_dirty = false;
                self.ini_load_error = None;
                self.active_error_banner = None;
                let msg = Strings::saved_file(self.lang(), &ini_path.display().to_string());
                self.push_log(msg.clone());
                self.status_banner = Some((ACCENT_GREEN, msg));
            }
            Err(e) => {
                self.dir_write_access = probe_dir_writable(&self.game_dir_path());
                self.set_error(e);
            }
        }
    }

    fn save_qol_ini(&mut self) -> bool {
        if self.flush_pending_game_dir_edit() {
            return false;
        }
        if !self.valid_game_dir() {
            return false;
        }
        if let Some(err) = self.qol_load_error.clone() {
            self.set_error(format!(
                "Refusing to overwrite {} while existing file could not be read ({}). Resolve the issue and click Reload first.",
                QOL_INI_FILE_NAME, err
            ));
            return false;
        }
        let dir = self.game_dir_path();
        let qol_path = resolve_target_path(&dir, QOL_INI_FILE_NAME);
        match self.qol_cfg.save_to_file(&qol_path) {
            Ok(()) => {
                self.qol_dirty = false;
                self.qol_load_error = None;
                self.active_error_banner = None;
                let msg = Strings::saved_file(self.lang(), &qol_path.display().to_string());
                self.push_log(msg.clone());
                self.status_banner = Some((ACCENT_GREEN, msg));
                true
            }
            Err(e) => {
                self.dir_write_access = probe_dir_writable(&self.game_dir_path());
                self.set_error(e);
                false
            }
        }
    }

    fn refresh_log_preview(&mut self, dir: &Path) {
        let lang = self.lang();
        self.crash_log_present = resolve_runtime_log(dir, CRASH_LOG_FILE_NAME).is_some()
            || resolve_runtime_log(dir, CRASH_PREV_LOG_FILE_NAME).is_some();
        let (fname, resolved_opt) = match self.log_view {
            LogView::Opti => (LOG_FILE_NAME, read_runtime_log(dir, LOG_FILE_NAME)),
            LogView::Qol => (QOL_LOG_FILE_NAME, read_runtime_log(dir, QOL_LOG_FILE_NAME)),
            LogView::Loader => (
                LOADER_LOG_FILE_NAME,
                read_runtime_log(dir, LOADER_LOG_FILE_NAME),
            ),
            LogView::Crash => {
                if let Some(cur) = read_runtime_log(dir, CRASH_LOG_FILE_NAME) {
                    (CRASH_LOG_FILE_NAME, Some(cur))
                } else {
                    (
                        CRASH_PREV_LOG_FILE_NAME,
                        read_runtime_log(dir, CRASH_PREV_LOG_FILE_NAME),
                    )
                }
            }
        };
        if let Some((resolved, text)) = resolved_opt {
            let lines: Vec<&str> = text.lines().collect();
            let total = lines.len();
            let start = total.saturating_sub(200);
            self.log_preview = lines[start..].join("\n");
            self.log_full = text;
            let where_str = if resolved.from_fallback {
                format!("fallback: {}", resolved.path.display())
            } else {
                resolved.path.display().to_string()
            };
            if start > 0 {
                self.log_source_note =
                    Strings::log_lines_partial(lang, total - start, total, &where_str);
            } else {
                self.log_source_note = Strings::log_lines_all(lang, total, &where_str);
            }
        } else {
            self.log_preview = Strings::no_log_found(lang, fname);
            self.log_full.clear();
            self.log_source_note.clear();
        }
    }

    fn export_support_bundle_dialog(&mut self) {
        if !self.valid_game_dir() {
            return;
        }
        let Some(dest) = rfd::FileDialog::new()
            .set_title(self.tr().btn_export_bundle)
            .set_file_name("pr-opti-support-bundle.zip")
            .add_filter("ZIP archive", &["zip"])
            .save_file()
        else {
            return;
        };
        let game_dir = self.game_dir_path();
        let wine_pfx = if cfg!(target_os = "linux") && !self.prefs.wine_prefix.trim().is_empty() {
            Some(PathBuf::from(self.prefs.wine_prefix.trim()))
        } else {
            None
        };
        match export_support_bundle(
            &game_dir,
            wine_pfx.as_deref(),
            self.report.as_ref(),
            &self.activity_log,
            &dest,
        ) {
            Ok(summary) => {
                let msg = format!(
                    "Saved support bundle ({} files{}) to {}",
                    summary.included_files.len(),
                    if summary.has_crash_report {
                        ", includes crash report"
                    } else {
                        ""
                    },
                    summary.dest.display()
                );
                self.push_log(msg.clone());
                self.status_banner = Some((ACCENT_GREEN, msg));
            }
            Err(e) => {
                self.set_error(format!("Support bundle error: {}", e));
            }
        }
    }

    fn push_log(&mut self, msg: impl Into<String>) {
        self.activity_log.push(msg.into());
        if self.activity_log.len() > 80 {
            let drain = self.activity_log.len() - 80;
            self.activity_log.drain(0..drain);
        }
    }

    fn trigger_check_updates(&mut self, is_startup: bool) {
        if self.busy.is_some() {
            return;
        }
        let source = match self.current_source() {
            Ok(s) => s,
            Err(e) => {
                self.manifest_error = Some(e.clone());
                self.status_banner = Some((ACCENT_RED, e));
                return;
            }
        };

        self.last_check_was_startup = is_startup;
        let s = self.tr();
        self.busy = Some(if is_startup {
            s.checking_updates.to_string()
        } else {
            s.checking_manifest.to_string()
        });
        self.manifest_error = None;
        let tx = self.tx.clone();
        std::thread::spawn(move || {
            let res = catch_worker_panic(|| fetch_manifest(&source));
            let _ = tx.send(WorkerMsg::ManifestFetched(res));
        });
    }

    fn trigger_install(&mut self, components: InstallComponents) {
        if self.busy.is_some() {
            return;
        }
        self.flush_pending_game_dir_edit();
        let game_dir = self.game_dir_path();
        let access = probe_dir_writable(&game_dir);
        self.dir_write_access = access.clone();
        if let Some(msg) = access.message() {
            self.set_error(msg);
            return;
        }

        let source = match self.current_source() {
            Ok(s) => s,
            Err(e) => {
                self.set_error(e);
                return;
            }
        };
        let allow_unverified = self.prefs.allow_unverified_game;
        // Always refresh manifest from local dirs so freshly rebuilt DLLs aren't stale.
        let cached_manifest = match &source {
            UpdateSource::LocalDir(_) => None,
            _ => self.manifest.clone(),
        };

        let label = match (components.opti, components.qol, components.openal) {
            (true, true, true) => "Installing PR Opti + PR QoL + OpenAL Soft...",
            (true, true, false) => "Installing PR Opti + PR QoL...",
            (true, false, true) => "Installing PR Opti + OpenAL Soft...",
            (true, false, false) => "Installing PR Opti...",
            (false, true, true) => "Installing PR QoL + OpenAL Soft...",
            (false, true, false) => "Installing PR QoL...",
            (false, false, true) => "Installing OpenAL Soft (BF2OpenAL.dll)...",
            (false, false, false) => return,
        };
        self.active_error_banner = None;
        self.busy = Some(label.to_string());
        let tx = self.tx.clone();
        std::thread::spawn(move || {
            let res = catch_worker_panic(|| {
                let manifest = match cached_manifest {
                    Some(m) => m,
                    None => fetch_manifest(&source)?,
                };
                let payload = stage_payload(&source, &manifest)?;
                let mut effective = components;
                if components.opti && components.qol && !payload.dll_bytes.contains_key(DLL_PR_QOL)
                {
                    effective.qol = false;
                }
                if components.opti
                    && components.openal
                    && !payload.dll_bytes.contains_key(DLL_BF2_OPENAL)
                {
                    effective.openal = false;
                }
                install_components(
                    &game_dir,
                    &payload,
                    effective,
                    &manifest.compatible_targets,
                    allow_unverified,
                )
            });
            let _ = tx.send(WorkerMsg::InstallFinished(res));
        });
    }

    fn trigger_uninstall(&mut self, components: InstallComponents) {
        if self.busy.is_some() {
            return;
        }
        self.flush_pending_game_dir_edit();
        let game_dir = self.game_dir_path();
        let access = probe_dir_writable(&game_dir);
        self.dir_write_access = access.clone();
        if let Some(msg) = access.message() {
            self.set_error(msg);
            return;
        }

        let purge = self.purge_config_on_uninstall;
        let label = match (components.opti, components.qol, components.openal) {
            (true, true, true) => "Uninstalling all components & restoring stock files...",
            (true, true, false) => "Uninstalling PR Opti + PR QoL & restoring stock files...",
            (true, false, true) => "Uninstalling PR Opti + OpenAL Soft & restoring stock DLLs...",
            (true, false, false) => "Uninstalling PR Opti...",
            (false, true, true) => "Uninstalling PR QoL + OpenAL Soft...",
            (false, true, false) => "Uninstalling PR QoL...",
            (false, false, true) => "Restoring stock Creative BF2OpenAL.dll...",
            (false, false, false) => return,
        };
        self.active_error_banner = None;
        self.busy = Some(label.to_string());
        let tx = self.tx.clone();
        std::thread::spawn(move || {
            let res = catch_worker_panic(|| uninstall_components(&game_dir, components, purge));
            let _ = tx.send(WorkerMsg::UninstallFinished(res));
        });
    }

    fn trigger_dxvk_install(&mut self) {
        if self.busy.is_some() {
            return;
        }
        self.flush_pending_game_dir_edit();
        let game_dir = self.game_dir_path();
        let access = probe_dir_writable(&game_dir);
        self.dir_write_access = access.clone();
        if let Some(msg) = access.message() {
            self.set_error(msg);
            return;
        }

        let allow_unverified = self.prefs.allow_unverified_game;
        let targets = self
            .manifest
            .as_ref()
            .map(|m| m.compatible_targets.clone())
            .unwrap_or_default();

        self.active_error_banner = None;
        self.busy = Some(format!("Downloading & installing DXVK v{}...", DXVK_VERSION));
        let tx = self.tx.clone();
        std::thread::spawn(move || {
            let res = catch_worker_panic(|| {
                let check = crate::detect::inspect_game_dir(&game_dir, &targets);
                if !check.valid_dir {
                    return Err(format!(
                        "{} does not contain PRBF2.exe and RendDX9.dll",
                        game_dir.display()
                    ));
                }
                if !check.is_compatible() && !allow_unverified {
                    return Err(
                        "Unverified PRBF2.exe / RendDX9.dll binary version. Enable 'Allow unverified PR binary' in Diagnostics if you know this build is compatible."
                            .to_string(),
                    );
                }
                if crate::detect::is_prbf2_running(&game_dir) {
                    return Err(
                        "PRBF2.exe appears to be running. Close the game before installing DXVK."
                            .to_string(),
                    );
                }
                let (bytes, sha) =
                    download_dxvk_d3d9(DXVK_DOWNLOAD_URL, Some(DXVK_TARBALL_SHA256))?;
                install_dxvk_bytes(
                    &game_dir,
                    &bytes,
                    &sha,
                    DXVK_VERSION,
                    &targets,
                    allow_unverified,
                )
            });
            let _ = tx.send(WorkerMsg::DxvkInstallFinished(res));
        });
    }

    fn trigger_dxvk_uninstall(&mut self) {
        if self.busy.is_some() {
            return;
        }
        self.flush_pending_game_dir_edit();
        let game_dir = self.game_dir_path();
        let access = probe_dir_writable(&game_dir);
        self.dir_write_access = access.clone();
        if let Some(msg) = access.message() {
            self.set_error(msg);
            return;
        }

        self.active_error_banner = None;
        self.busy = Some(format!("Removing DXVK ({})...", DLL_D3D9_DXVK));
        let tx = self.tx.clone();
        std::thread::spawn(move || {
            let res = catch_worker_panic(|| uninstall_dxvk(&game_dir));
            let _ = tx.send(WorkerMsg::DxvkUninstallFinished(res));
        });
    }

    fn trigger_self_update(&mut self, info: ManagerBinaryInfo) {
        if self.busy.is_some() {
            return;
        }
        self.exe_write_access = can_self_update_in_place();
        if let Some(msg) = self.exe_write_access.message().map(str::to_string) {
            self.set_error(msg);
            return;
        }
        let allow_file_url = self
            .current_source()
            .map(|src| source_allows_file_urls(&src))
            .unwrap_or(false);
        self.active_error_banner = None;
        self.busy = Some(format!("Updating {} to v{}...", APP_NAME, info.version));
        let tx = self.tx.clone();
        std::thread::spawn(move || {
            let res = catch_worker_panic(|| self_update_manager(&info, allow_file_url));
            let _ = tx.send(WorkerMsg::SelfUpdateFinished(res));
        });
    }

    fn poll_worker(&mut self, ctx: &egui::Context) {
        let lang = self.lang();
        let s = strings(lang);
        while let Ok(msg) = self.rx.try_recv() {
            self.busy = None;
            match msg {
                WorkerMsg::ManifestFetched(Ok(m)) => {
                    let version_label = m.version.clone();
                    self.push_log(format!(
                        "Loaded release manifest v{} [{}] ({})",
                        m.version,
                        m.effective_channel().as_str(),
                        m.released_at
                    ));
                    if matches!(
                        self.prefs.source_kind,
                        SourceKind::GitHub | SourceKind::CustomManifestUrl
                    ) {
                        let game_dir = self.game_dir_path();
                        let cache_channel = match self.prefs.source_kind {
                            SourceKind::GitHub => self.prefs.release_channel,
                            _ => m.effective_channel(),
                        };
                        write_update_cache(&game_dir, &m, cache_channel);
                    }
                    self.manifest = Some(m);
                    self.manifest_error = None;
                    self.refresh_local_state();

                    let allow_auto_self_update = self.last_check_was_startup
                        && self.prefs.auto_update_manager_on_startup
                        && !self.auto_self_update_attempted
                        && !cfg!(debug_assertions)
                        && !self.ini_dirty
                        && !self.qol_dirty
                        && self.exe_write_access.is_writable()
                        && matches!(
                            self.prefs.source_kind,
                            SourceKind::GitHub | SourceKind::CustomManifestUrl
                        );
                    if allow_auto_self_update {
                        if let Some((mgr_update, is_channel_switch)) = self.available_manager_update() {
                            if !is_channel_switch {
                                self.auto_self_update_attempted = true;
                                self.push_log(format!(
                                    "Auto-updating {} to v{}...",
                                    APP_NAME, mgr_update.version
                                ));
                                self.trigger_self_update(mgr_update);
                                continue;
                            }
                        }
                    }

                    if let Some((mgr_update, _)) = self.available_manager_update() {
                        self.status_banner = Some((
                            ACCENT_BLUE,
                            Strings::status_mgr_avail(lang, APP_NAME, &mgr_update.version),
                        ));
                    } else if self.has_runtime_update_available() {
                        self.status_banner = Some((
                            ACCENT_BLUE,
                            Strings::status_updates_avail(lang, &version_label),
                        ));
                    } else if self.all_available_components_up_to_date() {
                        self.status_banner = Some((
                            ACCENT_GREEN,
                            Strings::status_up_to_date(lang, &version_label),
                        ));
                    } else {
                        self.status_banner = Some((
                            TEXT_SECONDARY,
                            Strings::status_latest_release(lang, &version_label),
                        ));
                    }
                }
                WorkerMsg::ManifestFetched(Err(e)) => {
                    self.push_log(format!("Check failed: {}", e));
                    self.manifest_error = Some(e.clone());
                    if self.last_check_was_startup && self.prefs.source_kind == SourceKind::GitHub {
                        self.status_banner = Some((TEXT_MUTED, s.offline_github_msg.to_string()));
                    } else {
                        self.update_source_expanded = true;
                        self.status_banner = Some((ACCENT_RED, e));
                    }
                }
                WorkerMsg::InstallFinished(Ok(lines)) => {
                    let migrated_opti = lines.iter().any(|l| l.starts_with("Migrated pr_opti.ini"));
                    let migrated_qol = lines.iter().any(|l| l.starts_with("Migrated pr_qol.ini"));
                    let has_warnings = lines.iter().any(|l| l.starts_with("Warning:"));
                    for l in lines {
                        self.push_log(l);
                    }
                    if migrated_opti {
                        self.ini_dirty = false;
                    }
                    if migrated_qol {
                        self.qol_dirty = false;
                    }
                    self.active_error_banner = None;
                    if has_warnings {
                        self.status_banner =
                            Some((ACCENT_GOLD, s.warning_completed_with_notes.to_string()));
                    } else {
                        self.status_banner =
                            Some((ACCENT_GREEN, s.runtime_installed_ok.to_string()));
                    }
                    self.refresh_local_state();
                }
                WorkerMsg::InstallFinished(Err(e)) => {
                    self.set_error(e);
                    self.refresh_local_state();
                }
                WorkerMsg::UninstallFinished(Ok(lines)) => {
                    let has_warnings = lines.iter().any(|l| l.starts_with("Warning:"));
                    for l in lines {
                        self.push_log(l);
                    }
                    self.active_error_banner = None;
                    if has_warnings {
                        self.status_banner =
                            Some((ACCENT_GOLD, s.warning_completed_with_notes.to_string()));
                    } else {
                        self.status_banner = Some((ACCENT_GREEN, s.uninstalled_ok.to_string()));
                    }
                    self.refresh_local_state();
                }
                WorkerMsg::UninstallFinished(Err(e)) => {
                    self.set_error(e);
                    self.refresh_local_state();
                }
                WorkerMsg::DxvkInstallFinished(Ok(lines)) => {
                    let has_warnings = lines.iter().any(|l| l.starts_with("Warning:"));
                    for l in lines {
                        self.push_log(l);
                    }
                    self.active_error_banner = None;
                    if has_warnings {
                        self.status_banner =
                            Some((ACCENT_GOLD, s.warning_completed_with_notes.to_string()));
                    } else {
                        self.status_banner = Some((ACCENT_GREEN, s.dxvk_installed_ok.to_string()));
                    }
                    self.refresh_local_state();
                }
                WorkerMsg::DxvkInstallFinished(Err(e)) => {
                    self.set_error(e);
                    self.refresh_local_state();
                }
                WorkerMsg::DxvkUninstallFinished(Ok(lines)) => {
                    let has_warnings = lines.iter().any(|l| l.starts_with("Warning:"));
                    for l in lines {
                        self.push_log(l);
                    }
                    self.active_error_banner = None;
                    if has_warnings {
                        self.status_banner =
                            Some((ACCENT_GOLD, s.warning_completed_with_notes.to_string()));
                    } else {
                        self.status_banner =
                            Some((ACCENT_GREEN, s.dxvk_uninstalled_ok.to_string()));
                    }
                    self.refresh_local_state();
                }
                WorkerMsg::DxvkUninstallFinished(Err(e)) => {
                    self.set_error(e);
                    self.refresh_local_state();
                }
                WorkerMsg::SelfUpdateFinished(Ok((exe_path, ver))) => {
                    let dir = self.game_dir_path();
                    let dir_opt = if self.prefs.game_dir.trim().is_empty() {
                        None
                    } else {
                        Some(dir.as_path())
                    };
                    match relaunch_manager(&exe_path, dir_opt) {
                        Ok(()) => {
                            ctx.send_viewport_cmd(egui::ViewportCommand::Close);
                        }
                        Err(e) => {
                            let msg = format!(
                                "Updated {} to v{}. Please restart manually ({})",
                                APP_NAME, ver, e
                            );
                            self.push_log(msg.clone());
                            self.status_banner = Some((ACCENT_GREEN, msg));
                        }
                    }
                }
                WorkerMsg::SelfUpdateFinished(Err(e)) => {
                    self.set_error(e);
                }
            }
        }
    }

    /// Returns `(binary_info, is_channel_switch_downgrade)` when a newer Manager release is
    /// available, or when running a pre-release Manager build and switching back to Stable.
    fn available_manager_update(&self) -> Option<(ManagerBinaryInfo, bool)> {
        let m = self.manifest.as_ref()?;
        let bin = m.current_platform_manager_binary()?;
        match compare_versions(&bin.version, APP_VERSION) {
            std::cmp::Ordering::Greater => Some((bin.clone(), false)),
            std::cmp::Ordering::Less
                if self.prefs.source_kind == SourceKind::GitHub
                    && self.prefs.release_channel == ReleaseChannel::Stable
                    && is_prerelease_version(APP_VERSION)
                    && !is_prerelease_version(&bin.version) =>
            {
                Some((bin.clone(), true))
            }
            _ => None,
        }
    }

    fn has_runtime_update_available(&self) -> bool {
        let Some(rep) = &self.report else {
            return false;
        };
        matches!(rep.opti_health, ComponentHealth::UpdateAvailable { .. })
            || matches!(rep.qol_health, ComponentHealth::UpdateAvailable { .. })
            || matches!(rep.openal_health, ComponentHealth::UpdateAvailable { .. })
    }

    fn all_available_components_up_to_date(&self) -> bool {
        let Some(rep) = &self.report else {
            return false;
        };
        if !rep.check.valid_dir {
            return false;
        }
        let qol_available = self
            .manifest
            .as_ref()
            .map(|m| m.effective_qol_version().is_some())
            .unwrap_or(true);
        let openal_available = self
            .manifest
            .as_ref()
            .map(|m| m.runtime.files.contains_key(DLL_BF2_OPENAL))
            .unwrap_or(true);

        matches!(rep.opti_health, ComponentHealth::UpToDate { .. })
            && (!qol_available || matches!(rep.qol_health, ComponentHealth::UpToDate { .. }))
            && (!openal_available || matches!(rep.openal_health, ComponentHealth::UpToDate { .. }))
    }
}

impl eframe::App for ManagerApp {
    fn ui(&mut self, ui: &mut egui::Ui, _frame: &mut eframe::Frame) {
        let ctx = ui.ctx().clone();
        self.poll_worker(&ctx);
        if self.busy.is_some() {
            ctx.request_repaint();
        }

        if ctx.input(|i| i.modifiers.command && i.key_pressed(egui::Key::S)) {
            match self.tab {
                Tab::Settings => self.save_opti_ini(),
                Tab::Qol => {
                    self.save_qol_ini();
                }
                _ => {}
            }
        }
        if ctx.input(|i| i.key_pressed(egui::Key::Escape)) {
            match self.tab {
                Tab::Settings if !self.opti_filter.is_empty() => self.opti_filter.clear(),
                Tab::Qol if !self.qol_filter.is_empty() => self.qol_filter.clear(),
                _ => {}
            }
        }

        let s = self.tr();

        // Classic 2005 top banner (mirrors site/index.html .banner with 2px gold bottom rule)
        let mut lang_changed = false;
        egui::Panel::top("banner_panel")
            .frame(
                egui::Frame::NONE
                    .fill(BG_BANNER_BOT)
                    .inner_margin(egui::Margin::ZERO),
            )
            .show(ui, |ui| {
                let bg_slot = ui.painter().add(egui::Shape::Noop);
                let inner = egui::Frame::NONE
                    .inner_margin(egui::Margin {
                        left: 14,
                        right: 14,
                        top: 9,
                        bottom: 11, // 9px visual padding + 2px gold rule
                    })
                    .show(ui, |ui| {
                        ui.set_width(ui.available_width());
                        ui.horizontal(|ui| {
                            // Beveled logo box (crisp nearest-neighbor pixel art dog tags)
                            let (logo_rect, _) =
                                ui.allocate_exact_size(Vec2::splat(34.0), egui::Sense::hover());
                            ui.painter()
                                .rect_filled(logo_rect, CornerRadius::ZERO, BG_INSET);
                            paint_bevel(ui.painter(), logo_rect, BORDER_STRONG, BEVEL_LO);
                            let img_rect = logo_rect.shrink(2.0);
                            egui::Image::new(&self.logo_tex).paint_at(ui, img_rect);

                            ui.add_space(4.0);
                            ui.vertical(|ui| {
                                ui.spacing_mut().item_spacing.y = 2.0;
                                ui.horizontal(|ui| {
                                    ui.spacing_mut().item_spacing.x = 7.0;
                                    ui.label(
                                        RichText::new("PR OPTI MANAGER")
                                            .size(16.0)
                                            .family(semibold_family())
                                            .color(TEXT_PRIMARY),
                                    );
                                    rect_tag(
                                        ui,
                                        &format!("v{}", APP_VERSION),
                                        BG_INSET,
                                        Color32::from_rgb(60, 69, 61),
                                        ACCENT_GOLD,
                                    );
                                    if (self.prefs.source_kind == SourceKind::GitHub
                                        && self.prefs.release_channel == ReleaseChannel::Beta)
                                        || is_prerelease_version(APP_VERSION)
                                    {
                                        rect_tag(
                                            ui,
                                            s.tag_beta,
                                            AMBER_BG,
                                            AMBER_BD,
                                            ACCENT_GOLD,
                                        );
                                    }
                                    if self.is_elevated {
                                        rect_tag(
                                            ui,
                                            s.tag_admin,
                                            GREEN_BG,
                                            GREEN_BD,
                                            ACCENT_GREEN,
                                        );
                                    }
                                });
                                ui.label(RichText::new(s.brand_sub).size(11.0).color(TEXT_MUTED));
                            });

                            let (t_lbl, t_col) = match &self.report {
                                Some(rep) => {
                                    if let Some(lbl) = &rep.check.matched_version_label {
                                        (lbl.to_uppercase(), ACCENT_GREEN)
                                    } else if rep.check.valid_dir {
                                        (s.target_unverified.to_string(), ACCENT_GOLD)
                                    } else {
                                        (s.target_invalid.to_string(), ACCENT_RED)
                                    }
                                }
                                None => (s.target_none.to_string(), TEXT_DIM),
                            };
                            let (r_lbl, r_col) = if let Some(m) = &self.manifest {
                                (format!("v{}", m.version), ACCENT_GOLD)
                            } else if self.busy.is_some() {
                                (s.release_checking.to_string(), ACCENT_BLUE)
                            } else {
                                (s.release_offline.to_string(), TEXT_DIM)
                            };

                            ui.with_layout(
                                egui::Layout::right_to_left(egui::Align::Center),
                                |ui| {
                                    ui.spacing_mut().item_spacing.x = 8.0;
                                    paint_banner_status_box(ui, s, &t_lbl, t_col, &r_lbl, r_col);
                                    if lang_switch(ui, &mut self.prefs.language) {
                                        lang_changed = true;
                                    }
                                },
                            );
                        });
                    });

                let br = inner.response.rect;
                let mut mesh = egui::epaint::Mesh::default();
                let uv = egui::epaint::WHITE_UV;
                mesh.vertices.push(egui::epaint::Vertex {
                    pos: br.left_top(),
                    uv,
                    color: BG_BANNER_TOP,
                });
                mesh.vertices.push(egui::epaint::Vertex {
                    pos: br.right_top(),
                    uv,
                    color: BG_BANNER_TOP,
                });
                mesh.vertices.push(egui::epaint::Vertex {
                    pos: br.right_bottom(),
                    uv,
                    color: BG_BANNER_BOT,
                });
                mesh.vertices.push(egui::epaint::Vertex {
                    pos: br.left_bottom(),
                    uv,
                    color: BG_BANNER_BOT,
                });
                mesh.indices.extend_from_slice(&[0, 1, 2, 0, 2, 3]);
                ui.painter().set(bg_slot, egui::Shape::mesh(mesh));
                ui.painter().rect_filled(
                    egui::Rect::from_min_max(
                        egui::pos2(br.left(), br.bottom() - 2.0),
                        br.right_bottom(),
                    ),
                    CornerRadius::ZERO,
                    ACCENT_GOLD_BAR,
                );
            });

        if lang_changed {
            self.prefs.save();
            let dir = self.game_dir_path();
            if !self.prefs.game_dir.trim().is_empty() {
                self.refresh_log_preview(&dir);
            }
            if let Some(m) = &self.manifest {
                let ver = m.version.clone();
                if let Some((mgr_upd, _)) = self.available_manager_update() {
                    self.status_banner = Some((
                        ACCENT_BLUE,
                        Strings::status_mgr_avail(self.lang(), APP_NAME, &mgr_upd.version),
                    ));
                } else if self.has_runtime_update_available() {
                    self.status_banner = Some((
                        ACCENT_BLUE,
                        Strings::status_updates_avail(self.lang(), &ver),
                    ));
                } else if self.all_available_components_up_to_date() {
                    self.status_banner = Some((
                        ACCENT_GREEN,
                        Strings::status_up_to_date(self.lang(), &ver),
                    ));
                } else {
                    self.status_banner = Some((
                        TEXT_SECONDARY,
                        Strings::status_latest_release(self.lang(), &ver),
                    ));
                }
            }
        }
        let s = self.tr();

        // Subchrome: compact PR:BF2 path bar + attached 2005 folder tabs
        egui::Panel::top("subchrome_panel")
            .frame(
                egui::Frame::NONE
                    .fill(BG_CHROME)
                    .inner_margin(egui::Margin {
                        left: 14,
                        right: 14,
                        top: 7,
                        bottom: 0,
                    }),
            )
            .show(ui, |ui| {
                let checking = self.busy.is_some();

                // Row 1: PR:BF2 directory picker (uniform 23px control heights, dynamic widths for PT/RU)
                ui.horizontal(|ui| {
                    ui.spacing_mut().interact_size.y = 23.0;
                    ui.label(
                        RichText::new(s.dir_label)
                            .size(11.0)
                            .family(mono_semibold_family())
                            .color(ACCENT_GOLD),
                    );
                    let browse_w = measure_btn_w(ui, s.browse, 72.0);
                    let rescan_w = measure_btn_w(ui, s.rescan, 62.0);
                    let det_w = if self.discovered_dirs.is_empty() {
                        0.0
                    } else {
                        92.0
                    };
                    let right_reserve = browse_w
                        + rescan_w
                        + det_w
                        + if self.discovered_dirs.is_empty() {
                            16.0
                        } else {
                            24.0
                        };
                    let edit_w = (ui.available_width() - right_reserve).max(140.0);
                    let resp = ui.add_sized(
                        [edit_w, 23.0],
                        egui::TextEdit::singleline(&mut self.prefs.game_dir)
                            .font(egui::TextStyle::Monospace)
                            .margin(egui::Margin::symmetric(7, 4))
                            .hint_text(s.dir_hint),
                    );
                    if resp.changed() {
                        self.game_dir_edit_pending = true;
                    }
                    if self.game_dir_edit_pending && resp.lost_focus() {
                        self.game_dir_edit_pending = false;
                        self.prefs.save();
                        self.refresh_local_state();
                    }
                    if retro_button(ui, s.browse, Vec2::new(browse_w, 23.0), true, false).clicked()
                    {
                        if let Some(dir) = rfd::FileDialog::new()
                            .set_title(s.dir_dialog_title)
                            .pick_folder()
                        {
                            self.prefs.game_dir = dir.to_string_lossy().into_owned();
                            self.game_dir_edit_pending = false;
                            self.prefs.save();
                            self.refresh_local_state();
                        }
                    }
                    if !self.discovered_dirs.is_empty() {
                        egui::ComboBox::from_id_salt("detected_dirs_combo")
                            .selected_text(s.detected)
                            .height(23.0)
                            .width(86.0)
                            .show_ui(ui, |ui| {
                                for p in self.discovered_dirs.clone() {
                                    let label = p.to_string_lossy().into_owned();
                                    if ui
                                        .selectable_label(self.prefs.game_dir == label, &label)
                                        .clicked()
                                    {
                                        self.prefs.game_dir = label;
                                        self.game_dir_edit_pending = false;
                                        self.prefs.save();
                                        self.refresh_local_state();
                                    }
                                }
                            });
                    }
                    if retro_button(ui, s.rescan, Vec2::new(rescan_w, 23.0), !checking, false)
                        .clicked()
                    {
                        self.game_dir_edit_pending = false;
                        self.prefs.save();
                        self.discovered_dirs = discover_pr_installs();
                        self.discovered_prefixes = discover_wine_prefixes();
                        self.refresh_local_state();
                    }
                });

                ui.add_space(7.0);

                // Row 2: Classic attached 2005 folder tabs + Check Updates (5px bottom cushion above rule!)
                let has_any_update = self.has_runtime_update_available()
                    || self.available_manager_update().is_some();
                let mut active_tab_rect: Option<egui::Rect> = None;
                let row_resp = ui.horizontal(|ui| {
                    ui.spacing_mut().item_spacing.x = 3.0;
                    if let Some(r) = nav_tab_button(
                        ui,
                        &mut self.tab,
                        Tab::Install,
                        s.tab_install,
                        if has_any_update {
                            Some(ACCENT_BLUE)
                        } else {
                            None
                        },
                    ) {
                        active_tab_rect = Some(r);
                    }
                    if let Some(r) = nav_tab_button(
                        ui,
                        &mut self.tab,
                        Tab::Settings,
                        s.tab_opti,
                        if self.ini_dirty {
                            Some(ACCENT_GOLD)
                        } else {
                            None
                        },
                    ) {
                        active_tab_rect = Some(r);
                    }
                    if let Some(r) = nav_tab_button(
                        ui,
                        &mut self.tab,
                        Tab::Qol,
                        s.tab_qol,
                        if self.qol_dirty {
                            Some(ACCENT_GOLD)
                        } else {
                            None
                        },
                    ) {
                        active_tab_rect = Some(r);
                    }
                    let diag_label = if cfg!(target_os = "linux") {
                        s.tab_diag_linux
                    } else {
                        s.tab_diag
                    };
                    if let Some(r) = nav_tab_button(
                        ui,
                        &mut self.tab,
                        Tab::Diagnostics,
                        diag_label,
                        if self.crash_log_present {
                            Some(ACCENT_RED)
                        } else {
                            None
                        },
                    ) {
                        active_tab_rect = Some(r);
                    }

                    // Pin Check Updates to the far right edge with exact 5px bottom cushion above the rule
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::TOP), |ui| {
                        egui::Frame::NONE
                            .inner_margin(egui::Margin {
                                left: 0,
                                right: 0,
                                top: 1,
                                bottom: 5,
                            })
                            .show(ui, |ui| {
                                if retro_button(
                                    ui,
                                    s.check_updates,
                                    Vec2::new(96.0, 21.0),
                                    !checking,
                                    false,
                                )
                                .clicked()
                                {
                                    self.trigger_check_updates(false);
                                }
                            });
                    });
                });

                // Paint crisp 1px bottom border across subchrome EXCEPT under the active tab
                let full_left = ui.max_rect().left() - 14.0;
                let full_right = ui.max_rect().right() + 14.0;
                let y = row_resp.response.rect.bottom() - 0.5;
                let p = ui.painter();
                if let Some(ar) = active_tab_rect {
                    p.line_segment(
                        [egui::pos2(full_left, y), egui::pos2(ar.left() + 0.5, y)],
                        Stroke::new(1.0_f32, BORDER_SUBTLE),
                    );
                    p.line_segment(
                        [egui::pos2(ar.right() - 0.5, y), egui::pos2(full_right, y)],
                        Stroke::new(1.0_f32, BORDER_SUBTLE),
                    );
                } else {
                    p.line_segment(
                        [egui::pos2(full_left, y), egui::pos2(full_right, y)],
                        Stroke::new(1.0_f32, BORDER_SUBTLE),
                    );
                }
            });

        // Bottom monospace status bar
        egui::Panel::bottom("footer_panel")
            .frame(
                egui::Frame::NONE
                    .fill(BG_INSET)
                    .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
                    .inner_margin(egui::Margin::symmetric(14, 5)),
            )
            .show(ui, |ui| {
                ui.horizontal(|ui| {
                    if let Some(busy_msg) = &self.busy {
                        ui.spinner();
                        ui.label(
                            RichText::new(format!("{}{}", s.busy_prefix, busy_msg))
                                .monospace()
                                .size(11.0)
                                .color(ACCENT_BLUE),
                        );
                    } else if let Some((color, msg)) = &self.status_banner {
                        ui.label(
                            RichText::new(format!("{}{}", s.status_prefix, msg))
                                .monospace()
                                .size(11.0)
                                .color(*color),
                        );
                    } else {
                        ui.label(
                            RichText::new(s.ready_default)
                                .monospace()
                                .size(11.0)
                                .color(ACCENT_GREEN),
                        );
                    }
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        let hint = if matches!(self.tab, Tab::Settings | Tab::Qol) {
                            s.footer_hint_ini
                        } else {
                            s.footer_hint_default
                        };
                        ui.label(RichText::new(hint).monospace().size(11.0).color(TEXT_DIM));
                    });
                });
            });

        // Main content area with ultra-subtle retro scanlines strictly on canvas background
        egui::CentralPanel::default()
            .frame(
                egui::Frame::NONE
                    .fill(BG_CANVAS)
                    .inner_margin(egui::Margin {
                        left: 14,
                        right: 10,
                        top: 10,
                        bottom: 10,
                    }),
            )
            .show(ui, |ui| {
                let panel_rect = ui.max_rect().expand2(Vec2::new(14.0, 10.0));
                paint_scanlines(ui.painter(), panel_rect);

                // Optional manager self-update banner
                let mut do_restart_admin = false;
                let mut pending_self_update: Option<ManagerBinaryInfo> = None;
                if let Some((mgr_update, is_channel_switch)) = self.available_manager_update() {
                    let needs_admin_for_self_update =
                        cfg!(windows) && !self.is_elevated && !self.exe_write_access.is_writable();
                    let mgr_banner_title = if is_channel_switch {
                        Strings::mgr_switch_stable_avail(
                            self.lang(),
                            APP_NAME,
                            &mgr_update.version,
                            APP_VERSION,
                        )
                    } else {
                        Strings::mgr_update_avail(
                            self.lang(),
                            APP_NAME,
                            &mgr_update.version,
                            APP_VERSION,
                        )
                    };
                    let busy_none = self.busy.is_none();
                    egui::Frame::NONE
                        .inner_margin(egui::Margin {
                            left: 0,
                            right: STICKY_BAR_RIGHT_PAD,
                            top: 0,
                            bottom: 0,
                        })
                        .show(ui, |ui| {
                            ui.set_width(ui.available_width());
                            let (card_bg, card_bd, title_col) = if is_channel_switch {
                                (AMBER_BG, AMBER_BD, ACCENT_GOLD)
                            } else {
                                (BLUE_BG, BLUE_BD, ACCENT_BLUE)
                            };
                            full_width_card(ui, card_bg, card_bd, |ui| {
                                let btn_lbl = if needs_admin_for_self_update {
                                    s.btn_restart_as_admin
                                } else if is_channel_switch {
                                    s.switch_and_restart
                                } else {
                                    s.update_and_restart
                                };
                                let bw = measure_btn_w(ui, btn_lbl, 124.0);
                                two_column_row(
                                    ui,
                                    bw + 4.0,
                                    12.0,
                                    |ui| {
                                        ui.add(
                                            egui::Label::new(
                                                RichText::new(&mgr_banner_title)
                                                    .family(semibold_family())
                                                    .size(12.0)
                                                    .color(title_col),
                                            )
                                            .wrap(),
                                        );
                                        if needs_admin_for_self_update {
                                            ui.add(
                                                egui::Label::new(
                                                    RichText::new(s.admin_needed_self_update)
                                                        .size(11.0)
                                                        .color(TEXT_MUTED),
                                                )
                                                .wrap(),
                                            );
                                        }
                                    },
                                    |ui| {
                                        if gold_cta_button(
                                            ui,
                                            btn_lbl,
                                            Vec2::new(bw, 23.0),
                                            busy_none,
                                        )
                                        .clicked()
                                        {
                                            if needs_admin_for_self_update {
                                                do_restart_admin = true;
                                            } else {
                                                pending_self_update = Some(mgr_update.clone());
                                            }
                                        }
                                    },
                                );
                            });
                        });
                    ui.add_space(9.0);
                }
                if let Some(info) = pending_self_update {
                    self.trigger_self_update(info);
                }

                // Proactive Admin / Folder Write-Permission Guard Banner
                if self.valid_game_dir() && !self.dir_write_access.is_writable() {
                    let access_clone = self.dir_write_access.clone();
                    egui::Frame::NONE
                        .inner_margin(egui::Margin {
                            left: 0,
                            right: STICKY_BAR_RIGHT_PAD,
                            top: 0,
                            bottom: 0,
                        })
                        .show(ui, |ui| {
                            ui.set_width(ui.available_width());
                            match &access_clone {
                                DirWriteAccess::NeedsElevation(msg)
                                    if cfg!(windows) && !self.is_elevated =>
                                {
                                    full_width_card(ui, AMBER_BG, AMBER_BD, |ui| {
                                        let bw = measure_btn_w(ui, s.btn_restart_as_admin, 150.0);
                                        two_column_row(
                                            ui,
                                            bw + 4.0,
                                            12.0,
                                            |ui| {
                                                ui.add(
                                                    egui::Label::new(
                                                        RichText::new(s.admin_needed_banner)
                                                            .family(semibold_family())
                                                            .size(12.0)
                                                            .color(ACCENT_GOLD),
                                                    )
                                                    .wrap(),
                                                );
                                                ui.add(
                                                    egui::Label::new(
                                                        RichText::new(msg)
                                                            .monospace()
                                                            .size(11.0)
                                                            .color(TEXT_MUTED),
                                                    )
                                                    .wrap(),
                                                );
                                            },
                                            |ui| {
                                                if gold_cta_button(
                                                    ui,
                                                    s.btn_restart_as_admin,
                                                    Vec2::new(bw, 25.0),
                                                    self.busy.is_none(),
                                                )
                                                .clicked()
                                                {
                                                    do_restart_admin = true;
                                                }
                                            },
                                        );
                                    });
                                }
                                other => {
                                    if let Some(msg) = other.message() {
                                        callout_banner(
                                            ui,
                                            RED_BG,
                                            RED_BD,
                                            ACCENT_RED,
                                            &format!("{}{}", s.dir_write_blocked_prefix, msg),
                                        );
                                    }
                                }
                            }
                        });
                    ui.add_space(9.0);
                }

                // Dismissible, wrapping Error Banner (prevents clipping long errors in the 1-line footer)
                let mut dismiss_error = false;
                let mut copy_error_text: Option<String> = None;
                if let Some(err_text) = self.active_error_banner.clone() {
                    let offer_admin = cfg!(windows)
                        && !self.is_elevated
                        && (matches!(self.dir_write_access, DirWriteAccess::NeedsElevation(_))
                            || matches!(self.exe_write_access, DirWriteAccess::NeedsElevation(_))
                            || err_text.to_ascii_lowercase().contains("administrator")
                            || err_text.to_ascii_lowercase().contains("access denied")
                            || err_text.to_ascii_lowercase().contains("permission"));
                    egui::Frame::NONE
                        .inner_margin(egui::Margin {
                            left: 0,
                            right: STICKY_BAR_RIGHT_PAD,
                            top: 0,
                            bottom: 0,
                        })
                        .show(ui, |ui| {
                            ui.set_width(ui.available_width());
                            full_width_card(ui, RED_BG, RED_BD, |ui| {
                                let spacing = ui.spacing().item_spacing.x;
                                let copy_w = measure_btn_w(ui, s.btn_copy_error, 72.0);
                                let dismiss_w = measure_btn_w(ui, s.btn_dismiss, 62.0);
                                let admin_btn_w = if offer_admin {
                                    measure_btn_w(ui, s.btn_restart_as_admin, 150.0)
                                } else {
                                    0.0
                                };
                                let right_w = if offer_admin {
                                    copy_w + dismiss_w + admin_btn_w + spacing * 2.0 + 4.0
                                } else {
                                    copy_w + dismiss_w + spacing + 4.0
                                };
                                two_column_row(
                                    ui,
                                    right_w,
                                    12.0,
                                    |ui| {
                                        ui.add(
                                            egui::Label::new(
                                                RichText::new(&err_text)
                                                    .size(12.0)
                                                    .color(ACCENT_RED),
                                            )
                                            .wrap(),
                                        );
                                    },
                                    |ui| {
                                        if retro_button(
                                            ui,
                                            s.btn_dismiss,
                                            Vec2::new(dismiss_w, 22.0),
                                            true,
                                            false,
                                        )
                                        .clicked()
                                        {
                                            dismiss_error = true;
                                        }
                                        if retro_button(
                                            ui,
                                            s.btn_copy_error,
                                            Vec2::new(copy_w, 22.0),
                                            true,
                                            false,
                                        )
                                        .clicked()
                                        {
                                            copy_error_text = Some(err_text.clone());
                                        }
                                        if offer_admin
                                            && gold_cta_button(
                                                ui,
                                                s.btn_restart_as_admin,
                                                Vec2::new(admin_btn_w, 22.0),
                                                self.busy.is_none(),
                                            )
                                            .clicked()
                                        {
                                            do_restart_admin = true;
                                        }
                                    },
                                );
                            });
                        });
                    ui.add_space(9.0);
                }
                if dismiss_error {
                    self.active_error_banner = None;
                }
                if let Some(txt) = copy_error_text {
                    ctx.copy_text(txt);
                    self.status_banner = Some((ACCENT_GREEN, s.copied_error.to_string()));
                }
                if do_restart_admin {
                    self.restart_elevated(&ctx);
                }

                // Sticky action/filter bar for Opti & QoL tabs (aligned pixel-perfectly with scrolled boxes)
                match self.tab {
                    Tab::Settings => {
                        egui::Frame::NONE
                            .inner_margin(egui::Margin {
                                left: 0,
                                right: STICKY_BAR_RIGHT_PAD,
                                top: 0,
                                bottom: 0,
                            })
                            .show(ui, |ui| {
                                ui.set_width(ui.available_width());
                                self.draw_opti_sticky_bar(ui);
                            });
                        ui.add_space(9.0);
                    }
                    Tab::Qol => {
                        egui::Frame::NONE
                            .inner_margin(egui::Margin {
                                left: 0,
                                right: STICKY_BAR_RIGHT_PAD,
                                top: 0,
                                bottom: 0,
                            })
                            .show(ui, |ui| {
                                ui.set_width(ui.available_width());
                                self.draw_qol_sticky_bar(ui);
                            });
                        ui.add_space(9.0);
                    }
                    _ => {}
                }

                let scroll_salt = match self.tab {
                    Tab::Qol => ("tab_scroll", self.tab, Some(self.qol_cat)),
                    _ => ("tab_scroll", self.tab, None),
                };

                egui::ScrollArea::vertical()
                    .id_salt(scroll_salt)
                    .auto_shrink([false, false])
                    .show(ui, |ui| {
                        egui::Frame::NONE
                            .inner_margin(egui::Margin {
                                left: 0,
                                right: SCROLL_CONTENT_RIGHT_PAD,
                                top: 0,
                                bottom: 4,
                            })
                            .show(ui, |ui| {
                                ui.set_width(ui.available_width());
                                match self.tab {
                                    Tab::Install => self.draw_install_tab(ui),
                                    Tab::Settings => self.draw_settings_tab(ui),
                                    Tab::Qol => self.draw_qol_tab(ui),
                                    Tab::Diagnostics => self.draw_diagnostics_tab(ui),
                                }
                            });
                    });
            });
    }
}

impl ManagerApp {
    // -----------------------------------------------------------------------
    // Install & Update Tab
    // -----------------------------------------------------------------------
    fn draw_install_tab(&mut self, ui: &mut egui::Ui) {
        let s = self.tr();
        let valid_dir = self.valid_game_dir();
        let can_act = self.busy.is_none() && valid_dir;
        let qol_available = self
            .manifest
            .as_ref()
            .map(|m| m.effective_qol_version().is_some())
            .unwrap_or(true);
        let openal_available = self
            .manifest
            .as_ref()
            .map(|m| m.runtime.files.contains_key(DLL_BF2_OPENAL))
            .unwrap_or(true);

        let opti_health = self
            .report
            .as_ref()
            .map(|r| r.opti_health.clone())
            .unwrap_or(ComponentHealth::NotInstalled);
        let qol_health = self
            .report
            .as_ref()
            .map(|r| r.qol_health.clone())
            .unwrap_or(ComponentHealth::NotInstalled);
        let openal_health = self
            .report
            .as_ref()
            .map(|r| r.openal_health.clone())
            .unwrap_or(ComponentHealth::NotInstalled);

        let (opti_txt, opti_bg, opti_bd, opti_fg, opti_btn, opti_installed, opti_pri) =
            format_comp_status(s, &opti_health);
        let (qol_txt, qol_bg, qol_bd, qol_fg, qol_btn, qol_installed, qol_pri) =
            format_comp_status(s, &qol_health);
        let (oal_txt, oal_bg, oal_bd, oal_fg, oal_btn, oal_installed, oal_pri) =
            format_comp_status(s, &openal_health);

        let any_installed = opti_installed || qol_installed || oal_installed;
        let all_up_to_date = matches!(opti_health, ComponentHealth::UpToDate { .. })
            && (!qol_available || matches!(qol_health, ComponentHealth::UpToDate { .. }))
            && (!openal_available || matches!(openal_health, ComponentHealth::UpToDate { .. }));
        let all_enabled = can_act && qol_available && !all_up_to_date;

        let mut install_action: Option<InstallComponents> = None;
        let mut uninstall_action: Option<InstallComponents> = None;
        let mut bulk_install_action: Option<InstallComponents> = None;
        let mut bulk_uninstall_action: Option<InstallComponents> = None;

        let has_runtime_update = self.has_runtime_update_available();
        let whats_new_note = if has_runtime_update {
            self.manifest.as_ref().and_then(|m| {
                let notes = m.notes.trim();
                if notes.is_empty() {
                    None
                } else {
                    Some(format!("{}{}: {}", s.whats_new_prefix, m.version, notes))
                }
            })
        } else {
            None
        };
        let chain_note: Option<&'static str> = self.report.as_ref().and_then(|rep| {
            if rep.check.d3d9_chain_present {
                Some(s.chain_active_msg)
            } else if rep.state.is_none()
                && rep.check.d3d9_dll_sha256.is_some()
                && !rep.check.d3d9_is_propti_loader
            {
                Some(s.chain_detected_msg)
            } else {
                None
            }
        });

        // Compute uniform right-side button column width across all 3 component rows (handles PT/RU labels cleanly!)
        let max_pri_w = [opti_btn, qol_btn, oal_btn]
            .iter()
            .map(|l| measure_btn_w(ui, l, 80.0))
            .fold(80.0_f32, f32::max);
        let max_sec_w = [s.btn_uninstall, s.btn_restore_stock]
            .iter()
            .map(|l| measure_btn_w(ui, l, 90.0))
            .fold(90.0_f32, f32::max);
        let comp_buttons_w = max_pri_w + max_sec_w + 8.0;

        section_box_with_footer(
            ui,
            s.sec_components,
            Some(s.sec_components_sub),
            |_| {},
            |ui| {
                if !valid_dir {
                    callout_banner(ui, RED_BG, RED_BD, ACCENT_RED, s.invalid_dir_callout);
                    return;
                }

                // 1. PR Opti
                let mut p_click = false;
                let mut s_click = false;
                component_row(
                    ui,
                    false,
                    comp_buttons_w,
                    max_pri_w,
                    max_sec_w,
                    s.comp_opti_title,
                    DLL_PR_OPTI,
                    s.comp_opti_desc,
                    &opti_txt,
                    opti_bg,
                    opti_bd,
                    opti_fg,
                    opti_btn,
                    opti_pri,
                    can_act,
                    s.btn_uninstall,
                    can_act && opti_installed,
                    &mut p_click,
                    &mut s_click,
                );
                if p_click {
                    install_action = Some(InstallComponents::OPTI_ONLY);
                }
                if s_click {
                    uninstall_action = Some(InstallComponents::OPTI_ONLY);
                }

                ui.add_space(5.0);

                // 2. PR QoL
                p_click = false;
                s_click = false;
                component_row(
                    ui,
                    true,
                    comp_buttons_w,
                    max_pri_w,
                    max_sec_w,
                    s.comp_qol_title,
                    DLL_PR_QOL,
                    s.comp_qol_desc,
                    &qol_txt,
                    qol_bg,
                    qol_bd,
                    qol_fg,
                    qol_btn,
                    qol_pri,
                    can_act && qol_available,
                    s.btn_uninstall,
                    can_act && qol_installed,
                    &mut p_click,
                    &mut s_click,
                );
                if p_click {
                    install_action = Some(InstallComponents::QOL_ONLY);
                }
                if s_click {
                    uninstall_action = Some(InstallComponents::QOL_ONLY);
                }

                ui.add_space(5.0);

                // 3. OpenAL Soft
                let oal_status_display = if !oal_installed && !openal_available {
                    s.st_not_in_source.to_string()
                } else {
                    oal_txt
                };
                let oal_desc = if !oal_installed && !openal_available {
                    s.comp_oal_missing_desc
                } else {
                    s.comp_oal_desc
                };
                p_click = false;
                s_click = false;
                component_row(
                    ui,
                    false,
                    comp_buttons_w,
                    max_pri_w,
                    max_sec_w,
                    s.comp_oal_title,
                    DLL_BF2_OPENAL,
                    oal_desc,
                    &oal_status_display,
                    oal_bg,
                    oal_bd,
                    oal_fg,
                    oal_btn,
                    oal_pri,
                    can_act && openal_available,
                    s.btn_restore_stock,
                    can_act && oal_installed,
                    &mut p_click,
                    &mut s_click,
                );
                if p_click {
                    install_action = Some(InstallComponents::OPENAL_ONLY);
                }
                if s_click {
                    uninstall_action = Some(InstallComponents::OPENAL_ONLY);
                }

                // Inline release notes callout when an update is available
                if let Some(note_text) = &whats_new_note {
                    ui.add_space(7.0);
                    callout_banner(
                        ui,
                        BLUE_BG,
                        BLUE_BD,
                        Color32::from_rgb(184, 220, 250),
                        note_text,
                    );
                }

                // Third-party d3d9 chaining note
                if let Some(chain_text) = chain_note {
                    ui.add_space(7.0);
                    callout_banner(
                        ui,
                        AMBER_BG,
                        AMBER_BD,
                        Color32::from_rgb(235, 208, 140),
                        chain_text,
                    );
                }
            },
            valid_dir,
            |ui| {
                ui.horizontal(|ui| {
                    let all_label = if openal_available {
                        s.btn_install_update_all
                    } else {
                        s.btn_install_update_both
                    };
                    if gold_cta_button(ui, all_label, Vec2::new(166.0, 27.0), all_enabled).clicked()
                    {
                        bulk_install_action = Some(if openal_available {
                            InstallComponents::ALL
                        } else {
                            InstallComponents::BOTH
                        });
                    }

                    if all_up_to_date {
                        ui.add_space(4.0);
                        rect_tag(ui, s.st_all_up_to_date, GREEN_BG, GREEN_BD, ACCENT_GREEN);
                    }

                    ui.add_space(4.0);
                    if retro_button(
                        ui,
                        s.btn_uninstall_all,
                        Vec2::new(160.0, 27.0),
                        can_act && any_installed,
                        true,
                    )
                    .clicked()
                    {
                        bulk_uninstall_action = Some(InstallComponents::ALL);
                    }

                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        ui.checkbox(&mut self.purge_config_on_uninstall, s.chk_purge_ini)
                            .on_hover_text(s.chk_purge_ini_tip);
                    });
                });
            },
        );

        if let Some(c) = install_action.or(bulk_install_action) {
            self.trigger_install(c);
        }
        if let Some(c) = uninstall_action.or(bulk_uninstall_action) {
            self.trigger_uninstall(c);
        }

        // 1b. Display & Vulkan (DXVK) box on Main Screen
        if valid_dir {
            ui.add_space(10.0);

            let dxvk_health = self
                .report
                .as_ref()
                .map(|r| r.dxvk_health.clone())
                .unwrap_or(ComponentHealth::NotInstalled);
            let (dxvk_txt, dxvk_bg, dxvk_bd, dxvk_fg, _, dxvk_installed, _) =
                format_comp_status(s, &dxvk_health);
            let dxvk_needs_reinstall = matches!(
                dxvk_health,
                ComponentHealth::UpdateAvailable { .. }
                    | ComponentHealth::ModifiedExternally { .. }
                    | ComponentHealth::Unmanaged { .. }
            );
            let is_linux_wine = matches!(
                self.vulkan_preflight.status,
                VulkanSupportStatus::LinuxNativeWine
            );
            let vk_eligible = self.vulkan_preflight.is_eligible();
            let reshade_chained = self
                .report
                .as_ref()
                .is_some_and(|r| r.check.d3d9_chain_is_reshade);
            let dxvk_chained_manual = self
                .report
                .as_ref()
                .is_some_and(|r| r.check.d3d9_chain_is_dxvk);
            let loader_installed = self
                .report
                .as_ref()
                .is_some_and(|r| r.check.d3d9_is_propti_loader);
            let show_missing_loader =
                dxvk_installed && (!loader_installed || (!opti_installed && !qol_installed));
            let show_va_note = cfg!(windows) && (vk_eligible || dxvk_installed) && !opti_installed;

            let mut borderless_val = self.qol_cfg.borderless;
            let mut borderless_toggled = false;
            let mut do_dxvk_install = false;
            let mut do_dxvk_uninstall = false;

            section_box(
                ui,
                s.sec_display_dxvk,
                Some(s.sec_display_dxvk_sub),
                |_| {},
                |ui| {
                    // Row 1: Borderless Windowed (PR QoL)
                    egui::Frame::NONE
                        .fill(BG_CARD)
                        .corner_radius(CornerRadius::ZERO)
                        .stroke(Stroke::new(1.0_f32, BORDER_DIM))
                        .inner_margin(egui::Margin::symmetric(11, 9))
                        .show(ui, |ui| {
                            ui.set_width(ui.available_width());
                            two_column_row(
                                ui,
                                80.0,
                                14.0,
                                |ui| {
                                    ui.scope(|ui| {
                                        ui.spacing_mut().interact_size.y = 0.0;
                                        ui.horizontal_wrapped(|ui| {
                                            ui.label(
                                                RichText::new(s.disp_borderless_title)
                                                    .size(13.0)
                                                    .family(semibold_family())
                                                    .color(TEXT_PRIMARY),
                                            );
                                            ini_key_chip(ui, "borderless");
                                        });
                                    });
                                    ui.add_space(3.0);
                                    ui.add(
                                        egui::Label::new(
                                            RichText::new(s.disp_borderless_desc)
                                                .size(12.0)
                                                .color(TEXT_MUTED),
                                        )
                                        .wrap(),
                                    );
                                    if !qol_installed {
                                        ui.add_space(3.0);
                                        ui.add(
                                            egui::Label::new(
                                                RichText::new(s.disp_borderless_requires_qol)
                                                    .size(11.0)
                                                    .color(ACCENT_BLUE),
                                            )
                                            .wrap(),
                                        );
                                    }
                                },
                                |ui| {
                                    ui.add_enabled_ui(
                                        can_act && self.qol_load_error.is_none(),
                                        |ui| {
                                            if toggle_switch(ui, &mut borderless_val).changed() {
                                                borderless_toggled = true;
                                            }
                                        },
                                    );
                                },
                            );
                        });

                    ui.add_space(5.0);

                    // Row 2: DXVK Vulkan Backend (d3d9_dxvk.dll, Windows)
                    let enable_w = measure_btn_w(ui, s.btn_enable_dxvk, 112.0);
                    let disable_w = measure_btn_w(ui, s.btn_disable_dxvk, 124.0);
                    let reinstall_w = measure_btn_w(ui, s.btn_reinstall, 80.0);
                    let show_reinstall = dxvk_installed && dxvk_needs_reinstall && !is_linux_wine;
                    let dxvk_buttons_w = if dxvk_installed {
                        if show_reinstall {
                            disable_w + reinstall_w + 8.0
                        } else {
                            disable_w
                        }
                    } else if !is_linux_wine && !dxvk_chained_manual {
                        enable_w
                    } else {
                        0.0
                    };

                    egui::Frame::NONE
                        .fill(BG_ROW_ALT)
                        .corner_radius(CornerRadius::ZERO)
                        .stroke(Stroke::new(1.0_f32, BORDER_DIM))
                        .inner_margin(egui::Margin::symmetric(11, 9))
                        .show(ui, |ui| {
                            ui.set_width(ui.available_width());
                            let render_dxvk_left = |ui: &mut egui::Ui| {
                                ui.scope(|ui| {
                                    ui.spacing_mut().interact_size.y = 0.0;
                                    ui.horizontal_wrapped(|ui| {
                                        ui.label(
                                            RichText::new(s.disp_dxvk_title)
                                                .size(13.0)
                                                .family(semibold_family())
                                                .color(TEXT_PRIMARY),
                                        );
                                        ui.label(
                                            RichText::new(format!(
                                                "({} · v{})",
                                                DLL_D3D9_DXVK, DXVK_VERSION
                                            ))
                                            .monospace()
                                            .size(11.0)
                                            .color(FILE_SAGE),
                                        );
                                        if is_linux_wine && !dxvk_installed {
                                            rect_tag(
                                                ui,
                                                s.dxvk_linux_pill,
                                                BLUE_BG,
                                                BLUE_BD,
                                                ACCENT_BLUE,
                                            );
                                        } else {
                                            rect_tag(ui, &dxvk_txt, dxvk_bg, dxvk_bd, dxvk_fg);
                                        }
                                    });
                                });
                                ui.add_space(3.0);
                                let dxvk_desc = if is_linux_wine {
                                    s.dxvk_linux_note
                                } else {
                                    s.disp_dxvk_desc
                                };
                                ui.add(
                                    egui::Label::new(
                                        RichText::new(dxvk_desc).size(12.0).color(TEXT_MUTED),
                                    )
                                    .wrap(),
                                );

                                // Vulkan preflight status line
                                match &self.vulkan_preflight.status {
                                    VulkanSupportStatus::LinuxNativeWine => {}
                                    VulkanSupportStatus::Eligible { adapter } => {
                                        ui.add_space(5.0);
                                        ui.horizontal_wrapped(|ui| {
                                            let lbl = format!(
                                                "VULKAN {}.{} + GPL — {}",
                                                adapter.api_major, adapter.api_minor, adapter.name
                                            );
                                            rect_tag(
                                                ui,
                                                &lbl,
                                                GREEN_BG,
                                                GREEN_BD,
                                                ACCENT_GREEN,
                                            );
                                            if adapter.is_integrated {
                                                rect_tag(
                                                    ui,
                                                    s.dxvk_igpu_badge,
                                                    BLUE_BG,
                                                    BLUE_BD,
                                                    ACCENT_BLUE,
                                                );
                                            }
                                        });
                                    }
                                    VulkanSupportStatus::EligibleNoGpl { adapter } => {
                                        ui.add_space(5.0);
                                        ui.horizontal_wrapped(|ui| {
                                            let lbl = format!(
                                                "VULKAN {}.{} (NO GPL) — {}",
                                                adapter.api_major, adapter.api_minor, adapter.name
                                            );
                                            rect_tag(
                                                ui,
                                                &lbl,
                                                AMBER_BG,
                                                AMBER_BD,
                                                ACCENT_GOLD,
                                            );
                                        });
                                        ui.add_space(2.0);
                                        ui.add(
                                            egui::Label::new(
                                                RichText::new(s.dxvk_no_gpl_note)
                                                    .size(11.0)
                                                    .color(TEXT_MUTED),
                                            )
                                            .wrap(),
                                        );
                                    }
                                    VulkanSupportStatus::MissingMaintenance5 { best } => {
                                        ui.add_space(5.0);
                                        ui.horizontal_wrapped(|ui| {
                                            let lbl = format!(
                                                "{} — {}",
                                                s.dxvk_missing_maint5_tag, best.name
                                            );
                                            rect_tag(ui, &lbl, RED_BG, RED_BD, ACCENT_RED);
                                        });
                                        ui.add_space(2.0);
                                        ui.add(
                                            egui::Label::new(
                                                RichText::new(s.dxvk_missing_maint5_note)
                                                    .size(11.0)
                                                    .color(TEXT_MUTED),
                                            )
                                            .wrap(),
                                        );
                                    }
                                    VulkanSupportStatus::UnsupportedVersion { best } => {
                                        ui.add_space(5.0);
                                        ui.horizontal_wrapped(|ui| {
                                            let lbl = format!(
                                                "VULKAN {}.{} < 1.3 — {}",
                                                best.api_major, best.api_minor, best.name
                                            );
                                            rect_tag(ui, &lbl, RED_BG, RED_BD, ACCENT_RED);
                                        });
                                    }
                                    VulkanSupportStatus::NoVulkanDriver { reason } => {
                                        ui.add_space(5.0);
                                        ui.horizontal_wrapped(|ui| {
                                            rect_tag(
                                                ui,
                                                s.dxvk_no_driver_tag,
                                                RED_BG,
                                                RED_BD,
                                                ACCENT_RED,
                                            )
                                            .on_hover_text(reason);
                                            ui.label(
                                                RichText::new(reason)
                                                    .size(11.0)
                                                    .color(TEXT_DIM),
                                            );
                                        });
                                    }
                                }
                            };

                            if dxvk_buttons_w > 0.0 {
                                two_column_row(
                                    ui,
                                    dxvk_buttons_w,
                                    14.0,
                                    render_dxvk_left,
                                    |ui| {
                                        if dxvk_installed {
                                            if retro_button(
                                                ui,
                                                s.btn_disable_dxvk,
                                                Vec2::new(disable_w, 25.0),
                                                can_act,
                                                true,
                                            )
                                            .clicked()
                                            {
                                                do_dxvk_uninstall = true;
                                            }
                                            if show_reinstall
                                                && retro_button(
                                                    ui,
                                                    s.btn_reinstall,
                                                    Vec2::new(reinstall_w, 25.0),
                                                    can_act && vk_eligible,
                                                    false,
                                                )
                                                .clicked()
                                            {
                                                do_dxvk_install = true;
                                            }
                                        } else if !is_linux_wine {
                                            if can_act && vk_eligible {
                                                if gold_cta_button(
                                                    ui,
                                                    s.btn_enable_dxvk,
                                                    Vec2::new(enable_w, 25.0),
                                                    true,
                                                )
                                                .clicked()
                                                {
                                                    do_dxvk_install = true;
                                                }
                                            } else {
                                                retro_button(
                                                    ui,
                                                    s.btn_enable_dxvk,
                                                    Vec2::new(enable_w, 25.0),
                                                    false,
                                                    false,
                                                );
                                            }
                                        }
                                    },
                                );
                            } else {
                                render_dxvk_left(ui);
                            }
                        });

                    // Coexistence callouts
                    if dxvk_chained_manual && !dxvk_installed {
                        ui.add_space(7.0);
                        callout_banner(
                            ui,
                            BLUE_BG,
                            BLUE_BD,
                            Color32::from_rgb(184, 220, 250),
                            s.dxvk_manual_chain_note,
                        );
                    }
                    if reshade_chained && (!is_linux_wine || dxvk_installed) {
                        ui.add_space(7.0);
                        callout_banner(
                            ui,
                            AMBER_BG,
                            AMBER_BD,
                            Color32::from_rgb(235, 208, 140),
                            s.dxvk_reshade_warning,
                        );
                    }
                    if show_missing_loader {
                        ui.add_space(7.0);
                        callout_banner(
                            ui,
                            AMBER_BG,
                            AMBER_BD,
                            Color32::from_rgb(235, 208, 140),
                            s.dxvk_missing_loader_warning,
                        );
                    }
                    if show_va_note {
                        ui.add_space(7.0);
                        callout_banner(
                            ui,
                            BLUE_BG,
                            BLUE_BD,
                            Color32::from_rgb(184, 220, 250),
                            s.dxvk_va_headroom_note,
                        );
                    }
                },
            );

            if borderless_toggled {
                let prev_borderless = self.qol_cfg.borderless;
                self.qol_cfg.borderless = borderless_val;
                if !self.save_qol_ini() {
                    self.qol_cfg.borderless = prev_borderless;
                }
            }
            if do_dxvk_install {
                self.trigger_dxvk_install();
            }
            if do_dxvk_uninstall {
                self.trigger_dxvk_uninstall();
            }
        }

        ui.add_space(10.0);

        // 2. Release Source box (collapsible by default in GitHub mode)
        let channel_label = match self.prefs.release_channel {
            ReleaseChannel::Stable => s.channel_stable,
            ReleaseChannel::Beta => s.channel_beta,
        };
        let source_summary = match self.prefs.source_kind {
            SourceKind::GitHub => format!(
                "GitHub: {} ({})",
                self.prefs.github_repo.trim(),
                channel_label
            ),
            SourceKind::LocalDir => s.src_local_dir.to_string(),
            SourceKind::LocalZip => s.src_local_zip.to_string(),
            SourceKind::CustomManifestUrl => s.src_custom_url.to_string(),
        };
        let manifest_ver_pill = self
            .manifest
            .as_ref()
            .map(|m| format!("{}{}", s.latest_prefix, m.version));
        let force_show_error = self.manifest_error.is_some();
        let header_sub = if let Some(ver) = &manifest_ver_pill {
            format!("{} · {}", source_summary, ver)
        } else {
            source_summary.clone()
        };

        let mut toggle_source = false;
        let mut channel_changed = false;
        let expanded = self.update_source_expanded;
        section_box(
            ui,
            s.sec_source,
            Some(&header_sub),
            |ui| {
                let toggle_lbl = if expanded { s.btn_hide } else { s.btn_configure };
                if retro_button(ui, toggle_lbl, Vec2::new(66.0, 20.0), true, false).clicked() {
                    toggle_source = true;
                }
            },
            |ui| {
                if !expanded {
                    ui.horizontal_wrapped(|ui| {
                        ui.spacing_mut().item_spacing.x = 12.0;
                        if self.prefs.source_kind == SourceKind::GitHub {
                            ui.label(RichText::new(s.lbl_channel).size(12.0).color(TEXT_SECONDARY));
                            channel_changed |= ui
                                .radio_value(
                                    &mut self.prefs.release_channel,
                                    ReleaseChannel::Stable,
                                    s.channel_stable,
                                )
                                .changed();
                            channel_changed |= ui
                                .radio_value(
                                    &mut self.prefs.release_channel,
                                    ReleaseChannel::Beta,
                                    s.channel_beta,
                                )
                                .on_hover_text(s.channel_beta_tip)
                                .changed();
                        }
                        if matches!(
                            self.prefs.source_kind,
                            SourceKind::GitHub | SourceKind::CustomManifestUrl
                        ) {
                            if ui
                                .checkbox(
                                    &mut self.prefs.auto_check_on_startup,
                                    s.chk_check_on_launch,
                                )
                                .changed()
                            {
                                self.prefs.save();
                            }
                            let auto_mgr_enabled = self.prefs.auto_check_on_startup;
                            if ui
                                .add_enabled(
                                    auto_mgr_enabled,
                                    egui::Checkbox::new(
                                        &mut self.prefs.auto_update_manager_on_startup,
                                        s.chk_auto_update_mgr,
                                    ),
                                )
                                .changed()
                            {
                                self.prefs.save();
                            }
                        } else {
                            ui.label(
                                RichText::new(format!(
                                    "{}{}",
                                    s.active_source_prefix, source_summary
                                ))
                                .size(12.0)
                                .color(TEXT_MUTED),
                            );
                        }
                        if self.prefs.source_kind == SourceKind::GitHub {
                            ui.with_layout(
                                egui::Layout::right_to_left(egui::Align::Center),
                                |ui| {
                                    if retro_button(
                                        ui,
                                        s.btn_open_releases_arrows,
                                        Vec2::new(104.0, 22.0),
                                        true,
                                        false,
                                    )
                                    .clicked()
                                    {
                                        let url =
                                            github_releases_page_url(&self.prefs.github_repo);
                                        if let Err(e) = open::that(&url) {
                                            self.set_error(format!(
                                                "Failed to open {}: {}",
                                                url, e
                                            ));
                                        }
                                    }
                                },
                            );
                        }
                    });
                    if let Some(err) = &self.manifest_error {
                        ui.add_space(6.0);
                        callout_banner(ui, RED_BG, RED_BD, ACCENT_RED, err);
                    }
                    return;
                }

                let mut source_changed = false;
                ui.horizontal_wrapped(|ui| {
                    ui.spacing_mut().item_spacing.x = 12.0;
                    source_changed |= ui
                        .radio_value(&mut self.prefs.source_kind, SourceKind::GitHub, s.src_github)
                        .changed();
                    source_changed |= ui
                        .radio_value(
                            &mut self.prefs.source_kind,
                            SourceKind::LocalDir,
                            s.src_local_dir,
                        )
                        .changed();
                    source_changed |= ui
                        .radio_value(
                            &mut self.prefs.source_kind,
                            SourceKind::LocalZip,
                            s.src_local_zip,
                        )
                        .changed();
                    source_changed |= ui
                        .radio_value(
                            &mut self.prefs.source_kind,
                            SourceKind::CustomManifestUrl,
                            s.src_custom_url,
                        )
                        .changed();
                });
                if source_changed {
                    self.manifest = None;
                    self.manifest_error = None;
                    self.prefs.save();
                }

                ui.add_space(8.0);
                match self.prefs.source_kind {
                    SourceKind::GitHub => {
                        ui.horizontal(|ui| {
                            ui.label(RichText::new(s.lbl_repo).color(TEXT_SECONDARY));
                            let btn_w = measure_btn_w(ui, s.btn_open_releases, 102.0);
                            let w = (ui.available_width() - btn_w - 14.0).max(160.0);
                            if ui
                                .add_sized(
                                    [w, 23.0],
                                    egui::TextEdit::singleline(&mut self.prefs.github_repo)
                                        .font(egui::TextStyle::Monospace)
                                        .margin(egui::Margin::symmetric(7, 4))
                                        .hint_text("owner/prbf2-opti"),
                                )
                                .changed()
                            {
                                self.prefs.save();
                            }
                            if retro_button(
                                ui,
                                s.btn_open_releases,
                                Vec2::new(btn_w, 23.0),
                                true,
                                false,
                            )
                            .clicked()
                            {
                                let url = github_releases_page_url(&self.prefs.github_repo);
                                if let Err(e) = open::that(&url) {
                                    self.set_error(format!("Failed to open {}: {}", url, e));
                                }
                            }
                        });
                        ui.add_space(6.0);
                        ui.horizontal_wrapped(|ui| {
                            ui.spacing_mut().item_spacing.x = 12.0;
                            ui.label(RichText::new(s.lbl_channel).color(TEXT_SECONDARY));
                            channel_changed |= ui
                                .radio_value(
                                    &mut self.prefs.release_channel,
                                    ReleaseChannel::Stable,
                                    s.channel_stable,
                                )
                                .changed();
                            channel_changed |= ui
                                .radio_value(
                                    &mut self.prefs.release_channel,
                                    ReleaseChannel::Beta,
                                    s.channel_beta,
                                )
                                .on_hover_text(s.channel_beta_tip)
                                .changed();
                        });
                    }
                    SourceKind::LocalDir => {
                        ui.horizontal(|ui| {
                            ui.label(RichText::new(s.lbl_dll_folder).color(TEXT_SECONDARY));
                            let btn_w = measure_btn_w(ui, s.browse, 74.0);
                            let w = (ui.available_width() - btn_w - 14.0).max(160.0);
                            if ui
                                .add_sized(
                                    [w, 23.0],
                                    egui::TextEdit::singleline(&mut self.prefs.local_dir)
                                        .font(egui::TextStyle::Monospace)
                                        .margin(egui::Margin::symmetric(7, 4))
                                        .hint_text(s.hint_local_dir),
                                )
                                .changed()
                            {
                                self.prefs.save();
                            }
                            if retro_button(ui, s.browse, Vec2::new(btn_w, 23.0), true, false)
                                .clicked()
                            {
                                if let Some(dir) = rfd::FileDialog::new()
                                    .set_title(s.hint_local_dir)
                                    .pick_folder()
                                {
                                    self.prefs.local_dir = dir.to_string_lossy().into_owned();
                                    self.prefs.save();
                                    self.trigger_check_updates(false);
                                }
                            }
                        });
                    }
                    SourceKind::LocalZip => {
                        ui.horizontal(|ui| {
                            ui.label(RichText::new(s.lbl_zip_bundle).color(TEXT_SECONDARY));
                            let btn_w = measure_btn_w(ui, s.browse, 74.0);
                            let w = (ui.available_width() - btn_w - 14.0).max(160.0);
                            if ui
                                .add_sized(
                                    [w, 23.0],
                                    egui::TextEdit::singleline(&mut self.prefs.local_zip)
                                        .font(egui::TextStyle::Monospace)
                                        .margin(egui::Margin::symmetric(7, 4))
                                        .hint_text(s.hint_local_zip),
                                )
                                .changed()
                            {
                                self.prefs.save();
                            }
                            if retro_button(ui, s.browse, Vec2::new(btn_w, 23.0), true, false)
                                .clicked()
                            {
                                if let Some(file) = rfd::FileDialog::new()
                                    .add_filter("ZIP bundle", &["zip"])
                                    .pick_file()
                                {
                                    self.prefs.local_zip = file.to_string_lossy().into_owned();
                                    self.prefs.save();
                                    self.trigger_check_updates(false);
                                }
                            }
                        });
                    }
                    SourceKind::CustomManifestUrl => {
                        ui.horizontal(|ui| {
                            ui.label(RichText::new(s.lbl_manifest_url).color(TEXT_SECONDARY));
                            let w = (ui.available_width() - 8.0).max(160.0);
                            if ui
                                .add_sized(
                                    [w, 23.0],
                                    egui::TextEdit::singleline(&mut self.prefs.custom_manifest_url)
                                        .font(egui::TextStyle::Monospace)
                                        .margin(egui::Margin::symmetric(7, 4))
                                        .hint_text(
                                            "https://.../manifest.json or file:///.../manifest.json",
                                        ),
                                )
                                .changed()
                            {
                                self.prefs.save();
                            }
                        });
                    }
                }

                if matches!(
                    self.prefs.source_kind,
                    SourceKind::GitHub | SourceKind::CustomManifestUrl
                ) {
                    ui.add_space(6.0);
                    ui.horizontal_wrapped(|ui| {
                        ui.spacing_mut().item_spacing.x = 16.0;
                        if ui
                            .checkbox(
                                &mut self.prefs.auto_check_on_startup,
                                s.chk_check_on_launch,
                            )
                            .changed()
                        {
                            self.prefs.save();
                        }
                        let auto_mgr_enabled = self.prefs.auto_check_on_startup;
                        if ui
                            .add_enabled(
                                auto_mgr_enabled,
                                egui::Checkbox::new(
                                    &mut self.prefs.auto_update_manager_on_startup,
                                    s.chk_auto_update_mgr,
                                ),
                            )
                            .on_hover_text(s.chk_auto_update_mgr_tip)
                            .changed()
                        {
                            self.prefs.save();
                        }
                    });
                }

                if let Some(m) = &self.manifest {
                    ui.add_space(8.0);
                    subtle_divider(ui);
                    ui.add_space(6.0);
                    ui.horizontal_wrapped(|ui| {
                        ui.label(
                            RichText::new(s.available_lbl)
                                .size(11.0)
                                .family(mono_semibold_family())
                                .color(TEXT_MUTED),
                        );
                        rect_tag(
                            ui,
                            &format!("PR Opti v{}", m.version),
                            BLUE_BG,
                            BLUE_BD,
                            ACCENT_BLUE,
                        );
                        if let Some(qv) = m.effective_qol_version() {
                            rect_tag(
                                ui,
                                &format!("PR QoL v{}", qv),
                                GREEN_BG,
                                GREEN_BD,
                                ACCENT_GREEN,
                            );
                        }
                        if let Some(oalv) = m.effective_openal_version() {
                            rect_tag(
                                ui,
                                &format!("OpenAL Soft v{}", oalv),
                                AMBER_BG,
                                AMBER_BD,
                                ACCENT_GOLD,
                            );
                        }
                        if m.effective_channel() == ReleaseChannel::Beta {
                            rect_tag(ui, s.tag_beta, AMBER_BG, AMBER_BD, ACCENT_GOLD);
                        }
                        if !m.released_at.is_empty() {
                            ui.label(
                                RichText::new(&m.released_at)
                                    .monospace()
                                    .size(11.0)
                                    .color(TEXT_DIM),
                            );
                        }
                    });
                    if !m.notes.is_empty() {
                        ui.add_space(4.0);
                        ui.add(
                            egui::Label::new(
                                RichText::new(&m.notes).size(11.5).color(TEXT_MUTED),
                            )
                            .wrap(),
                        );
                    }
                } else if force_show_error {
                    if let Some(err) = &self.manifest_error {
                        ui.add_space(8.0);
                        callout_banner(ui, RED_BG, RED_BD, ACCENT_RED, err);
                    }
                }
            },
        );
        if toggle_source {
            self.update_source_expanded = !self.update_source_expanded;
        }
        if channel_changed {
            self.manifest = None;
            self.manifest_error = None;
            self.prefs.save();
            self.push_log(format!(
                "Switched release channel to {}",
                self.prefs.release_channel.as_str()
            ));
            self.trigger_check_updates(false);
        }

        // 3. Activity log
        if !self.activity_log.is_empty() {
            ui.add_space(10.0);
            let mut clear_log = false;
            section_box(
                ui,
                s.sec_activity,
                None,
                |ui| {
                    if retro_button(ui, s.btn_clear, Vec2::new(50.0, 20.0), true, false).clicked() {
                        clear_log = true;
                    }
                },
                |ui| {
                    egui::Frame::NONE
                        .fill(BG_CODE)
                        .corner_radius(CornerRadius::ZERO)
                        .stroke(Stroke::new(1.0_f32, BORDER_DIM))
                        .inner_margin(egui::Margin::symmetric(9, 7))
                        .show(ui, |ui| {
                            ui.set_width(ui.available_width());
                            for line in self.activity_log.iter().rev().take(8).rev() {
                                ui.add(
                                    egui::Label::new(
                                        RichText::new(line)
                                            .monospace()
                                            .size(11.0)
                                            .color(Color32::from_rgb(183, 198, 184)),
                                    )
                                    .wrap(),
                                );
                            }
                        });
                },
            );
            if clear_log {
                self.activity_log.clear();
            }
        }
    }

    // -----------------------------------------------------------------------
    // Opti (pr_opti.ini) Sticky Bar + Tab
    // -----------------------------------------------------------------------
    fn draw_opti_sticky_bar(&mut self, ui: &mut egui::Ui) {
        let s = self.tr();
        let valid_dir = self.valid_game_dir();
        full_width_card(ui, BG_SUBCARD, BORDER_SUBTLE, |ui| {
            ui.horizontal(|ui| {
                ui.spacing_mut().item_spacing.x = 5.0;
                ui.label(
                    RichText::new(s.presets_lbl)
                        .size(11.0)
                        .family(mono_semibold_family())
                        .color(TEXT_MUTED),
                );
                if retro_button(ui, s.preset_recommended, Vec2::new(0.0, 23.0), true, false)
                    .clicked()
                {
                    self.ini_cfg.apply_preset(ConfigPreset::Recommended);
                    self.ini_dirty = true;
                }
                if retro_button(ui, s.preset_safe_1t, Vec2::new(0.0, 23.0), true, false).clicked() {
                    self.ini_cfg.apply_preset(ConfigPreset::SafeSingleThread);
                    self.ini_dirty = true;
                }
                if retro_button(ui, s.preset_load_time, Vec2::new(0.0, 23.0), true, false).clicked()
                {
                    self.ini_cfg.apply_preset(ConfigPreset::LoadTimeOnly);
                    self.ini_dirty = true;
                }
                if retro_button(ui, s.preset_off, Vec2::new(0.0, 23.0), true, false)
                    .on_hover_text(s.preset_off_tip)
                    .clicked()
                {
                    self.ini_cfg.apply_preset(ConfigPreset::Disabled);
                    self.ini_dirty = true;
                }

                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    ui.spacing_mut().item_spacing.x = 5.0;
                    if gold_cta_button(
                        ui,
                        s.btn_save_opti,
                        Vec2::new(108.0, 23.0),
                        valid_dir && self.ini_load_error.is_none(),
                    )
                    .clicked()
                    {
                        self.save_opti_ini();
                    }
                    if retro_button(ui, s.btn_reload, Vec2::new(54.0, 23.0), valid_dir, false)
                        .clicked()
                    {
                        self.ini_dirty = false;
                        let dir = self.game_dir_path();
                        self.reload_ini_if_needed(&dir);
                    }
                    if self.ini_dirty {
                        rect_tag(ui, s.unsaved_tag, AMBER_BG, AMBER_BD, ACCENT_GOLD);
                    }
                    if !self.opti_filter.is_empty()
                        && retro_button(ui, "×", Vec2::new(23.0, 23.0), true, false).clicked()
                    {
                        self.opti_filter.clear();
                    }
                    let fw = ui.available_width().clamp(88.0, 180.0);
                    ui.add_sized(
                        [fw, 23.0],
                        egui::TextEdit::singleline(&mut self.opti_filter)
                            .font(egui::TextStyle::Monospace)
                            .margin(egui::Margin::symmetric(7, 4))
                            .hint_text(s.opti_filter_hint),
                    );
                });
            });
        });
    }

    fn draw_settings_tab(&mut self, ui: &mut egui::Ui) {
        let s = self.tr();
        let mut changed = false;
        let q = self.opti_filter.clone();
        let mut any_shown = false;

        if let Some(err) = self.ini_load_error.clone() {
            let mut retry_ini = false;
            full_width_card(ui, RED_BG, RED_BD, |ui| {
                let rw = measure_btn_w(ui, s.btn_retry_reload, 88.0);
                two_column_row(
                    ui,
                    rw + 4.0,
                    12.0,
                    |ui| {
                        ui.add(
                            egui::Label::new(
                                RichText::new(format!(
                                    "Could not read existing {} ({}) — showing defaults. Saving is locked until the file can be reloaded cleanly.",
                                    INI_FILE_NAME, err
                                ))
                                .size(11.5)
                                .color(ACCENT_RED),
                            )
                            .wrap(),
                        );
                    },
                    |ui| {
                        if retro_button(ui, s.btn_retry_reload, Vec2::new(rw, 22.0), true, false)
                            .clicked()
                        {
                            retry_ini = true;
                        }
                    },
                );
            });
            if retry_ini {
                self.ini_dirty = false;
                let dir = self.game_dir_path();
                self.reload_ini_if_needed(&dir);
            }
            ui.add_space(10.0);
        }

        // Master switches
        {
            const KEYS: [&str; 4] = ["enabled", "log", "crash_dumps", "check_updates"];
            let vals = [
                self.ini_cfg.enabled,
                self.ini_cfg.log,
                self.ini_cfg.crash_dumps,
                self.ini_cfg.check_updates,
            ];
            let visible: Vec<usize> = (0..4)
                .filter(|&i| matches_setting(&q, s.opti_general[i], EN.opti_general[i], KEYS[i]))
                .collect();
            let show_overlay = matches_setting(
                &q,
                s.opti_status_overlay,
                EN.opti_status_overlay,
                "status_overlay",
            );
            if !visible.is_empty() || show_overlay {
                any_shown = true;
                let on_count = vals.iter().filter(|&&v| v).count();
                let sub = format!(
                    "{}/{} {} · {}",
                    on_count,
                    vals.len(),
                    s.on_word,
                    s.opti_sec_general_sub
                );
                section_box(ui, s.opti_sec_general, Some(&sub), |_| {}, |ui| {
                    let mut n = 0usize;
                    for &idx in &visible {
                        if n > 0 {
                            row_spacer(ui);
                        }
                        let st = s.opti_general[idx];
                        let val = match idx {
                            0 => &mut self.ini_cfg.enabled,
                            1 => &mut self.ini_cfg.log,
                            2 => &mut self.ini_cfg.crash_dumps,
                            _ => &mut self.ini_cfg.check_updates,
                        };
                        changed |= setting_toggle(ui, val, st.title, st.desc, KEYS[idx]);
                        n += 1;
                    }
                    if show_overlay {
                        if n > 0 {
                            row_spacer(ui);
                        }
                        let ov_label = match self.ini_cfg.status_overlay {
                            0 => s.combo_overlay_off,
                            2 => s.combo_overlay_always,
                            _ => s.combo_overlay_menu,
                        };
                        setting_row_with_control(
                            ui,
                            s.opti_status_overlay.title,
                            s.opti_status_overlay.desc,
                            "status_overlay",
                            RIGHT_CONTROL_W,
                            |ui| {
                                egui::ComboBox::from_id_salt("opti_status_overlay_combo")
                                    .width(RIGHT_CONTROL_W)
                                    .selected_text(ov_label)
                                    .show_ui(ui, |ui| {
                                        changed |= ui
                                            .selectable_value(
                                                &mut self.ini_cfg.status_overlay,
                                                1,
                                                s.combo_overlay_menu,
                                            )
                                            .changed();
                                        changed |= ui
                                            .selectable_value(
                                                &mut self.ini_cfg.status_overlay,
                                                2,
                                                s.combo_overlay_always,
                                            )
                                            .changed();
                                        changed |= ui
                                            .selectable_value(
                                                &mut self.ini_cfg.status_overlay,
                                                0,
                                                s.combo_overlay_off,
                                            )
                                            .changed();
                                    });
                            },
                        );
                    }
                });
                ui.add_space(10.0);
            }
        }

        let master_enabled = self.ini_cfg.enabled;
        if !master_enabled {
            callout_banner(ui, AMBER_BG, AMBER_BD, ACCENT_GOLD, s.opti_master_disabled);
            ui.add_space(10.0);
        }

        ui.add_enabled_ui(master_enabled, |ui| {
            // Tier 1
            {
                const KEYS: [&str; 7] = [
                    "cull",
                    "sim",
                    "light_fast",
                    "rashader",
                    "instancing",
                    "terrain",
                    "hud_render",
                ];
                let vals = [
                    self.ini_cfg.cull,
                    self.ini_cfg.sim,
                    self.ini_cfg.light_fast,
                    self.ini_cfg.rashader,
                    self.ini_cfg.instancing,
                    self.ini_cfg.terrain,
                    self.ini_cfg.hud_render,
                ];
                let visible: Vec<usize> = (0..7)
                    .filter(|&i| matches_setting(&q, s.opti_tier1[i], EN.opti_tier1[i], KEYS[i]))
                    .collect();
                if !visible.is_empty() {
                    any_shown = true;
                    let on_count = vals.iter().filter(|&&v| v).count();
                    let sub = format!(
                        "{}/{} {} · {}",
                        on_count,
                        vals.len(),
                        s.on_word,
                        s.opti_sec_tier1_sub
                    );
                    section_box(ui, s.opti_sec_tier1, Some(&sub), |_| {}, |ui| {
                        for (pos, &idx) in visible.iter().enumerate() {
                            if pos > 0 {
                                row_spacer(ui);
                            }
                            let st = s.opti_tier1[idx];
                            let val = match idx {
                                0 => &mut self.ini_cfg.cull,
                                1 => &mut self.ini_cfg.sim,
                                2 => &mut self.ini_cfg.light_fast,
                                3 => &mut self.ini_cfg.rashader,
                                4 => &mut self.ini_cfg.instancing,
                                5 => &mut self.ini_cfg.terrain,
                                _ => &mut self.ini_cfg.hud_render,
                            };
                            changed |= setting_toggle(ui, val, st.title, st.desc, KEYS[idx]);
                        }
                    });
                    ui.add_space(10.0);
                }
            }

            // Tier 2 MT
            {
                const KEYS: [&str; 4] = ["mt_cull", "mt_enqueue", "mt_overlap", "mt_overgrowth"];
                let vals = [
                    self.ini_cfg.mt_cull,
                    self.ini_cfg.mt_enqueue,
                    self.ini_cfg.mt_overlap,
                    self.ini_cfg.mt_overgrowth,
                ];
                let visible_bools: Vec<usize> = (0..4)
                    .filter(|&i| {
                        matches_setting(&q, s.opti_tier2_bools[i], EN.opti_tier2_bools[i], KEYS[i])
                    })
                    .collect();
                let show_threads = matches_setting(&q, s.opti_threads, EN.opti_threads, "threads");
                if !visible_bools.is_empty() || show_threads {
                    any_shown = true;
                    let on_count = vals.iter().filter(|&&v| v).count();
                    let sub = format!(
                        "{}/{} {} · {}",
                        on_count,
                        vals.len(),
                        s.on_word,
                        s.opti_sec_tier2_sub
                    );
                    section_box(ui, s.opti_sec_tier2, Some(&sub), |_| {}, |ui| {
                        let mut rendered = 0usize;
                        for idx in visible_bools {
                            if rendered > 0 {
                                row_spacer(ui);
                            }
                            let st = s.opti_tier2_bools[idx];
                            let val = match idx {
                                0 => &mut self.ini_cfg.mt_cull,
                                1 => &mut self.ini_cfg.mt_enqueue,
                                2 => &mut self.ini_cfg.mt_overlap,
                                _ => &mut self.ini_cfg.mt_overgrowth,
                            };
                            changed |= setting_toggle(ui, val, st.title, st.desc, KEYS[idx]);
                            rendered += 1;
                        }
                        if show_threads {
                            if rendered > 0 {
                                row_spacer(ui);
                            }
                            changed |= setting_slider_i32(
                                ui,
                                &mut self.ini_cfg.threads,
                                0..=16,
                                s.opti_threads.title,
                                s.opti_threads.desc,
                                "threads",
                                "",
                            );
                        }
                    });
                    ui.add_space(10.0);
                }
            }

            // Load-time, disconnect & 32-bit VA
            {
                const KEYS: [&str; 13] = [
                    "fast_gamespy_check",
                    "skip_first_shader_reload",
                    "single_read_cfx",
                    "fast_archive_index",
                    "fast_console",
                    "tex_prefetch",
                    "fast_hud_init",
                    "fast_cpu_probe",
                    "shader_fx_cache",
                    "fast_ui_tex_load",
                    "fast_disconnect",
                    "default_pool_textures",
                    "deferred_shaders",
                ];
                let vals = [
                    self.ini_cfg.fast_gamespy_check,
                    self.ini_cfg.skip_first_shader_reload,
                    self.ini_cfg.single_read_cfx,
                    self.ini_cfg.fast_archive_index,
                    self.ini_cfg.fast_console,
                    self.ini_cfg.tex_prefetch,
                    self.ini_cfg.fast_hud_init,
                    self.ini_cfg.fast_cpu_probe,
                    self.ini_cfg.shader_fx_cache,
                    self.ini_cfg.fast_ui_tex_load,
                    self.ini_cfg.fast_disconnect,
                    self.ini_cfg.default_pool_textures != 0,
                    self.ini_cfg.deferred_shaders,
                ];
                let visible: Vec<usize> = (0..13)
                    .filter(|&i| matches_setting(&q, s.opti_load[i], EN.opti_load[i], KEYS[i]))
                    .collect();
                if !visible.is_empty() {
                    any_shown = true;
                    let on_count = vals.iter().filter(|&&v| v).count();
                    let sub = format!(
                        "{}/{} {} · {}",
                        on_count,
                        vals.len(),
                        s.on_word,
                        s.opti_sec_load_sub
                    );
                    section_box(ui, s.opti_sec_load, Some(&sub), |_| {}, |ui| {
                        for (pos, &idx) in visible.iter().enumerate() {
                            if pos > 0 {
                                row_spacer(ui);
                            }
                            let st = s.opti_load[idx];
                            if idx == 11 {
                                let pool_label = match self.ini_cfg.default_pool_textures {
                                    0 => s.combo_pool_off,
                                    2 => s.combo_pool_force,
                                    _ => s.combo_pool_auto,
                                };
                                setting_row_with_control(
                                    ui,
                                    st.title,
                                    st.desc,
                                    KEYS[idx],
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("opti_default_pool_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(pool_label)
                                            .show_ui(ui, |ui| {
                                                changed |= ui
                                                    .selectable_value(
                                                        &mut self.ini_cfg.default_pool_textures,
                                                        1,
                                                        s.combo_pool_auto,
                                                    )
                                                    .changed();
                                                changed |= ui
                                                    .selectable_value(
                                                        &mut self.ini_cfg.default_pool_textures,
                                                        2,
                                                        s.combo_pool_force,
                                                    )
                                                    .changed();
                                                changed |= ui
                                                    .selectable_value(
                                                        &mut self.ini_cfg.default_pool_textures,
                                                        0,
                                                        s.combo_pool_off,
                                                    )
                                                    .changed();
                                            });
                                    },
                                );
                            } else {
                                let val = match idx {
                                    0 => &mut self.ini_cfg.fast_gamespy_check,
                                    1 => &mut self.ini_cfg.skip_first_shader_reload,
                                    2 => &mut self.ini_cfg.single_read_cfx,
                                    3 => &mut self.ini_cfg.fast_archive_index,
                                    4 => &mut self.ini_cfg.fast_console,
                                    5 => &mut self.ini_cfg.tex_prefetch,
                                    6 => &mut self.ini_cfg.fast_hud_init,
                                    7 => &mut self.ini_cfg.fast_cpu_probe,
                                    8 => &mut self.ini_cfg.shader_fx_cache,
                                    9 => &mut self.ini_cfg.fast_ui_tex_load,
                                    10 => &mut self.ini_cfg.fast_disconnect,
                                    _ => &mut self.ini_cfg.deferred_shaders,
                                };
                                changed |= setting_toggle(ui, val, st.title, st.desc, KEYS[idx]);
                            }
                        }
                    });
                }
            }

            // Visual Polish (Opt-In)
            {
                let s_smooth = matches_setting(&q, s.opti_visual[0], EN.opti_visual[0], "smooth_lod");
                let s_ms = self.ini_cfg.smooth_lod
                    && matches_setting(&q, s.opti_visual[1], EN.opti_visual[1], "smooth_lod_ms");
                let s_terr = matches_setting(
                    &q,
                    s.opti_visual[2],
                    EN.opti_visual[2],
                    "terrain_detail_lod",
                );
                if s_smooth || s_ms || s_terr {
                    any_shown = true;
                    section_box(
                        ui,
                        s.opti_sec_visual,
                        Some(s.opti_sec_visual_sub),
                        |_| {},
                        |ui| {
                            let mut n = 0usize;
                            if s_smooth {
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.ini_cfg.smooth_lod,
                                    s.opti_visual[0].title,
                                    s.opti_visual[0].desc,
                                    "smooth_lod",
                                );
                                n += 1;
                            }
                            if s_ms {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_slider_i32(
                                    ui,
                                    &mut self.ini_cfg.smooth_lod_ms,
                                    50..=1000,
                                    s.opti_visual[1].title,
                                    s.opti_visual[1].desc,
                                    "smooth_lod_ms",
                                    " ms",
                                );
                                n += 1;
                            }
                            if s_terr {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.ini_cfg.terrain_detail_lod,
                                    s.opti_visual[2].title,
                                    s.opti_visual[2].desc,
                                    "terrain_detail_lod",
                                );
                            }
                        },
                    );
                }
            }
        });

        if !any_shown {
            full_width_card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
                ui.label(
                    RichText::new(Strings::no_settings_match(
                        self.lang(),
                        "pr_opti.ini",
                        q.trim(),
                    ))
                    .monospace()
                    .size(12.0)
                    .color(TEXT_MUTED),
                );
            });
        }

        if changed {
            self.ini_dirty = true;
        }
    }

    // -----------------------------------------------------------------------
    // QoL (pr_qol.ini) Sticky Bar + Tab
    // -----------------------------------------------------------------------
    fn draw_qol_sticky_bar(&mut self, ui: &mut egui::Ui) {
        let s = self.tr();
        let valid_dir = self.valid_game_dir();
        full_width_card(ui, BG_SUBCARD, BORDER_SUBTLE, |ui| {
            // Row 1: Presets + Save / Reload (all exact 23px height!)
            ui.horizontal(|ui| {
                ui.spacing_mut().item_spacing.x = 5.0;
                ui.label(
                    RichText::new(s.presets_lbl)
                        .size(11.0)
                        .family(mono_semibold_family())
                        .color(TEXT_MUTED),
                );
                if retro_button(ui, s.preset_recommended, Vec2::new(0.0, 23.0), true, false)
                    .clicked()
                {
                    self.qol_cfg.apply_preset(QolPreset::Recommended);
                    self.qol_dirty = true;
                }
                if retro_button(ui, s.preset_bugfixes_only, Vec2::new(0.0, 23.0), true, false)
                    .clicked()
                {
                    self.qol_cfg.apply_preset(QolPreset::BugfixesOnly);
                    self.qol_dirty = true;
                }
                if retro_button(ui, s.preset_disable_all, Vec2::new(0.0, 23.0), true, false)
                    .clicked()
                {
                    self.qol_cfg.apply_preset(QolPreset::Disabled);
                    self.qol_dirty = true;
                }

                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    ui.spacing_mut().item_spacing.x = 5.0;
                    if gold_cta_button(
                        ui,
                        s.btn_save_qol,
                        Vec2::new(108.0, 23.0),
                        valid_dir && self.qol_load_error.is_none(),
                    )
                    .clicked()
                    {
                        self.save_qol_ini();
                    }
                    if retro_button(ui, s.btn_reload, Vec2::new(54.0, 23.0), valid_dir, false)
                        .clicked()
                    {
                        self.qol_dirty = false;
                        let dir = self.game_dir_path();
                        self.reload_qol_if_needed(&dir);
                    }
                    if self.qol_dirty {
                        rect_tag(ui, s.unsaved_tag, AMBER_BG, AMBER_BD, ACCENT_GOLD);
                    }
                });
            });

            ui.add_space(6.0);
            subtle_divider(ui);
            ui.add_space(6.0);

            // Row 2: Crisp rectangular category buttons + live filter box (all 23px height!)
            ui.horizontal(|ui| {
                ui.spacing_mut().item_spacing.x = 4.0;
                for cat in QolCategory::ALL {
                    let selected = self.qol_cat == cat;
                    let fill = if selected {
                        Color32::from_rgb(40, 48, 40)
                    } else {
                        Color32::from_rgb(22, 26, 23)
                    };
                    let text_col = if selected { ACCENT_GOLD } else { TEXT_MUTED };
                    let stroke = if selected {
                        Stroke::new(1.0_f32, ACCENT_GOLD)
                    } else {
                        Stroke::new(1.0_f32, BORDER_SUBTLE)
                    };
                    let btn = egui::Button::new(
                        RichText::new(cat.label(s))
                            .size(11.0)
                            .family(mono_semibold_family())
                            .color(text_col),
                    )
                    .fill(fill)
                    .stroke(stroke)
                    .corner_radius(CornerRadius::ZERO)
                    .min_size(Vec2::new(0.0, 23.0));
                    if ui.add(btn).clicked() {
                        self.qol_cat = cat;
                    }
                }

                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    if !self.qol_filter.is_empty()
                        && retro_button(ui, "×", Vec2::new(23.0, 23.0), true, false).clicked()
                    {
                        self.qol_filter.clear();
                    }
                    let fw = ui.available_width().clamp(100.0, 200.0);
                    ui.add_sized(
                        [fw, 23.0],
                        egui::TextEdit::singleline(&mut self.qol_filter)
                            .font(egui::TextStyle::Monospace)
                            .margin(egui::Margin::symmetric(7, 4))
                            .hint_text(s.qol_filter_hint),
                    );
                });
            });
        });
    }

    fn draw_qol_tab(&mut self, ui: &mut egui::Ui) {
        let s = self.tr();
        let mut changed = false;
        let q = self.qol_filter.clone();
        let has_q = !q.trim().is_empty();
        let show_all = self.qol_cat == QolCategory::All;
        let mut any_shown = false;

        if let Some(err) = self.qol_load_error.clone() {
            let mut retry_qol = false;
            full_width_card(ui, RED_BG, RED_BD, |ui| {
                let rw = measure_btn_w(ui, s.btn_retry_reload, 88.0);
                two_column_row(
                    ui,
                    rw + 4.0,
                    12.0,
                    |ui| {
                        ui.add(
                            egui::Label::new(
                                RichText::new(format!(
                                    "Could not read existing {} ({}) — showing defaults. Saving is locked until the file can be reloaded cleanly.",
                                    QOL_INI_FILE_NAME, err
                                ))
                                .size(11.5)
                                .color(ACCENT_RED),
                            )
                            .wrap(),
                        );
                    },
                    |ui| {
                        if retro_button(ui, s.btn_retry_reload, Vec2::new(rw, 22.0), true, false)
                            .clicked()
                        {
                            retry_qol = true;
                        }
                    },
                );
            });
            if retry_qol {
                self.qol_dirty = false;
                let dir = self.game_dir_path();
                self.reload_qol_if_needed(&dir);
            }
            ui.add_space(10.0);
        }

        // General box shown in All view
        if show_all {
            const KEYS: [&str; 4] = ["enabled", "log", "crash_dumps", "check_updates"];
            let vis: Vec<usize> = (0..4)
                .filter(|&i| matches_setting(&q, s.qol_general[i], EN.qol_general[i], KEYS[i]))
                .collect();
            let show_overlay = matches_setting(
                &q,
                s.opti_status_overlay,
                EN.opti_status_overlay,
                "status_overlay",
            );
            if !vis.is_empty() || show_overlay {
                any_shown = true;
                section_box(
                    ui,
                    s.qol_sec_general,
                    Some(s.qol_sec_general_sub),
                    |_| {},
                    |ui| {
                        let mut n = 0usize;
                        for &idx in &vis {
                            if n > 0 {
                                row_spacer(ui);
                            }
                            let st = s.qol_general[idx];
                            let val = match idx {
                                0 => &mut self.qol_cfg.enabled,
                                1 => &mut self.qol_cfg.log,
                                2 => &mut self.qol_cfg.crash_dumps,
                                _ => &mut self.qol_cfg.check_updates,
                            };
                            changed |= setting_toggle(ui, val, st.title, st.desc, KEYS[idx]);
                            n += 1;
                        }
                        if show_overlay {
                            if n > 0 {
                                row_spacer(ui);
                            }
                            let ov_label = match self.qol_cfg.status_overlay {
                                0 => s.combo_overlay_off,
                                2 => s.combo_overlay_always,
                                _ => s.combo_overlay_menu,
                            };
                            setting_row_with_control(
                                ui,
                                s.opti_status_overlay.title,
                                s.opti_status_overlay.desc,
                                "status_overlay",
                                RIGHT_CONTROL_W,
                                |ui| {
                                    egui::ComboBox::from_id_salt("qol_status_overlay_combo")
                                        .width(RIGHT_CONTROL_W)
                                        .selected_text(ov_label)
                                        .show_ui(ui, |ui| {
                                            changed |= ui
                                                .selectable_value(
                                                    &mut self.qol_cfg.status_overlay,
                                                    1,
                                                    s.combo_overlay_menu,
                                                )
                                                .changed();
                                            changed |= ui
                                                .selectable_value(
                                                    &mut self.qol_cfg.status_overlay,
                                                    2,
                                                    s.combo_overlay_always,
                                                )
                                                .changed();
                                            changed |= ui
                                                .selectable_value(
                                                    &mut self.qol_cfg.status_overlay,
                                                    0,
                                                    s.combo_overlay_off,
                                                )
                                                .changed();
                                        });
                                },
                            );
                        }
                    },
                );
                ui.add_space(10.0);
            }
        }

        let master_enabled = self.qol_cfg.enabled;
        if !master_enabled {
            callout_banner(ui, AMBER_BG, AMBER_BD, ACCENT_GOLD, s.qol_master_disabled);
            ui.add_space(10.0);
        }

        let mut switch_to_install = false;

        ui.add_enabled_ui(master_enabled, |ui| {
            // 1. GRAPHICS & DISPLAY
            if show_all || self.qol_cat == QolCategory::Graphics {
                let s_af = matches_setting(&q, s.qol_graphics[0], EN.qol_graphics[0], "anisotropy");
                let s_lod = self.qol_cfg.anisotropy >= 2
                    && matches_setting(&q, s.qol_graphics[1], EN.qol_graphics[1], "aniso_lod_bias");
                let s_atoc =
                    matches_setting(&q, s.qol_graphics[2], EN.qol_graphics[2], "msaa_atoc");
                let s_sm =
                    matches_setting(&q, s.qol_graphics[3], EN.qol_graphics[3], "shadow_map_size");
                let s_ss =
                    matches_setting(&q, s.qol_graphics[4], EN.qol_graphics[4], "shadow_stabilize");

                if s_af || s_lod || s_atoc || s_sm || s_ss {
                    any_shown = true;
                    section_box(
                        ui,
                        s.qol_sec_graphics,
                        Some(s.qol_sec_graphics_sub),
                        |_| {},
                        |ui| {
                            let mut n = 0usize;
                            if s_af {
                                let af_label = match self.qol_cfg.anisotropy {
                                    0 => s.combo_vanilla_af.to_string(),
                                    v => format!("{}x AF", v),
                                };
                                setting_row_with_control(
                                    ui,
                                    s.qol_graphics[0].title,
                                    s.qol_graphics[0].desc,
                                    "anisotropy",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_aniso_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(af_label)
                                            .show_ui(ui, |ui| {
                                                for (val, label) in [
                                                    (0, s.combo_vanilla_af),
                                                    (4, "4x AF"),
                                                    (8, "8x AF"),
                                                    (16, "16x AF"),
                                                ] {
                                                    changed |= ui
                                                        .selectable_value(
                                                            &mut self.qol_cfg.anisotropy,
                                                            val,
                                                            label,
                                                        )
                                                        .changed();
                                                }
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_lod {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_slider_f32(
                                    ui,
                                    &mut self.qol_cfg.aniso_lod_bias,
                                    -1.0..=0.0,
                                    s.qol_graphics[1].title,
                                    s.qol_graphics[1].desc,
                                    "aniso_lod_bias",
                                );
                                n += 1;
                            }
                            if s_atoc {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.msaa_atoc,
                                    s.qol_graphics[2].title,
                                    s.qol_graphics[2].desc,
                                    "msaa_atoc",
                                );
                                n += 1;
                            }
                            if s_sm {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                let sm_label = match self.qol_cfg.shadow_map_size {
                                    0 => s.combo_stock_1024.to_string(),
                                    1024 => "1024px".to_string(),
                                    2048 => s.combo_2048_rec.to_string(),
                                    4096 => s.combo_4096_ultra.to_string(),
                                    v => format!("{}px", v),
                                };
                                setting_row_with_control(
                                    ui,
                                    s.qol_graphics[3].title,
                                    s.qol_graphics[3].desc,
                                    "shadow_map_size",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_shadow_res_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(sm_label)
                                            .show_ui(ui, |ui| {
                                                for (val, label) in [
                                                    (0, s.combo_stock_1024),
                                                    (2048, s.combo_2048_rec),
                                                    (4096, s.combo_4096_ultra),
                                                ] {
                                                    changed |= ui
                                                        .selectable_value(
                                                            &mut self.qol_cfg.shadow_map_size,
                                                            val,
                                                            label,
                                                        )
                                                        .changed();
                                                }
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_ss {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.shadow_stabilize,
                                    s.qol_graphics[4].title,
                                    s.qol_graphics[4].desc,
                                    "shadow_stabilize",
                                );
                            }
                        },
                    );
                    ui.add_space(10.0);
                }

                let s_fp = matches_setting(&q, s.qol_pacing[0], EN.qol_pacing[0], "frame_pacer");
                let s_pm = matches_setting(&q, s.qol_pacing[1], EN.qol_pacing[1], "pacer_mode");
                let s_fg = matches_setting(&q, s.qol_pacing[2], EN.qol_pacing[2], "fps_cap_game");
                let s_fm = matches_setting(&q, s.qol_pacing[3], EN.qol_pacing[3], "fps_cap_menu");
                let s_fu =
                    matches_setting(&q, s.qol_pacing[4], EN.qol_pacing[4], "fps_cap_unfocused");
                let s_ra =
                    matches_setting(&q, s.qol_pacing[5], EN.qol_pacing[5], "render_ahead_limit");
                let s_it = matches_setting(
                    &q,
                    s.qol_pacing[6],
                    EN.qol_pacing[6],
                    "fix_interp_time_precision",
                );
                let s_ig = matches_setting(
                    &q,
                    s.qol_pacing[7],
                    EN.qol_pacing[7],
                    "fix_frame_interp_guards",
                );

                if s_fp || s_pm || s_fg || s_fm || s_fu || s_ra || s_it || s_ig {
                    any_shown = true;
                    section_box(
                        ui,
                        s.qol_sec_pacing,
                        Some(s.qol_sec_pacing_sub),
                        |_| {},
                        |ui| {
                            let mut n = 0usize;
                            if s_fp {
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.frame_pacer,
                                    s.qol_pacing[0].title,
                                    s.qol_pacing[0].desc,
                                    "frame_pacer",
                                );
                                n += 1;
                            }
                            if s_pm {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                let pm_label = match self.qol_cfg.pacer_mode {
                                    1 => s.combo_pacer_reflex,
                                    2 => s.combo_pacer_latent,
                                    _ => s.combo_pacer_fixed,
                                };
                                setting_row_with_control(
                                    ui,
                                    s.qol_pacing[1].title,
                                    s.qol_pacing[1].desc,
                                    "pacer_mode",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_pacer_mode_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(pm_label)
                                            .show_ui(ui, |ui| {
                                                changed |= ui
                                                    .selectable_value(
                                                        &mut self.qol_cfg.pacer_mode,
                                                        0,
                                                        s.combo_pacer_fixed,
                                                    )
                                                    .changed();
                                                changed |= ui
                                                    .selectable_value(
                                                        &mut self.qol_cfg.pacer_mode,
                                                        1,
                                                        s.combo_pacer_reflex,
                                                    )
                                                    .changed();
                                                changed |= ui
                                                    .selectable_value(
                                                        &mut self.qol_cfg.pacer_mode,
                                                        2,
                                                        s.combo_pacer_latent,
                                                    )
                                                    .changed();
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_fg {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_slider_i32(
                                    ui,
                                    &mut self.qol_cfg.fps_cap_game,
                                    0..=300,
                                    s.qol_pacing[2].title,
                                    s.qol_pacing[2].desc,
                                    "fps_cap_game",
                                    " FPS",
                                );
                                n += 1;
                            }
                            if s_fm {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_slider_i32(
                                    ui,
                                    &mut self.qol_cfg.fps_cap_menu,
                                    0..=240,
                                    s.qol_pacing[3].title,
                                    s.qol_pacing[3].desc,
                                    "fps_cap_menu",
                                    " FPS",
                                );
                                n += 1;
                            }
                            if s_fu {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_slider_i32(
                                    ui,
                                    &mut self.qol_cfg.fps_cap_unfocused,
                                    0..=120,
                                    s.qol_pacing[4].title,
                                    s.qol_pacing[4].desc,
                                    "fps_cap_unfocused",
                                    " FPS",
                                );
                                n += 1;
                            }
                            if s_ra {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                let ra_label = match self.qol_cfg.render_ahead_limit {
                                    1 => s.combo_ra_strict,
                                    _ => s.combo_ra_default,
                                };
                                setting_row_with_control(
                                    ui,
                                    s.qol_pacing[5].title,
                                    s.qol_pacing[5].desc,
                                    "render_ahead_limit",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_render_ahead_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(ra_label)
                                            .show_ui(ui, |ui| {
                                                changed |= ui
                                                    .selectable_value(
                                                        &mut self.qol_cfg.render_ahead_limit,
                                                        0,
                                                        s.combo_ra_default,
                                                    )
                                                    .changed();
                                                changed |= ui
                                                    .selectable_value(
                                                        &mut self.qol_cfg.render_ahead_limit,
                                                        1,
                                                        s.combo_ra_strict,
                                                    )
                                                    .changed();
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_it {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.fix_interp_time_precision,
                                    s.qol_pacing[6].title,
                                    s.qol_pacing[6].desc,
                                    "fix_interp_time_precision",
                                );
                                n += 1;
                            }
                            if s_ig {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.fix_frame_interp_guards,
                                    s.qol_pacing[7].title,
                                    s.qol_pacing[7].desc,
                                    "fix_frame_interp_guards",
                                );
                            }
                        },
                    );
                    if show_all {
                        ui.add_space(10.0);
                    }
                }
            }

            // 2. AUDIO & OPENAL SOFT
            if show_all || self.qol_cat == QolCategory::Audio {
                let s_hrtf = matches_setting(&q, s.qol_audio[0], EN.qol_audio[0], "audio_hrtf");
                let s_hid = self.qol_cfg.audio_hrtf != 2
                    && matches_setting(&q, s.qol_audio[1], EN.qol_audio[1], "audio_hrtf_id");
                let s_eax = matches_setting(&q, s.qol_audio[2], EN.qol_audio[2], "audio_eax");
                let s_mv =
                    matches_setting(&q, s.qol_audio[3], EN.qol_audio[3], "audio_max_voices");
                let s_rl =
                    matches_setting(&q, s.qol_audio[4], EN.qol_audio[4], "audio_render_listener");
                let s_lim = matches_setting(&q, s.qol_audio[5], EN.qol_audio[5], "audio_limiter");
                let s_hp = matches_setting(&q, s.qol_audio[6], EN.qol_audio[6], "audio_hotplug");
                let s_dop =
                    matches_setting(&q, s.qol_audio[7], EN.qol_audio[7], "fix_audio_doppler");
                let s_ram = matches_setting(&q, s.qol_audio[8], EN.qol_audio[8], "fix_audio_ram");

                if s_hrtf || s_hid || s_eax || s_mv || s_rl || s_lim || s_hp || s_dop || s_ram {
                    any_shown = true;
                    section_box(
                        ui,
                        s.qol_sec_audio,
                        Some(s.qol_sec_audio_sub),
                        |_| {},
                        |ui| {
                            if !has_q {
                                if let Some(rep) = &self.report {
                                    if rep.check.valid_dir {
                                        if rep.check.bf2openal_is_openal_soft {
                                            callout_banner(
                                                ui,
                                                GREEN_BG,
                                                GREEN_BD,
                                                ACCENT_GREEN,
                                                s.oal_detected_banner,
                                            );
                                        } else {
                                            egui::Frame::NONE
                                                .fill(AMBER_BG)
                                                .corner_radius(CornerRadius::ZERO)
                                                .stroke(Stroke::new(1.0_f32, AMBER_BD))
                                                .inner_margin(egui::Margin::symmetric(10, 7))
                                                .show(ui, |ui| {
                                                    ui.set_width(ui.available_width());
                                                    let bw =
                                                        measure_btn_w(ui, s.btn_open_install, 98.0);
                                                    two_column_row(
                                                        ui,
                                                        bw + 4.0,
                                                        12.0,
                                                        |ui| {
                                                            ui.add(
                                                                egui::Label::new(
                                                                    RichText::new(
                                                                        s.oal_stock_banner,
                                                                    )
                                                                    .size(11.5)
                                                                    .color(Color32::from_rgb(
                                                                        235, 208, 140,
                                                                    )),
                                                                )
                                                                .wrap(),
                                                            );
                                                        },
                                                        |ui| {
                                                            if gold_cta_button(
                                                                ui,
                                                                s.btn_open_install,
                                                                Vec2::new(bw, 23.0),
                                                                true,
                                                            )
                                                            .clicked()
                                                            {
                                                                switch_to_install = true;
                                                            }
                                                        },
                                                    );
                                                });
                                        }
                                        ui.add_space(8.0);
                                    }
                                }
                            }

                            let mut n = 0usize;
                            if s_hrtf {
                                let hrtf_label = match self.qol_cfg.audio_hrtf {
                                    1 => s.combo_hrtf_on,
                                    2 => s.combo_hrtf_off,
                                    _ => s.combo_hrtf_auto,
                                };
                                setting_row_with_control(
                                    ui,
                                    s.qol_audio[0].title,
                                    s.qol_audio[0].desc,
                                    "audio_hrtf",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_audio_hrtf_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(hrtf_label)
                                            .show_ui(ui, |ui| {
                                                for (val, label) in [
                                                    (0, s.combo_hrtf_auto),
                                                    (1, s.combo_hrtf_on_rec),
                                                    (2, s.combo_hrtf_off),
                                                ] {
                                                    changed |= ui
                                                        .selectable_value(
                                                            &mut self.qol_cfg.audio_hrtf,
                                                            val,
                                                            label,
                                                        )
                                                        .changed();
                                                }
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_hid {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_slider_i32(
                                    ui,
                                    &mut self.qol_cfg.audio_hrtf_id,
                                    -1..=64,
                                    s.qol_audio[1].title,
                                    s.qol_audio[1].desc,
                                    "audio_hrtf_id",
                                    "",
                                );
                                n += 1;
                            }
                            if s_eax {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.audio_eax,
                                    s.qol_audio[2].title,
                                    s.qol_audio[2].desc,
                                    "audio_eax",
                                );
                                n += 1;
                            }
                            if s_mv {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                let mv_label = match self.qol_cfg.audio_max_voices {
                                    0 => s.combo_voices_stock.to_string(),
                                    64 => s.combo_voices_64_rec.to_string(),
                                    128 => s.combo_voices_128.to_string(),
                                    v => format!("{} {}", v, s.voices_unit),
                                };
                                setting_row_with_control(
                                    ui,
                                    s.qol_audio[3].title,
                                    s.qol_audio[3].desc,
                                    "audio_max_voices",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_audio_max_voices_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(mv_label)
                                            .show_ui(ui, |ui| {
                                                for (val, label) in [
                                                    (0, s.combo_voices_stock),
                                                    (64, s.combo_voices_64_rec),
                                                    (128, s.combo_voices_128),
                                                ] {
                                                    changed |= ui
                                                        .selectable_value(
                                                            &mut self.qol_cfg.audio_max_voices,
                                                            val,
                                                            label,
                                                        )
                                                        .changed();
                                                }
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_rl {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.audio_render_listener,
                                    s.qol_audio[4].title,
                                    s.qol_audio[4].desc,
                                    "audio_render_listener",
                                );
                                n += 1;
                            }
                            if s_lim {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.audio_limiter,
                                    s.qol_audio[5].title,
                                    s.qol_audio[5].desc,
                                    "audio_limiter",
                                );
                                n += 1;
                            }
                            if s_hp {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.audio_hotplug,
                                    s.qol_audio[6].title,
                                    s.qol_audio[6].desc,
                                    "audio_hotplug",
                                );
                                n += 1;
                            }
                            if s_dop {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.fix_audio_doppler,
                                    s.qol_audio[7].title,
                                    s.qol_audio[7].desc,
                                    "fix_audio_doppler",
                                );
                                n += 1;
                            }
                            if s_ram {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.fix_audio_ram,
                                    s.qol_audio[8].title,
                                    s.qol_audio[8].desc,
                                    "fix_audio_ram",
                                );
                            }
                        },
                    );
                    ui.add_space(10.0);
                }

                let s_uv =
                    matches_setting(&q, s.qol_volume[0], EN.qol_volume[0], "unfocused_volume");
                let s_lv = matches_setting(&q, s.qol_volume[1], EN.qol_volume[1], "loading_volume");
                let s_ek = matches_setting(&q, s.qol_volume[2], EN.qol_volume[2], "earplugs_key");
                let s_ev = self.qol_cfg.earplugs_key != 0
                    && matches_setting(&q, s.qol_volume[3], EN.qol_volume[3], "earplugs_volume");

                if s_uv || s_lv || s_ek || s_ev {
                    any_shown = true;
                    section_box(
                        ui,
                        s.qol_sec_volume,
                        Some(s.qol_sec_volume_sub),
                        |_| {},
                        |ui| {
                            let mut n = 0usize;
                            if s_uv {
                                changed |= setting_slider_f32(
                                    ui,
                                    &mut self.qol_cfg.unfocused_volume,
                                    0.0..=1.0,
                                    s.qol_volume[0].title,
                                    s.qol_volume[0].desc,
                                    "unfocused_volume",
                                );
                                n += 1;
                            }
                            if s_lv {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_slider_f32(
                                    ui,
                                    &mut self.qol_cfg.loading_volume,
                                    0.0..=1.0,
                                    s.qol_volume[1].title,
                                    s.qol_volume[1].desc,
                                    "loading_volume",
                                );
                                n += 1;
                            }
                            if s_ek {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                let ep_label = match self.qol_cfg.earplugs_key {
                                    0 => s.combo_disabled.to_string(),
                                    0x77 => "F8".to_string(),
                                    0x78 => "F9".to_string(),
                                    0x79 => "F10".to_string(),
                                    0x7A => "F11".to_string(),
                                    0x13 => "Pause".to_string(),
                                    0x91 => "ScrollLock".to_string(),
                                    0x6D => "Numpad -".to_string(),
                                    vk => format!("VK 0x{:02X}", vk),
                                };
                                setting_row_with_control(
                                    ui,
                                    s.qol_volume[2].title,
                                    s.qol_volume[2].desc,
                                    "earplugs_key",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_earplugs_key_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(ep_label)
                                            .show_ui(ui, |ui| {
                                                for (vk, label) in [
                                                    (0, s.combo_disabled),
                                                    (0x77, "F8"),
                                                    (0x78, "F9"),
                                                    (0x79, "F10"),
                                                    (0x7A, "F11"),
                                                    (0x13, "Pause"),
                                                    (0x91, "ScrollLock"),
                                                    (0x6D, "Numpad -"),
                                                ] {
                                                    changed |= ui
                                                        .selectable_value(
                                                            &mut self.qol_cfg.earplugs_key,
                                                            vk,
                                                            label,
                                                        )
                                                        .changed();
                                                }
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_ev {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_slider_f32(
                                    ui,
                                    &mut self.qol_cfg.earplugs_volume,
                                    0.0..=1.0,
                                    s.qol_volume[3].title,
                                    s.qol_volume[3].desc,
                                    "earplugs_volume",
                                );
                            }
                        },
                    );
                    if show_all {
                        ui.add_space(10.0);
                    }
                }
            }

            // 3. INPUT & AIMING
            if show_all || self.qol_cat == QolCategory::Input {
                const KEYS: [&str; 6] = [
                    "raw_input",
                    "kbd_overflow_fix",
                    "fix_look_deadzone",
                    "fix_axis_quantization",
                    "fix_dropped_taps",
                    "fix_joystick_freeze",
                ];
                let vis_in: Vec<usize> = (0..6)
                    .filter(|&i| {
                        matches_setting(&q, s.qol_input_bools[i], EN.qol_input_bools[i], KEYS[i])
                    })
                    .collect();
                let s_hc = matches_setting(&q, s.qol_hw_cursor, EN.qol_hw_cursor, "hardware_cursor");
                if !vis_in.is_empty() || s_hc {
                    any_shown = true;
                    section_box(
                        ui,
                        s.qol_sec_input,
                        Some(s.qol_sec_input_sub),
                        |_| {},
                        |ui| {
                            let mut n = 0usize;
                            for &idx in &vis_in {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                let st = s.qol_input_bools[idx];
                                let val = match idx {
                                    0 => &mut self.qol_cfg.raw_input,
                                    1 => &mut self.qol_cfg.kbd_overflow_fix,
                                    2 => &mut self.qol_cfg.fix_look_deadzone,
                                    3 => &mut self.qol_cfg.fix_axis_quantization,
                                    4 => &mut self.qol_cfg.fix_dropped_taps,
                                    _ => &mut self.qol_cfg.fix_joystick_freeze,
                                };
                                changed |= setting_toggle(ui, val, st.title, st.desc, KEYS[idx]);
                                n += 1;
                            }
                            if s_hc {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                let hc_label = match self.qol_cfg.hardware_cursor {
                                    1 => s.combo_hc_on,
                                    0 => s.combo_hc_off,
                                    _ => s.combo_hc_auto,
                                };
                                setting_row_with_control(
                                    ui,
                                    s.qol_hw_cursor.title,
                                    s.qol_hw_cursor.desc,
                                    "hardware_cursor",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_hardware_cursor_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(hc_label)
                                            .show_ui(ui, |ui| {
                                                changed |= ui
                                                    .selectable_value(
                                                        &mut self.qol_cfg.hardware_cursor,
                                                        -1,
                                                        s.combo_hc_auto,
                                                    )
                                                    .changed();
                                                changed |= ui
                                                    .selectable_value(
                                                        &mut self.qol_cfg.hardware_cursor,
                                                        1,
                                                        s.combo_hc_on,
                                                    )
                                                    .changed();
                                                changed |= ui
                                                    .selectable_value(
                                                        &mut self.qol_cfg.hardware_cursor,
                                                        0,
                                                        s.combo_hc_off,
                                                    )
                                                    .changed();
                                            });
                                    },
                                );
                            }
                        },
                    );
                    ui.add_space(10.0);
                }

                let s_zs = matches_setting(&q, s.qol_aim[0], EN.qol_aim[0], "zoom_sens_scale");
                let s_zc = self.qol_cfg.zoom_sens_scale
                    && matches_setting(&q, s.qol_aim[1], EN.qol_aim[1], "zoom_sens_coeff");
                let s_ads = matches_setting(&q, s.qol_aim[2], EN.qol_aim[2], "ads_sens_scale");

                if s_zs || s_zc || s_ads {
                    any_shown = true;
                    section_box(
                        ui,
                        s.qol_sec_aim,
                        Some(s.qol_sec_aim_sub),
                        |_| {},
                        |ui| {
                            let mut n = 0usize;
                            if s_zs {
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.zoom_sens_scale,
                                    s.qol_aim[0].title,
                                    s.qol_aim[0].desc,
                                    "zoom_sens_scale",
                                );
                                n += 1;
                            }
                            if s_zc {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_slider_f32(
                                    ui,
                                    &mut self.qol_cfg.zoom_sens_coeff,
                                    0.0..=2.0,
                                    s.qol_aim[1].title,
                                    s.qol_aim[1].desc,
                                    "zoom_sens_coeff",
                                );
                                n += 1;
                            }
                            if s_ads {
                                if n > 0 {
                                    row_spacer(ui);
                                }
                                changed |= setting_slider_f32(
                                    ui,
                                    &mut self.qol_cfg.ads_sens_scale,
                                    0.1..=1.0,
                                    s.qol_aim[2].title,
                                    s.qol_aim[2].desc,
                                    "ads_sens_scale",
                                );
                            }
                        },
                    );
                    if show_all {
                        ui.add_space(10.0);
                    }
                }
            }

            // 4. NETWORK & INTERPOLATION
            if show_all || self.qol_cat == QolCategory::Network {
                const KEYS: [&str; 18] = [
                    "net_interp_fix",
                    "force_lan_rate",
                    "interp_ms",
                    "extrap_ms",
                    "net_socket_tuning",
                    "net_qos_priority",
                    "fix_remote_soldier_interp",
                    "infantry_interp_mode",
                    "infantry_interp_max_ms",
                    "fix_remote_turret_interp",
                    "fix_remote_vehicle_interp",
                    "fix_remote_projectile_interp",
                    "remote_weapon_deviation",
                    "fix_recoil_replay",
                    "recoil_snap_smooth_ms",
                    "pos_snap_smooth_ms",
                    "fix_replay_prev_transform",
                    "fix_soldier_collision_sync",
                ];
                let vis: Vec<usize> = (0..KEYS.len())
                    .filter(|&i| {
                        let visible_by_dep = match i {
                            2 | 3 => self.qol_cfg.net_interp_fix,
                            7 => self.qol_cfg.fix_remote_soldier_interp,
                            8 => {
                                self.qol_cfg.fix_remote_soldier_interp
                                    && self.qol_cfg.infantry_interp_mode == 2
                            }
                            _ => true,
                        };
                        visible_by_dep
                            && matches_setting(&q, s.qol_net[i], EN.qol_net[i], KEYS[i])
                    })
                    .collect();
                if !vis.is_empty() {
                    any_shown = true;
                    section_box(
                        ui,
                        s.qol_sec_net,
                        Some(s.qol_sec_net_sub),
                        |_| {},
                        |ui| {
                            for (pos, &idx) in vis.iter().enumerate() {
                                if pos > 0 {
                                    row_spacer(ui);
                                }
                                let st = s.qol_net[idx];
                                match idx {
                                    0 => {
                                        changed |= setting_toggle(
                                            ui,
                                            &mut self.qol_cfg.net_interp_fix,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                        );
                                    }
                                    1 => {
                                        changed |= setting_toggle(
                                            ui,
                                            &mut self.qol_cfg.force_lan_rate,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                        );
                                    }
                                    2 => {
                                        changed |= setting_slider_i32(
                                            ui,
                                            &mut self.qol_cfg.interp_ms,
                                            50..=420,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                            " ms",
                                        );
                                    }
                                    3 => {
                                        changed |= setting_slider_i32(
                                            ui,
                                            &mut self.qol_cfg.extrap_ms,
                                            0..=1200,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                            " ms",
                                        );
                                    }
                                    4 => {
                                        changed |= setting_toggle(
                                            ui,
                                            &mut self.qol_cfg.net_socket_tuning,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                        );
                                    }
                                    5 => {
                                        changed |= setting_toggle(
                                            ui,
                                            &mut self.qol_cfg.net_qos_priority,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                        );
                                    }
                                    6 => {
                                        changed |= setting_toggle(
                                            ui,
                                            &mut self.qol_cfg.fix_remote_soldier_interp,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                        );
                                    }
                                    7 => {
                                        let im_label = match self.qol_cfg.infantry_interp_mode {
                                            1 => s.combo_inf_interp_enhanced,
                                            2 => s.combo_inf_interp_adaptive,
                                            _ => s.combo_inf_interp_legacy,
                                        };
                                        setting_row_with_control(
                                            ui,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                            RIGHT_CONTROL_W,
                                            |ui| {
                                                egui::ComboBox::from_id_salt(
                                                    "qol_infantry_interp_mode_combo",
                                                )
                                                .width(RIGHT_CONTROL_W)
                                                .selected_text(im_label)
                                                .show_ui(ui, |ui| {
                                                    changed |= ui
                                                        .selectable_value(
                                                            &mut self.qol_cfg.infantry_interp_mode,
                                                            0,
                                                            s.combo_inf_interp_legacy,
                                                        )
                                                        .changed();
                                                    changed |= ui
                                                        .selectable_value(
                                                            &mut self.qol_cfg.infantry_interp_mode,
                                                            1,
                                                            s.combo_inf_interp_enhanced,
                                                        )
                                                        .changed();
                                                    changed |= ui
                                                        .selectable_value(
                                                            &mut self.qol_cfg.infantry_interp_mode,
                                                            2,
                                                            s.combo_inf_interp_adaptive,
                                                        )
                                                        .changed();
                                                });
                                            },
                                        );
                                    }
                                    8 => {
                                        changed |= setting_slider_i32(
                                            ui,
                                            &mut self.qol_cfg.infantry_interp_max_ms,
                                            100..=420,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                            " ms",
                                        );
                                    }
                                    9 => {
                                        changed |= setting_toggle(
                                            ui,
                                            &mut self.qol_cfg.fix_remote_turret_interp,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                        );
                                    }
                                    10 => {
                                        changed |= setting_toggle(
                                            ui,
                                            &mut self.qol_cfg.fix_remote_vehicle_interp,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                        );
                                    }
                                    11 => {
                                        changed |= setting_toggle(
                                            ui,
                                            &mut self.qol_cfg.fix_remote_projectile_interp,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                        );
                                    }
                                    12 => {
                                        changed |= setting_toggle(
                                            ui,
                                            &mut self.qol_cfg.remote_weapon_deviation,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                        );
                                    }
                                    13 => {
                                        changed |= setting_toggle(
                                            ui,
                                            &mut self.qol_cfg.fix_recoil_replay,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                        );
                                    }
                                    14 => {
                                        changed |= setting_slider_i32(
                                            ui,
                                            &mut self.qol_cfg.recoil_snap_smooth_ms,
                                            0..=150,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                            " ms",
                                        );
                                    }
                                    15 => {
                                        changed |= setting_slider_i32(
                                            ui,
                                            &mut self.qol_cfg.pos_snap_smooth_ms,
                                            0..=150,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                            " ms",
                                        );
                                    }
                                    16 => {
                                        changed |= setting_toggle(
                                            ui,
                                            &mut self.qol_cfg.fix_replay_prev_transform,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                        );
                                    }
                                    _ => {
                                        changed |= setting_toggle(
                                            ui,
                                            &mut self.qol_cfg.fix_soldier_collision_sync,
                                            st.title,
                                            st.desc,
                                            KEYS[idx],
                                        );
                                    }
                                }
                            }
                        },
                    );
                    if show_all {
                        ui.add_space(10.0);
                    }
                }
            }

            // 5. RETAIL PR BUGFIXES & WINDOW
            if show_all || self.qol_cat == QolCategory::Bugfixes {
                const KEYS: [&str; 11] = [
                    "fix_large_map_jitter",
                    "fix_minimap_laa",
                    "fix_water_snap",
                    "fix_global_time_precision",
                    "fix_water_ring_guard",
                    "fix_ground_fx_mat",
                    "fix_logo_url",
                    "fix_first_spawn_kit",
                    "fix_video_fallback",
                    "flash_on_load",
                    "borderless",
                ];
                let vis_bug: Vec<usize> = (0..11)
                    .filter(|&i| matches_setting(&q, s.qol_bugs[i], EN.qol_bugs[i], KEYS[i]))
                    .collect();
                if !vis_bug.is_empty() {
                    any_shown = true;
                    section_box(
                        ui,
                        s.qol_sec_bugs,
                        Some(s.qol_sec_bugs_sub),
                        |_| {},
                        |ui| {
                            for (pos, &idx) in vis_bug.iter().enumerate() {
                                if pos > 0 {
                                    row_spacer(ui);
                                }
                                let st = s.qol_bugs[idx];
                                let val = match idx {
                                    0 => &mut self.qol_cfg.fix_large_map_jitter,
                                    1 => &mut self.qol_cfg.fix_minimap_laa,
                                    2 => &mut self.qol_cfg.fix_water_snap,
                                    3 => &mut self.qol_cfg.fix_global_time_precision,
                                    4 => &mut self.qol_cfg.fix_water_ring_guard,
                                    5 => &mut self.qol_cfg.fix_ground_fx_mat,
                                    6 => &mut self.qol_cfg.fix_logo_url,
                                    7 => &mut self.qol_cfg.fix_first_spawn_kit,
                                    8 => &mut self.qol_cfg.fix_video_fallback,
                                    9 => &mut self.qol_cfg.flash_on_load,
                                    _ => &mut self.qol_cfg.borderless,
                                };
                                changed |= setting_toggle(ui, val, st.title, st.desc, KEYS[idx]);
                            }
                        },
                    );
                }
            }
        });

        if !any_shown {
            full_width_card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
                ui.label(
                    RichText::new(Strings::no_settings_match(
                        self.lang(),
                        "pr_qol.ini",
                        q.trim(),
                    ))
                    .monospace()
                    .size(12.0)
                    .color(TEXT_MUTED),
                );
            });
        }

        if switch_to_install {
            self.tab = Tab::Install;
        }
        if changed {
            self.qol_dirty = true;
        }
    }

    // -----------------------------------------------------------------------
    // Diagnostics Tab
    // -----------------------------------------------------------------------
    fn draw_diagnostics_tab(&mut self, ui: &mut egui::Ui) {
        let s = self.tr();
        let valid_dir = self.valid_game_dir();
        let mut do_export_bundle = false;
        let mut do_clear_crash = false;
        section_box(
            ui,
            s.sec_support,
            None,
            |ui| {
                if gold_cta_button(
                    ui,
                    s.btn_export_bundle,
                    Vec2::new(150.0, 20.0),
                    valid_dir,
                )
                .clicked()
                {
                    do_export_bundle = true;
                }
            },
            |ui| {
                ui.add(
                    egui::Label::new(RichText::new(s.support_desc).size(12.0).color(TEXT_MUTED))
                        .wrap(),
                );
                if self.crash_log_present {
                    ui.add_space(7.0);
                    callout_banner(ui, RED_BG, RED_BD, ACCENT_RED, s.crash_detected_banner);
                    ui.add_space(5.0);
                    ui.horizontal(|ui| {
                        ui.label(
                            RichText::new(s.crash_rotate_note)
                                .size(11.0)
                                .color(TEXT_DIM),
                        );
                        ui.with_layout(
                            egui::Layout::right_to_left(egui::Align::Center),
                            |ui| {
                                if retro_button(
                                    ui,
                                    s.btn_clear_crash,
                                    Vec2::new(150.0, 22.0),
                                    true,
                                    true,
                                )
                                .clicked()
                                {
                                    do_clear_crash = true;
                                }
                            },
                        );
                    });
                } else {
                    ui.add_space(4.0);
                    ui.label(
                        RichText::new(s.logs_rotate_note)
                            .size(11.0)
                            .color(TEXT_DIM),
                    );
                }
            },
        );
        if do_export_bundle {
            self.export_support_bundle_dialog();
        }
        if do_clear_crash {
            let dir = self.game_dir_path();
            match clear_crash_reports(&dir) {
                Ok(removed) => {
                    self.refresh_log_preview(&dir);
                    self.active_error_banner = None;
                    self.status_banner =
                        Some((ACCENT_GREEN, Strings::cleared_crash(self.lang(), removed)));
                }
                Err(e) => {
                    self.refresh_log_preview(&dir);
                    self.set_error(e);
                }
            }
        }
        ui.add_space(10.0);

        if cfg!(target_os = "linux") {
            self.draw_wine_helper_card(ui);
            ui.add_space(10.0);
        }

        // Binary hashes & safety override
        let mut open_game_folder = false;
        section_box(
            ui,
            s.sec_verify,
            Some(s.sec_verify_sub),
            |ui| {
                if retro_button(
                    ui,
                    s.btn_open_game_folder,
                    Vec2::new(110.0, 20.0),
                    valid_dir,
                    false,
                )
                .clicked()
                {
                    open_game_folder = true;
                }
            },
            |ui| {
                if let Some(rep) = &self.report {
                    let mut rows: Vec<(
                        &str,
                        Option<&str>,
                        Option<(String, Color32, Color32, Color32)>,
                    )> = vec![
                        (
                            "PRBF2.exe",
                            rep.check.prbf2_exe_sha256.as_deref(),
                            rep.check.matched_version_label.as_deref().map(|_| {
                                (
                                    s.tag_pr_verified.to_string(),
                                    GREEN_BG,
                                    GREEN_BD,
                                    ACCENT_GREEN,
                                )
                            }),
                        ),
                        (
                            "RendDX9.dll",
                            rep.check.renddx9_sha256.as_deref(),
                            rep.check.matched_version_label.as_deref().map(|_| {
                                (
                                    s.tag_pr_verified.to_string(),
                                    GREEN_BG,
                                    GREEN_BD,
                                    ACCENT_GREEN,
                                )
                            }),
                        ),
                        (
                            DLL_MEMORY,
                            rep.check.memory_dll_sha256.as_deref(),
                            if rep.check.is_stock_memory_dll {
                                Some((
                                    s.tag_stock_retail.to_string(),
                                    BG_INSET,
                                    BORDER_SUBTLE,
                                    TEXT_MUTED,
                                ))
                            } else {
                                None
                            },
                        ),
                        (
                            DLL_BF2_OPENAL,
                            rep.check.bf2openal_dll_sha256.as_deref(),
                            if rep.check.is_stock_bf2openal_dll {
                                Some((
                                    s.tag_stock_creative.to_string(),
                                    BG_INSET,
                                    BORDER_SUBTLE,
                                    TEXT_MUTED,
                                ))
                            } else if rep.check.bf2openal_is_openal_soft {
                                Some((
                                    s.tag_openal_soft.to_string(),
                                    GREEN_BG,
                                    GREEN_BD,
                                    ACCENT_GREEN,
                                ))
                            } else {
                                None
                            },
                        ),
                        (DLL_PR_OPTI, rep.check.pr_opti_dll_sha256.as_deref(), None),
                        (DLL_PR_QOL, rep.check.pr_qol_dll_sha256.as_deref(), None),
                        (
                            DLL_D3D9,
                            rep.check.d3d9_dll_sha256.as_deref(),
                            if rep.check.d3d9_is_propti_loader {
                                Some((
                                    s.tag_propti_loader.to_string(),
                                    GREEN_BG,
                                    GREEN_BD,
                                    ACCENT_GREEN,
                                ))
                            } else {
                                None
                            },
                        ),
                    ];
                    if rep.check.d3d9_dxvk_dll_sha256.is_some() {
                        let dxvk_tag = match &rep.dxvk_health {
                            ComponentHealth::UpToDate { version } => Some((
                                format!("DXVK v{}", version),
                                GREEN_BG,
                                GREEN_BD,
                                ACCENT_GREEN,
                            )),
                            ComponentHealth::ModifiedExternally { version, .. } => Some((
                                format!("DXVK v{} · {}", version, s.st_modified),
                                AMBER_BG,
                                AMBER_BD,
                                ACCENT_GOLD,
                            )),
                            ComponentHealth::Unmanaged { .. } => {
                                Some((s.tag_unmanaged.to_string(), AMBER_BG, AMBER_BD, ACCENT_GOLD))
                            }
                            _ => None,
                        };
                        rows.push((
                            DLL_D3D9_DXVK,
                            rep.check.d3d9_dxvk_dll_sha256.as_deref(),
                            dxvk_tag,
                        ));
                    }
                    if rep.check.d3d9_chain_present {
                        let chain_tag = if rep.check.d3d9_chain_is_dxvk {
                            (
                                s.tag_chained_dxvk.to_string(),
                                GREEN_BG,
                                GREEN_BD,
                                ACCENT_GREEN,
                            )
                        } else if rep.check.d3d9_chain_is_reshade {
                            (
                                s.tag_chained_reshade.to_string(),
                                AMBER_BG,
                                AMBER_BD,
                                ACCENT_GOLD,
                            )
                        } else {
                            (s.tag_chained.to_string(), BLUE_BG, BLUE_BD, ACCENT_BLUE)
                        };
                        rows.push((DLL_D3D9_CHAIN, Some("present"), Some(chain_tag)));
                    }

                    let left_cell = |ui: &mut egui::Ui,
                                     w: f32,
                                     h: f32,
                                     add: &mut dyn FnMut(&mut egui::Ui)| {
                        ui.allocate_ui_with_layout(
                            Vec2::new(w, h),
                            egui::Layout::left_to_right(egui::Align::Center),
                            |ui| {
                                ui.set_min_width(w);
                                add(ui);
                            },
                        );
                    };
                    egui::Frame::NONE
                        .fill(BG_SUBCARD)
                        .stroke(Stroke::new(1.0_f32, BORDER_DIM))
                        .inner_margin(egui::Margin::symmetric(8, 5))
                        .show(ui, |ui| {
                            ui.set_width(ui.available_width());
                            ui.horizontal(|ui| {
                                left_cell(ui, 150.0, 14.0, &mut |ui| {
                                    ui.label(
                                        RichText::new(s.col_file)
                                            .family(mono_semibold_family())
                                            .size(10.0)
                                            .color(TEXT_MUTED),
                                    );
                                });
                                left_cell(ui, 160.0, 14.0, &mut |ui| {
                                    ui.label(
                                        RichText::new(s.col_sha)
                                            .family(mono_semibold_family())
                                            .size(10.0)
                                            .color(TEXT_MUTED),
                                    );
                                });
                                ui.label(
                                    RichText::new(s.col_identity)
                                        .family(mono_semibold_family())
                                        .size(10.0)
                                        .color(TEXT_MUTED),
                                );
                            });
                        });

                    for (idx, (name, hash_opt, tag_opt)) in rows.into_iter().enumerate() {
                        let bg = if idx % 2 == 1 { BG_ROW_ALT } else { BG_CARD };
                        egui::Frame::NONE
                            .fill(bg)
                            .inner_margin(egui::Margin::symmetric(8, 4))
                            .show(ui, |ui| {
                                ui.set_width(ui.available_width());
                                ui.horizontal(|ui| {
                                    left_cell(ui, 150.0, 20.0, &mut |ui| {
                                        ui.label(
                                            RichText::new(name)
                                                .family(mono_semibold_family())
                                                .size(12.0)
                                                .color(TEXT_PRIMARY),
                                        );
                                    });
                                    left_cell(ui, 160.0, 20.0, &mut |ui| match hash_opt {
                                        Some("present") => {
                                            ui.label(
                                                RichText::new(s.hash_present)
                                                    .monospace()
                                                    .size(12.0)
                                                    .color(ACCENT_BLUE),
                                            );
                                        }
                                        Some(hash) => {
                                            ui.label(
                                                RichText::new(short_hash(hash))
                                                    .monospace()
                                                    .size(12.0)
                                                    .color(ACCENT_BLUE),
                                            )
                                            .on_hover_text(hash);
                                        }
                                        None => {
                                            ui.label(
                                                RichText::new(s.hash_not_present)
                                                    .monospace()
                                                    .size(11.0)
                                                    .color(TEXT_DIM),
                                            );
                                        }
                                    });
                                    if let Some((lbl, bg_t, bd_t, fg_t)) = tag_opt {
                                        rect_tag(ui, &lbl, bg_t, bd_t, fg_t);
                                    }
                                });
                            });
                    }
                } else {
                    ui.label(RichText::new(s.no_game_folder).color(TEXT_MUTED));
                }

                ui.add_space(9.0);
                subtle_divider(ui);
                ui.add_space(7.0);
                let vk_col = match &self.vulkan_preflight.status {
                    VulkanSupportStatus::Eligible { .. } => ACCENT_GREEN,
                    VulkanSupportStatus::EligibleNoGpl { .. } => ACCENT_GOLD,
                    VulkanSupportStatus::LinuxNativeWine => ACCENT_BLUE,
                    VulkanSupportStatus::MissingMaintenance5 { .. }
                    | VulkanSupportStatus::UnsupportedVersion { .. }
                    | VulkanSupportStatus::NoVulkanDriver { .. } => ACCENT_RED,
                };
                ui.horizontal_wrapped(|ui| {
                    ui.label(
                        RichText::new(s.diag_vulkan_lbl)
                            .family(mono_semibold_family())
                            .size(11.0)
                            .color(TEXT_MUTED),
                    );
                    ui.label(
                        RichText::new(self.vulkan_preflight.summary_line())
                            .monospace()
                            .size(11.0)
                            .color(vk_col),
                    );
                });

                ui.add_space(7.0);
                subtle_divider(ui);
                ui.add_space(7.0);
                if ui
                    .checkbox(&mut self.prefs.allow_unverified_game, s.chk_allow_unverified)
                    .changed()
                {
                    self.prefs.save();
                }
            },
        );
        if open_game_folder {
            let dir = self.game_dir_path();
            if let Err(e) = open::that(&dir) {
                self.set_error(format!("Failed to open {}: {}", dir.display(), e));
            }
        }

        ui.add_space(10.0);

        // Log preview box
        section_box(
            ui,
            s.sec_log,
            None,
            |_| {},
            |ui| {
                ui.horizontal(|ui| {
                    let mut switched = false;
                    switched |= ui
                        .selectable_value(&mut self.log_view, LogView::Opti, LOG_FILE_NAME)
                        .changed();
                    switched |= ui
                        .selectable_value(&mut self.log_view, LogView::Qol, QOL_LOG_FILE_NAME)
                        .changed();
                    switched |= ui
                        .selectable_value(
                            &mut self.log_view,
                            LogView::Loader,
                            LOADER_LOG_FILE_NAME,
                        )
                        .changed();
                    let crash_lbl = if self.crash_log_present {
                        "pr_opti_crash.log (!)"
                    } else {
                        CRASH_LOG_FILE_NAME
                    };
                    switched |= ui
                        .selectable_value(&mut self.log_view, LogView::Crash, crash_lbl)
                        .changed();
                    if switched {
                        let dir = self.game_dir_path();
                        self.refresh_log_preview(&dir);
                    }
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        if retro_button(
                            ui,
                            s.btn_copy_full_log,
                            Vec2::new(92.0, 22.0),
                            true,
                            false,
                        )
                        .clicked()
                        {
                            let to_copy = if self.log_full.is_empty() {
                                self.log_preview.clone()
                            } else {
                                self.log_full.clone()
                            };
                            ui.ctx().copy_text(to_copy);
                            self.status_banner =
                                Some((ACCENT_GREEN, s.copied_full_log.to_string()));
                        }
                        if retro_button(ui, s.btn_refresh, Vec2::new(62.0, 22.0), true, false)
                            .clicked()
                        {
                            let dir = self.game_dir_path();
                            self.refresh_log_preview(&dir);
                        }
                    });
                });
                if !self.log_source_note.is_empty() {
                    ui.add_space(3.0);
                    ui.label(
                        RichText::new(&self.log_source_note)
                            .monospace()
                            .size(11.0)
                            .color(TEXT_DIM),
                    );
                }
                ui.add_space(6.0);
                egui::Frame::NONE
                    .fill(BG_CODE)
                    .corner_radius(CornerRadius::ZERO)
                    .stroke(Stroke::new(1.0_f32, BORDER_DIM))
                    .inner_margin(egui::Margin::same(8))
                    .show(ui, |ui| {
                        ui.set_width(ui.available_width());
                        egui::ScrollArea::vertical()
                            .id_salt("log_scroll")
                            .max_height(200.0)
                            .show(ui, |ui| {
                                ui.add(
                                    egui::TextEdit::multiline(&mut self.log_preview.as_str())
                                        .font(egui::TextStyle::Monospace)
                                        .text_color(Color32::from_rgb(183, 198, 184))
                                        .frame(egui::Frame::NONE)
                                        .desired_width(f32::INFINITY),
                                );
                            });
                    });
            },
        );
    }

    fn draw_wine_helper_card(&mut self, ui: &mut egui::Ui) {
        let s = self.tr();
        section_box(
            ui,
            s.sec_wine,
            Some(s.sec_wine_sub),
            |_| {},
            |ui| {
                egui::Frame::NONE
                    .fill(BG_CODE)
                    .corner_radius(CornerRadius::ZERO)
                    .stroke(Stroke::new(1.0_f32, BORDER_DIM))
                    .inner_margin(egui::Margin::symmetric(9, 6))
                    .show(ui, |ui| {
                        ui.set_width(ui.available_width());
                        ui.horizontal(|ui| {
                            let snippet = "WINEDLLOVERRIDES=\"d3d9=n,b\" %command%";
                            ui.label(
                                RichText::new(snippet)
                                    .monospace()
                                    .size(12.0)
                                    .color(ACCENT_BLUE),
                            );
                            ui.with_layout(
                                egui::Layout::right_to_left(egui::Align::Center),
                                |ui| {
                                    if retro_button(
                                        ui,
                                        s.btn_copy,
                                        Vec2::new(50.0, 21.0),
                                        true,
                                        false,
                                    )
                                    .clicked()
                                    {
                                        ui.ctx().copy_text(snippet.to_string());
                                        self.status_banner = Some((
                                            ACCENT_GREEN,
                                            s.copied_wine_launch.to_string(),
                                        ));
                                    }
                                },
                            );
                        });
                    });

                ui.add_space(8.0);
                ui.horizontal(|ui| {
                    ui.spacing_mut().interact_size.y = 23.0;
                    ui.label(
                        RichText::new("WINEPREFIX ::")
                            .family(mono_semibold_family())
                            .size(11.0)
                            .color(ACCENT_GOLD),
                    );
                    let browse_w = measure_btn_w(ui, s.browse, 72.0);
                    let reserve = if self.discovered_prefixes.is_empty() {
                        browse_w + 16.0
                    } else {
                        browse_w + 108.0
                    };
                    let w = (ui.available_width() - reserve).max(160.0);
                    if ui
                        .add_sized(
                            [w, 23.0],
                            egui::TextEdit::singleline(&mut self.prefs.wine_prefix)
                                .font(egui::TextStyle::Monospace)
                                .margin(egui::Margin::symmetric(7, 4))
                                .hint_text(s.wine_hint),
                        )
                        .changed()
                    {
                        self.prefs.save();
                    }
                    if retro_button(ui, s.browse, Vec2::new(browse_w, 23.0), true, false).clicked()
                    {
                        if let Some(dir) = rfd::FileDialog::new()
                            .set_title(s.wine_hint)
                            .pick_folder()
                        {
                            self.prefs.wine_prefix = dir.to_string_lossy().into_owned();
                            self.prefs.save();
                        }
                    }
                    if !self.discovered_prefixes.is_empty() {
                        egui::ComboBox::from_id_salt("wine_pfx_combo")
                            .selected_text(s.detected)
                            .height(23.0)
                            .width(84.0)
                            .show_ui(ui, |ui| {
                                for p in self.discovered_prefixes.clone() {
                                    let label = p.to_string_lossy().into_owned();
                                    if ui
                                        .selectable_label(self.prefs.wine_prefix == label, &label)
                                        .clicked()
                                    {
                                        self.prefs.wine_prefix = label;
                                        self.prefs.save();
                                    }
                                }
                            });
                    }
                });

                let pfx_path = PathBuf::from(self.prefs.wine_prefix.trim());
                if !self.prefs.wine_prefix.trim().is_empty() {
                    let status = check_d3d9_override(&pfx_path);
                    ui.add_space(6.0);
                    ui.horizontal(|ui| match &status {
                        WineOverrideStatus::Configured => {
                            rect_tag(ui, s.wine_ok_tag, GREEN_BG, GREEN_BD, ACCENT_GREEN);
                        }
                        WineOverrideStatus::Missing => {
                            rect_tag(ui, s.wine_missing_tag, AMBER_BG, AMBER_BD, ACCENT_GOLD);
                            if gold_cta_button(
                                ui,
                                s.btn_add_wine_override,
                                Vec2::new(200.0, 23.0),
                                true,
                            )
                            .clicked()
                            {
                                match apply_d3d9_override(&pfx_path) {
                                    Ok(msg) => {
                                        self.push_log(msg.clone());
                                        self.active_error_banner = None;
                                        self.status_banner = Some((ACCENT_GREEN, msg));
                                    }
                                    Err(e) => {
                                        self.set_error(e);
                                    }
                                }
                            }
                        }
                        WineOverrideStatus::OtherValue(val) => {
                            rect_tag(
                                ui,
                                &format!("user.reg: d3d9=\"{}\"", val),
                                AMBER_BG,
                                AMBER_BD,
                                ACCENT_GOLD,
                            );
                            if gold_cta_button(
                                ui,
                                s.btn_set_native_builtin,
                                Vec2::new(146.0, 23.0),
                                true,
                            )
                            .clicked()
                            {
                                match apply_d3d9_override(&pfx_path) {
                                    Ok(msg) => {
                                        self.push_log(msg.clone());
                                        self.active_error_banner = None;
                                        self.status_banner = Some((ACCENT_GREEN, msg));
                                    }
                                    Err(e) => {
                                        self.set_error(e);
                                    }
                                }
                            }
                        }
                        WineOverrideStatus::UserRegNotFound => {
                            rect_tag(ui, s.wine_not_found_tag, RED_BG, RED_BD, ACCENT_RED);
                        }
                    });
                }
            },
        );
    }
}

// ===========================================================================
// Site-Native Tactical 2005 UI Primitives & Visual Helpers
// ===========================================================================

fn configure_visuals(ctx: &egui::Context) {
    configure_fonts(ctx);

    let mut style = (*ctx.global_style()).clone();
    style.spacing.item_spacing = Vec2::new(7.0, 5.0);
    style.spacing.button_padding = Vec2::new(9.0, 4.0);
    style.spacing.interact_size.y = 22.0;

    // Classic dark-olive solid scrollbar
    style.spacing.scroll = egui::style::ScrollStyle::solid();
    style.spacing.scroll.bar_width = SCROLL_BAR_W;
    style.spacing.scroll.bar_inner_margin = SCROLL_INNER_MARGIN;
    style.spacing.scroll.bar_outer_margin = 0.0;
    style.spacing.scroll.foreground_color = false;

    // Crisp integer typography scale
    style
        .text_styles
        .insert(egui::TextStyle::Body, egui::FontId::proportional(12.0));
    style
        .text_styles
        .insert(egui::TextStyle::Button, egui::FontId::proportional(12.0));
    style
        .text_styles
        .insert(egui::TextStyle::Monospace, egui::FontId::monospace(11.0));
    style
        .text_styles
        .insert(egui::TextStyle::Small, egui::FontId::proportional(10.0));
    style.text_styles.insert(
        egui::TextStyle::Heading,
        egui::FontId::new(15.0, semibold_family()),
    );

    let mut visuals = egui::Visuals::dark();
    visuals.text_options.font_hinting = true;
    visuals.text_options.subpixel_binning = false;
    visuals.text_options.color_transfer_function =
        egui::epaint::FontColorTransferFunction::Off;
    visuals.slider_trailing_fill = true;

    visuals.window_corner_radius = CornerRadius::ZERO;
    visuals.menu_corner_radius = CornerRadius::ZERO;
    visuals.widgets.noninteractive.corner_radius = CornerRadius::ZERO;
    visuals.widgets.inactive.corner_radius = CornerRadius::ZERO;
    visuals.widgets.hovered.corner_radius = CornerRadius::ZERO;
    visuals.widgets.active.corner_radius = CornerRadius::ZERO;
    visuals.widgets.open.corner_radius = CornerRadius::ZERO;

    visuals.panel_fill = BG_CANVAS;
    visuals.window_fill = BG_SUBCARD;
    visuals.window_stroke = Stroke::new(1.0_f32, BORDER_STRONG);
    visuals.override_text_color = Some(TEXT_SECONDARY);

    visuals.widgets.noninteractive.bg_fill = BG_CARD;
    visuals.widgets.noninteractive.bg_stroke = Stroke::new(1.0_f32, BORDER_SUBTLE);
    visuals.widgets.noninteractive.fg_stroke = Stroke::new(1.0_f32, TEXT_SECONDARY);

    visuals.widgets.inactive.bg_fill = Color32::from_rgb(45, 53, 46);
    visuals.widgets.inactive.weak_bg_fill = Color32::from_rgb(35, 42, 36);
    visuals.widgets.inactive.bg_stroke = Stroke::new(1.0_f32, Color32::from_rgb(66, 76, 67));
    visuals.widgets.inactive.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);

    visuals.widgets.hovered.bg_fill = Color32::from_rgb(59, 70, 60);
    visuals.widgets.hovered.weak_bg_fill = Color32::from_rgb(47, 56, 48);
    visuals.widgets.hovered.bg_stroke = Stroke::new(1.0_f32, Color32::from_rgb(94, 107, 96));
    visuals.widgets.hovered.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);

    visuals.widgets.active.bg_fill = Color32::from_rgb(72, 85, 73);
    visuals.widgets.active.bg_stroke = Stroke::new(1.0_f32, ACCENT_GOLD);
    visuals.widgets.active.fg_stroke = Stroke::new(1.0_f32, ACCENT_GOLD);

    visuals.widgets.open.bg_fill = Color32::from_rgb(42, 50, 43);
    visuals.widgets.open.bg_stroke = Stroke::new(1.0_f32, ACCENT_GOLD_BAR);
    visuals.widgets.open.fg_stroke = Stroke::new(1.0_f32, TEXT_PRIMARY);

    visuals.extreme_bg_color = BG_INSET;
    visuals.faint_bg_color = BG_ROW_ALT;
    visuals.selection.bg_fill = Color32::from_rgb(92, 74, 30);
    visuals.selection.stroke = Stroke::new(1.0_f32, ACCENT_GOLD);
    visuals.hyperlink_color = ACCENT_GOLD;

    style.visuals = visuals;
    ctx.set_global_style(style);
}

/// Tactile 3-way hardware selector `[ EN | PT | RU ]` matching `.lang-switch` in Option 1 HTML.
fn lang_switch(ui: &mut egui::Ui, current: &mut Language) -> bool {
    let cell_w = 29.0;
    let total_w = cell_w * 3.0;
    let total_h = 24.0;
    let (rect, _) = ui.allocate_exact_size(Vec2::new(total_w, total_h), egui::Sense::hover());
    let mut changed = false;

    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        p.rect_filled(rect, CornerRadius::ZERO, BG_INSET);

        let font_id = egui::FontId::new(11.0, mono_semibold_family());
        for (idx, lang) in Language::ALL.iter().enumerate() {
            let x0 = (rect.left() + idx as f32 * cell_w).round();
            let x1 = if idx == 2 {
                rect.right()
            } else {
                (x0 + cell_w).round()
            };
            let cell = egui::Rect::from_min_max(
                egui::pos2(x0, rect.top()),
                egui::pos2(x1, rect.bottom()),
            );
            let id = ui.scope_id().with(("lang_btn", idx));
            let resp = ui
                .interact(cell, id, egui::Sense::click())
                .on_hover_text(lang.native_name());
            if resp.clicked() && *current != *lang {
                *current = *lang;
                changed = true;
            }
            let active = *current == *lang;
            let inner = egui::Rect::from_min_max(
                egui::pos2(cell.left() + if idx == 0 { 1.0 } else { 0.0 }, cell.top() + 1.0),
                egui::pos2(cell.right() - if idx == 2 { 1.0 } else { 0.0 }, cell.bottom() - 1.0),
            );
            if active {
                p.rect_filled(inner, CornerRadius::ZERO, Color32::from_rgb(40, 48, 40));
                // 2px gold top bar matching active folder tabs & HTML .lang-btn.active
                p.rect_filled(
                    egui::Rect::from_min_max(
                        egui::pos2(inner.left(), inner.top()),
                        egui::pos2(inner.right(), inner.top() + 2.0),
                    ),
                    CornerRadius::ZERO,
                    ACCENT_GOLD,
                );
            } else if resp.hovered() {
                p.rect_filled(inner, CornerRadius::ZERO, Color32::from_rgb(31, 37, 32));
            }
            if idx > 0 {
                p.line_segment(
                    [
                        egui::pos2(x0 + 0.5, rect.top() + 1.0),
                        egui::pos2(x0 + 0.5, rect.bottom() - 1.0),
                    ],
                    Stroke::new(1.0_f32, Color32::from_rgb(43, 51, 44)),
                );
            }
            let fg = if active {
                ACCENT_GOLD
            } else if resp.hovered() {
                TEXT_PRIMARY
            } else {
                TEXT_MUTED
            };
            let galley = ui
                .ctx()
                .fonts_mut(|f| f.layout_no_wrap(lang.code().to_string(), font_id.clone(), fg));
            let y_off = if active { 0.5 } else { 0.0 };
            p.galley(
                egui::pos2(
                    (cell.center().x - galley.size().x * 0.5).round(),
                    (cell.center().y - galley.size().y * 0.5 + y_off).round(),
                ),
                galley,
                fg,
            );
        }

        p.rect_stroke(
            rect,
            CornerRadius::ZERO,
            Stroke::new(1.0_f32, Color32::from_rgb(52, 61, 53)),
            StrokeKind::Inside,
        );
    }

    changed
}

fn paint_banner_status_box(
    ui: &mut egui::Ui,
    s: &Strings,
    target_val: &str,
    target_col: Color32,
    rel_val: &str,
    rel_col: Color32,
) {
    let mono = egui::FontId::monospace(11.0);
    let mono_b = egui::FontId::new(11.0, mono_semibold_family());
    let (g_t_lbl, g_t_val, g_r_lbl, g_r_val) = ui.ctx().fonts_mut(|f| {
        (
            f.layout_no_wrap(s.target_lbl.to_string(), mono.clone(), TEXT_MUTED),
            f.layout_no_wrap(target_val.to_string(), mono_b.clone(), target_col),
            f.layout_no_wrap(s.release_lbl.to_string(), mono.clone(), TEXT_MUTED),
            f.layout_no_wrap(rel_val.to_string(), mono_b, rel_col),
        )
    });

    let line1_w = g_t_lbl.size().x + g_t_val.size().x;
    let line2_w = g_r_lbl.size().x + g_r_val.size().x;
    let line_h = g_t_lbl.size().y.max(g_r_lbl.size().y).ceil();
    let pad_x = 9.0;
    let pad_y = 5.0;
    let gap_y = 2.0;
    let desired = Vec2::new(
        (line1_w.max(line2_w) + pad_x * 2.0).ceil(),
        (line_h * 2.0 + gap_y + pad_y * 2.0).ceil(),
    );

    let (rect, _) = ui.allocate_exact_size(desired, egui::Sense::hover());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        p.rect(
            rect,
            CornerRadius::ZERO,
            BG_INSET,
            Stroke::new(1.0_f32, Color32::from_rgb(52, 61, 53)),
            StrokeKind::Inside,
        );
        let y1 = (rect.top() + pad_y).round();
        let x1 = (rect.right() - pad_x - line1_w).round();
        let w_tl = g_t_lbl.size().x;
        p.galley(egui::pos2(x1, y1), g_t_lbl, TEXT_MUTED);
        p.galley(egui::pos2((x1 + w_tl).round(), y1), g_t_val, target_col);

        let y2 = (y1 + line_h + gap_y).round();
        let x2 = (rect.right() - pad_x - line2_w).round();
        let w_rl = g_r_lbl.size().x;
        p.galley(egui::pos2(x2, y2), g_r_lbl, TEXT_MUTED);
        p.galley(egui::pos2((x2 + w_rl).round(), y2), g_r_val, rel_col);
    }
}

fn paint_vgrad(painter: &egui::Painter, rect: egui::Rect, top: Color32, bottom: Color32) {
    let mut mesh = egui::epaint::Mesh::default();
    let base = mesh.vertices.len() as u32;
    let uv = egui::epaint::WHITE_UV;
    mesh.vertices.push(egui::epaint::Vertex {
        pos: rect.left_top(),
        uv,
        color: top,
    });
    mesh.vertices.push(egui::epaint::Vertex {
        pos: rect.right_top(),
        uv,
        color: top,
    });
    mesh.vertices.push(egui::epaint::Vertex {
        pos: rect.right_bottom(),
        uv,
        color: bottom,
    });
    mesh.vertices.push(egui::epaint::Vertex {
        pos: rect.left_bottom(),
        uv,
        color: bottom,
    });
    mesh.indices
        .extend_from_slice(&[base, base + 1, base + 2, base, base + 2, base + 3]);
    painter.add(egui::Shape::mesh(mesh));
}

fn paint_bevel(painter: &egui::Painter, rect: egui::Rect, hi: Color32, lo: Color32) {
    let r = rect.shrink(0.5);
    painter.line_segment([r.left_top(), r.right_top()], Stroke::new(1.0_f32, hi));
    painter.line_segment([r.left_top(), r.left_bottom()], Stroke::new(1.0_f32, hi));
    painter.line_segment([r.right_top(), r.right_bottom()], Stroke::new(1.0_f32, lo));
    painter.line_segment([r.left_bottom(), r.right_bottom()], Stroke::new(1.0_f32, lo));
}

fn paint_scanlines(painter: &egui::Painter, rect: egui::Rect) {
    let line_col = Color32::from_rgb(21, 25, 22);
    let mut y = rect.top().floor();
    let bottom = rect.bottom();
    while y < bottom {
        painter.rect_filled(
            egui::Rect::from_min_max(
                egui::pos2(rect.left(), y),
                egui::pos2(rect.right(), y + 1.0),
            ),
            CornerRadius::ZERO,
            line_col,
        );
        y += 3.0;
    }
}

fn paint_dotted_rule(painter: &egui::Painter, left: f32, right: f32, y: f32, color: Color32) {
    let mut x = left;
    while x < right {
        let x2 = (x + 2.0).min(right);
        painter.line_segment(
            [egui::pos2(x, y), egui::pos2(x2, y)],
            Stroke::new(1.0_f32, color),
        );
        x += 4.0;
    }
}

fn measure_btn_w(ui: &egui::Ui, label: &str, min_w: f32) -> f32 {
    let font_id = egui::FontId::new(12.0, egui::FontFamily::Proportional);
    let w = ui
        .ctx()
        .fonts_mut(|f| f.layout_no_wrap(label.to_string(), font_id, TEXT_PRIMARY).size().x);
    (w + 18.0).max(min_w).ceil()
}

fn button_pad_y(min_h: f32) -> f32 {
    if min_h <= 20.5 {
        4.0
    } else if min_h <= 22.5 {
        6.0
    } else {
        8.0
    }
}

fn gold_cta_button(
    ui: &mut egui::Ui,
    label: &str,
    min_size: Vec2,
    enabled: bool,
) -> egui::Response {
    let font_id = egui::FontId::new(12.0, semibold_family());
    let text_col = if enabled { GOLD_BTN_TEXT } else { TEXT_DIM };
    let galley = ui
        .ctx()
        .fonts_mut(|f| f.layout_no_wrap(label.to_string(), font_id, text_col));
    let pad_y = button_pad_y(min_size.y);
    let desired = Vec2::new(
        (galley.size().x + 18.0).max(min_size.x).ceil(),
        (galley.size().y + pad_y).max(min_size.y).ceil(),
    );
    let sense = if enabled {
        egui::Sense::click()
    } else {
        egui::Sense::hover()
    };
    let (rect, response) = ui.allocate_exact_size(desired, sense);
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        if !enabled {
            p.rect_filled(rect, CornerRadius::ZERO, Color32::from_rgb(31, 36, 32));
            p.rect_stroke(
                rect,
                CornerRadius::ZERO,
                Stroke::new(1.0_f32, BORDER_DIM),
                StrokeKind::Inside,
            );
        } else {
            let hovered = response.hovered();
            let active = response.is_pointer_button_down_on();
            let (top, bot) = if hovered {
                (Color32::from_rgb(245, 206, 116), Color32::from_rgb(194, 145, 48))
            } else {
                (ACCENT_GOLD_TOP, ACCENT_GOLD_BOT)
            };
            paint_vgrad(p, rect, top, bot);
            if active {
                paint_bevel(p, rect, ACCENT_GOLD_LO, ACCENT_GOLD_HI);
            } else {
                paint_bevel(p, rect, ACCENT_GOLD_HI, ACCENT_GOLD_LO);
            }
        }
        let text_pos = egui::pos2(
            (rect.center().x - galley.size().x * 0.5).round(),
            (rect.center().y - galley.size().y * 0.5).round(),
        );
        p.galley(text_pos, galley, text_col);
    }
    response
}

fn retro_button(
    ui: &mut egui::Ui,
    label: &str,
    min_size: Vec2,
    enabled: bool,
    danger: bool,
) -> egui::Response {
    let font_id = egui::FontId::new(12.0, egui::FontFamily::Proportional);
    let text_col = if !enabled {
        TEXT_DIM
    } else if danger {
        Color32::from_rgb(240, 161, 156)
    } else {
        TEXT_PRIMARY
    };
    let galley = ui
        .ctx()
        .fonts_mut(|f| f.layout_no_wrap(label.to_string(), font_id, text_col));
    let pad_y = button_pad_y(min_size.y);
    let desired = Vec2::new(
        (galley.size().x + 16.0).max(min_size.x).ceil(),
        (galley.size().y + pad_y).max(min_size.y).ceil(),
    );
    let sense = if enabled {
        egui::Sense::click()
    } else {
        egui::Sense::hover()
    };
    let (rect, response) = ui.allocate_exact_size(desired, sense);
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        if !enabled {
            p.rect_filled(rect, CornerRadius::ZERO, Color32::from_rgb(28, 33, 29));
            p.rect_stroke(
                rect,
                CornerRadius::ZERO,
                Stroke::new(1.0_f32, BORDER_DIM),
                StrokeKind::Inside,
            );
        } else {
            let hovered = response.hovered();
            let active = response.is_pointer_button_down_on();
            let (top, bot) = if danger && hovered {
                (Color32::from_rgb(71, 37, 37), Color32::from_rgb(52, 27, 27))
            } else if hovered {
                (Color32::from_rgb(54, 63, 55), Color32::from_rgb(41, 48, 42))
            } else {
                (Color32::from_rgb(45, 52, 46), Color32::from_rgb(34, 39, 35))
            };
            paint_vgrad(p, rect, top, bot);
            let hi = if hovered {
                Color32::from_rgb(94, 107, 96)
            } else {
                Color32::from_rgb(77, 88, 78)
            };
            if active {
                paint_bevel(p, rect, BEVEL_LO, hi);
            } else {
                paint_bevel(p, rect, hi, BEVEL_LO);
            }
        }
        let text_pos = egui::pos2(
            (rect.center().x - galley.size().x * 0.5).round(),
            (rect.center().y - galley.size().y * 0.5).round(),
        );
        p.galley(text_pos, galley, text_col);
    }
    response
}

/// Attached 2005 folder tab. Returns `Some(rect)` if this tab is active so caller leaves bottom border open under it.
fn nav_tab_button(
    ui: &mut egui::Ui,
    current: &mut Tab,
    target: Tab,
    label: &str,
    badge_color: Option<Color32>,
) -> Option<egui::Rect> {
    let selected = *current == target;
    let text_color = if selected { ACCENT_GOLD } else { TEXT_MUTED };
    let font_id = egui::FontId::new(12.0, semibold_family());
    let galley = ui
        .ctx()
        .fonts_mut(|f| f.layout_no_wrap(label.to_string(), font_id, text_color));
    let dot_extra = if badge_color.is_some() { 12.0 } else { 0.0 };
    let desired = Vec2::new((galley.size().x + 22.0 + dot_extra).ceil(), 27.0);
    let (rect, response) = ui.allocate_exact_size(desired, egui::Sense::click());
    if response.clicked() {
        *current = target;
    }
    let now_selected = *current == target;
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        let bg = if now_selected {
            BG_CANVAS
        } else if response.hovered() {
            Color32::from_rgb(33, 39, 34)
        } else {
            Color32::from_rgb(25, 30, 26)
        };
        p.rect_filled(rect, CornerRadius::ZERO, bg);
        let r = rect.shrink(0.5);
        if now_selected {
            p.rect_filled(
                egui::Rect::from_min_max(
                    rect.left_top(),
                    egui::pos2(rect.right(), rect.top() + 2.0),
                ),
                CornerRadius::ZERO,
                ACCENT_GOLD,
            );
            p.line_segment(
                [r.left_top(), r.left_bottom()],
                Stroke::new(1.0_f32, BORDER_STRONG),
            );
            p.line_segment(
                [r.right_top(), r.right_bottom()],
                Stroke::new(1.0_f32, Color32::from_rgb(58, 67, 59)),
            );
        } else {
            p.line_segment(
                [r.left_top(), r.right_top()],
                Stroke::new(1.0_f32, BORDER_SUBTLE),
            );
            p.line_segment(
                [r.left_top(), r.left_bottom()],
                Stroke::new(1.0_f32, BORDER_SUBTLE),
            );
            p.line_segment(
                [r.right_top(), r.right_bottom()],
                Stroke::new(1.0_f32, BORDER_SUBTLE),
            );
        }

        let fg = if now_selected {
            ACCENT_GOLD
        } else if response.hovered() {
            TEXT_PRIMARY
        } else {
            TEXT_MUTED
        };
        let y_off = if now_selected { 0.5 } else { 0.0 };
        let text_pos = egui::pos2(
            (rect.left() + 11.0).round(),
            (rect.center().y - galley.size().y * 0.5 + y_off).round(),
        );
        p.galley(text_pos, galley, fg);

        if let Some(dot_col) = badge_color {
            let dot_rect = egui::Rect::from_center_size(
                egui::pos2(
                    (rect.right() - 10.0).round(),
                    (rect.center().y + y_off).round(),
                ),
                Vec2::splat(6.0),
            );
            p.rect_filled(dot_rect, CornerRadius::ZERO, dot_col);
        }
    }
    if now_selected {
        Some(rect)
    } else {
        None
    }
}

fn full_width_card(
    ui: &mut egui::Ui,
    bg: Color32,
    border: Color32,
    add_body: impl FnOnce(&mut egui::Ui),
) {
    egui::Frame::NONE
        .fill(bg)
        .corner_radius(CornerRadius::ZERO)
        .stroke(Stroke::new(1.0_f32, border))
        .inner_margin(egui::Margin::symmetric(11, 8))
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            add_body(ui);
        });
}

fn section_box(
    ui: &mut egui::Ui,
    title: &str,
    subtitle: Option<&str>,
    add_header_action: impl FnOnce(&mut egui::Ui),
    add_body: impl FnOnce(&mut egui::Ui),
) {
    section_box_with_footer(ui, title, subtitle, add_header_action, add_body, false, |_| {});
}

fn section_box_with_footer(
    ui: &mut egui::Ui,
    title: &str,
    subtitle: Option<&str>,
    add_header_action: impl FnOnce(&mut egui::Ui),
    add_body: impl FnOnce(&mut egui::Ui),
    show_footer: bool,
    add_footer: impl FnOnce(&mut egui::Ui),
) {
    let saved_spacing_y = ui.spacing().item_spacing.y;
    let outer = egui::Frame::NONE
        .fill(BG_CARD)
        .corner_radius(CornerRadius::ZERO)
        .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
        .inner_margin(egui::Margin::ZERO)
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            // Zero vertical spacing between header bar, body frame, and footer bar so body
            // top/bottom margins are pixel-identically balanced (no phantom +5px top margin!).
            ui.spacing_mut().item_spacing.y = 0.0;

            let bg_shape = ui.painter().add(egui::Shape::Noop);
            let head_resp = egui::Frame::NONE
                .inner_margin(egui::Margin::symmetric(10, 4))
                .show(ui, |ui| {
                    ui.set_width(ui.available_width());
                    ui.spacing_mut().interact_size.y = 20.0;
                    ui.horizontal(|ui| {
                        // Paint :: TITLE centered directly inside the 20px row height (exact pixel centering!)
                        let title_text = format!(":: {}", title.to_uppercase());
                        let font_id = egui::FontId::new(11.0, semibold_family());
                        let galley = ui
                            .ctx()
                            .fonts_mut(|f| f.layout_no_wrap(title_text, font_id, ACCENT_GOLD));
                        let (t_rect, _) = ui.allocate_exact_size(
                            Vec2::new(galley.size().x.ceil(), 20.0),
                            egui::Sense::hover(),
                        );
                        if ui.is_rect_visible(t_rect) {
                            ui.painter().galley(
                                egui::pos2(
                                    t_rect.left().round(),
                                    (t_rect.center().y - galley.size().y * 0.5).round(),
                                ),
                                galley,
                                ACCENT_GOLD,
                            );
                        }

                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            add_header_action(ui);
                            if let Some(sub) = subtitle {
                                let sub_font = egui::FontId::proportional(11.0);
                                let avail_sub = ui.available_width().max(40.0);
                                let sub_galley = ui.ctx().fonts_mut(|f| {
                                    let mut job = egui::text::LayoutJob::simple_singleline(
                                        sub.to_string(),
                                        sub_font,
                                        TEXT_MUTED,
                                    );
                                    job.wrap.max_width = avail_sub;
                                    job.wrap.max_rows = 1;
                                    job.wrap.break_anywhere = true;
                                    f.layout_job(job)
                                });
                                let (s_rect, _) = ui.allocate_exact_size(
                                    Vec2::new(sub_galley.size().x.ceil(), 20.0),
                                    egui::Sense::hover(),
                                );
                                if ui.is_rect_visible(s_rect) {
                                    ui.painter().galley(
                                        egui::pos2(
                                            s_rect.left().round(),
                                            (s_rect.center().y - sub_galley.size().y * 0.5).round(),
                                        ),
                                        sub_galley,
                                        TEXT_MUTED,
                                    );
                                }
                            }
                        });
                    });
                });
            let hr = head_resp.response.rect;
            let mut mesh = egui::epaint::Mesh::default();
            let uv = egui::epaint::WHITE_UV;
            mesh.vertices.push(egui::epaint::Vertex {
                pos: hr.left_top(),
                uv,
                color: BG_BOX_HEAD_TOP,
            });
            mesh.vertices.push(egui::epaint::Vertex {
                pos: hr.right_top(),
                uv,
                color: BG_BOX_HEAD_TOP,
            });
            mesh.vertices.push(egui::epaint::Vertex {
                pos: hr.right_bottom(),
                uv,
                color: BG_BOX_HEAD_BOT,
            });
            mesh.vertices.push(egui::epaint::Vertex {
                pos: hr.left_bottom(),
                uv,
                color: BG_BOX_HEAD_BOT,
            });
            mesh.indices.extend_from_slice(&[0, 1, 2, 0, 2, 3]);
            ui.painter().set(bg_shape, egui::Shape::mesh(mesh));
            ui.painter().line_segment(
                [
                    egui::pos2(hr.left(), hr.bottom() - 0.5),
                    egui::pos2(hr.right(), hr.bottom() - 0.5),
                ],
                Stroke::new(1.0_f32, BORDER_SUBTLE),
            );

            // Body frame: exact 10px top & 10px bottom symmetric padding
            egui::Frame::NONE
                .inner_margin(egui::Margin::symmetric(12, 10))
                .show(ui, |ui| {
                    ui.spacing_mut().item_spacing.y = saved_spacing_y;
                    ui.set_width(ui.available_width());
                    add_body(ui);
                });

            // Optional shaded footer bar (matches .bulk-bar in option1_tactical_2005.html)
            if show_footer {
                let foot_resp = egui::Frame::NONE
                    .fill(BG_BULK_BAR)
                    .inner_margin(egui::Margin::symmetric(12, 9))
                    .show(ui, |ui| {
                        ui.spacing_mut().item_spacing.y = saved_spacing_y;
                        ui.set_width(ui.available_width());
                        add_footer(ui);
                    });
                let fr = foot_resp.response.rect;
                ui.painter().line_segment(
                    [
                        egui::pos2(fr.left(), fr.top() + 0.5),
                        egui::pos2(fr.right(), fr.top() + 0.5),
                    ],
                    Stroke::new(1.0_f32, BORDER_SUBTLE),
                );
            }
        });
    let r = outer.response.rect.expand(0.5);
    ui.painter().rect_stroke(
        r,
        CornerRadius::ZERO,
        Stroke::new(1.0_f32, BG_OUTER),
        StrokeKind::Outside,
    );
}

fn subtle_divider(ui: &mut egui::Ui) {
    let rect = ui.available_rect_before_wrap();
    let y = rect.top() + 0.5;
    ui.painter().line_segment(
        [egui::pos2(rect.left(), y), egui::pos2(rect.right(), y)],
        Stroke::new(1.0_f32, BORDER_SUBTLE),
    );
    ui.allocate_space(Vec2::new(ui.available_width(), 1.0));
}

fn row_spacer(ui: &mut egui::Ui) {
    ui.add_space(5.0);
    let rect = ui.available_rect_before_wrap();
    let y = rect.top() + 0.5;
    paint_dotted_rule(
        ui.painter(),
        rect.left(),
        rect.right(),
        y,
        Color32::from_rgb(44, 52, 45),
    );
    ui.allocate_space(Vec2::new(ui.available_width(), 1.0));
    ui.add_space(5.0);
}

fn rect_tag(
    ui: &mut egui::Ui,
    text: &str,
    bg: Color32,
    border: Color32,
    fg: Color32,
) -> egui::Response {
    let font_id = egui::FontId::new(11.0, mono_semibold_family());
    let galley = ui
        .ctx()
        .fonts_mut(|f| f.layout_no_wrap(text.to_string(), font_id, fg));
    let desired = Vec2::new(
        (galley.size().x + 12.0).ceil(),
        (galley.size().y + 5.0).ceil(),
    );
    let (rect, resp) = ui.allocate_exact_size(desired, egui::Sense::hover());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        p.rect(
            rect,
            CornerRadius::ZERO,
            bg,
            Stroke::new(1.0_f32, border),
            StrokeKind::Inside,
        );
        let text_pos = egui::pos2(
            (rect.left() + 6.0).round(),
            (rect.center().y - galley.size().y * 0.5).round(),
        );
        p.galley(text_pos, galley, fg);
    }
    resp
}

fn ini_key_chip(ui: &mut egui::Ui, key: &str) {
    let font_id = egui::FontId::monospace(11.0);
    let galley = ui
        .ctx()
        .fonts_mut(|f| f.layout_no_wrap(key.to_string(), font_id, FILE_SAGE));
    let desired = Vec2::new(
        (galley.size().x + 10.0).ceil(),
        (galley.size().y + 3.0).ceil(),
    );
    let (rect, _) = ui.allocate_exact_size(desired, egui::Sense::hover());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        p.rect(
            rect,
            CornerRadius::ZERO,
            BG_INSET,
            Stroke::new(1.0_f32, Color32::from_rgb(44, 53, 45)),
            StrokeKind::Inside,
        );
        let text_pos = egui::pos2(
            (rect.left() + 5.0).round(),
            (rect.center().y - galley.size().y * 0.5).round(),
        );
        p.galley(text_pos, galley, FILE_SAGE);
    }
}

fn callout_banner(ui: &mut egui::Ui, bg: Color32, border: Color32, fg: Color32, text: &str) {
    egui::Frame::NONE
        .fill(bg)
        .corner_radius(CornerRadius::ZERO)
        .stroke(Stroke::new(1.0_f32, border))
        .inner_margin(egui::Margin::symmetric(10, 6))
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.add(egui::Label::new(RichText::new(text).size(12.0).color(fg)).wrap());
        });
}

fn format_comp_status(
    s: &Strings,
    h: &ComponentHealth,
) -> (String, Color32, Color32, Color32, &'static str, bool, bool) {
    match h {
        ComponentHealth::NotInstalled => (
            s.st_not_installed.to_string(),
            BG_INSET,
            BORDER_SUBTLE,
            TEXT_MUTED,
            s.btn_install,
            false,
            true,
        ),
        ComponentHealth::UpToDate { version } => (
            format!("{} · v{}", s.st_up_to_date, version),
            GREEN_BG,
            GREEN_BD,
            ACCENT_GREEN,
            s.btn_reinstall,
            true,
            false,
        ),
        ComponentHealth::UpdateAvailable {
            installed,
            available,
        } => {
            if compare_versions(available, installed) == std::cmp::Ordering::Less {
                (
                    format!("{} · v{} -> v{}", s.st_switch, installed, available),
                    AMBER_BG,
                    AMBER_BD,
                    ACCENT_GOLD,
                    s.btn_switch,
                    true,
                    true,
                )
            } else {
                let text = if installed == available {
                    format!("{} · v{} ({})", s.st_update, installed, s.st_new_build)
                } else {
                    format!("{} · v{} -> v{}", s.st_update, installed, available)
                };
                (text, BLUE_BG, BLUE_BD, ACCENT_BLUE, s.btn_update, true, true)
            }
        }
        ComponentHealth::ModifiedExternally { version, details } => (
            format!("{} · v{} ({})", s.st_modified, version, details),
            AMBER_BG,
            AMBER_BD,
            ACCENT_GOLD,
            s.btn_repair,
            true,
            true,
        ),
        ComponentHealth::Unmanaged { .. } => (
            s.st_manual_install.to_string(),
            AMBER_BG,
            AMBER_BD,
            ACCENT_GOLD,
            s.btn_adopt,
            true,
            true,
        ),
    }
}

fn two_column_row(
    ui: &mut egui::Ui,
    right_w: f32,
    gap: f32,
    add_left: impl FnOnce(&mut egui::Ui),
    add_right: impl FnOnce(&mut egui::Ui),
) {
    let avail_w = ui.available_width();
    let left_w = (avail_w - right_w - gap).max(160.0);
    let start_pos = ui.cursor().min;

    let mut left_ui = ui.new_child(
        egui::UiBuilder::new()
            .max_rect(egui::Rect::from_min_max(
                start_pos,
                egui::pos2(
                    start_pos.x + left_w,
                    ui.max_rect().bottom().max(start_pos.y + 2000.0),
                ),
            ))
            .layout(egui::Layout::top_down(egui::Align::LEFT)),
    );
    left_ui.set_width(left_w);
    add_left(&mut left_ui);
    let left_h = left_ui.min_rect().height();

    let row_h = left_h.max(24.0);
    let right_rect = egui::Rect::from_min_size(
        egui::pos2(start_pos.x + left_w + gap, start_pos.y),
        Vec2::new(right_w, row_h),
    );
    let mut right_ui = ui.new_child(
        egui::UiBuilder::new()
            .max_rect(right_rect)
            .layout(egui::Layout::right_to_left(egui::Align::Center)),
    );
    add_right(&mut right_ui);
    let final_h = left_h.max(right_ui.min_rect().height());
    ui.advance_cursor_after_rect(egui::Rect::from_min_size(
        start_pos,
        Vec2::new(avail_w, final_h),
    ));
}

#[allow(clippy::too_many_arguments)]
fn component_row(
    ui: &mut egui::Ui,
    row_alt: bool,
    buttons_w: f32,
    pri_w: f32,
    sec_w: f32,
    title: &str,
    dll_name: &str,
    desc: &str,
    status_text: &str,
    status_bg: Color32,
    status_bd: Color32,
    status_fg: Color32,
    primary_label: &str,
    primary_emphasized: bool,
    primary_enabled: bool,
    secondary_label: &str,
    secondary_enabled: bool,
    out_primary: &mut bool,
    out_secondary: &mut bool,
) {
    let fill = if row_alt { BG_ROW_ALT } else { BG_CARD };
    egui::Frame::NONE
        .fill(fill)
        .corner_radius(CornerRadius::ZERO)
        .stroke(Stroke::new(1.0_f32, BORDER_DIM))
        .inner_margin(egui::Margin::symmetric(11, 9))
        .show(ui, |ui| {
            ui.set_width(ui.available_width());

            two_column_row(
                ui,
                buttons_w,
                14.0,
                |ui| {
                    ui.scope(|ui| {
                        ui.spacing_mut().interact_size.y = 0.0;
                        ui.horizontal_wrapped(|ui| {
                            ui.label(
                                RichText::new(title)
                                    .size(13.0)
                                    .family(semibold_family())
                                    .color(TEXT_PRIMARY),
                            );
                            ui.label(
                                RichText::new(format!("({})", dll_name))
                                    .monospace()
                                    .size(11.0)
                                    .color(FILE_SAGE),
                            );
                            rect_tag(ui, status_text, status_bg, status_bd, status_fg);
                        });
                    });
                    ui.add_space(3.0);
                    ui.add(
                        egui::Label::new(RichText::new(desc).size(12.0).color(TEXT_MUTED)).wrap(),
                    );
                },
                |ui| {
                    if retro_button(
                        ui,
                        secondary_label,
                        Vec2::new(sec_w, 25.0),
                        secondary_enabled,
                        true,
                    )
                    .clicked()
                    {
                        *out_secondary = true;
                    }
                    if primary_emphasized && primary_enabled {
                        if gold_cta_button(ui, primary_label, Vec2::new(pri_w, 25.0), true)
                            .clicked()
                        {
                            *out_primary = true;
                        }
                    } else if retro_button(
                        ui,
                        primary_label,
                        Vec2::new(pri_w, 25.0),
                        primary_enabled,
                        false,
                    )
                    .clicked()
                    {
                        *out_primary = true;
                    }
                },
            );
        });
}

/// Option 1 tactile `[ ON | OFF ]` hardware rocker switch
fn toggle_switch(ui: &mut egui::Ui, on: &mut bool) -> egui::Response {
    let desired_size = Vec2::new(72.0, 22.0);
    let (rect, mut response) = ui.allocate_exact_size(desired_size, egui::Sense::click());
    if response.clicked() {
        *on = !*on;
        response.mark_changed();
    }
    response.widget_info(|| {
        egui::WidgetInfo::selected(egui::Role::CheckBox, ui.is_enabled(), *on, "")
    });
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        let enabled = ui.is_enabled();
        let border_col = if !enabled {
            BORDER_DIM
        } else if response.hovered() {
            Color32::from_rgb(94, 108, 96)
        } else {
            Color32::from_rgb(60, 70, 61)
        };
        p.rect_filled(rect, CornerRadius::ZERO, Color32::from_rgb(17, 20, 18));

        let mid_x = rect.center().x.round();
        let left_half = egui::Rect::from_min_max(
            egui::pos2(rect.left() + 1.0, rect.top() + 1.0),
            egui::pos2(mid_x, rect.bottom() - 1.0),
        );
        let right_half = egui::Rect::from_min_max(
            egui::pos2(mid_x, rect.top() + 1.0),
            egui::pos2(rect.right() - 1.0, rect.bottom() - 1.0),
        );

        let (on_bg, on_fg, off_bg, off_fg, div_col) = if !enabled {
            (
                if *on {
                    Color32::from_rgb(26, 36, 28)
                } else {
                    Color32::TRANSPARENT
                },
                TEXT_DIM,
                if !*on {
                    Color32::from_rgb(33, 29, 27)
                } else {
                    Color32::TRANSPARENT
                },
                TEXT_DIM,
                BORDER_DIM,
            )
        } else if *on {
            (
                Color32::from_rgb(33, 69, 40),
                ACCENT_GREEN,
                Color32::TRANSPARENT,
                TEXT_DIM,
                Color32::from_rgb(54, 105, 63),
            )
        } else {
            (
                Color32::TRANSPARENT,
                TEXT_DIM,
                Color32::from_rgb(43, 35, 32),
                Color32::from_rgb(199, 154, 140),
                Color32::from_rgb(76, 59, 54),
            )
        };

        if on_bg != Color32::TRANSPARENT {
            p.rect_filled(left_half, CornerRadius::ZERO, on_bg);
        }
        if off_bg != Color32::TRANSPARENT {
            p.rect_filled(right_half, CornerRadius::ZERO, off_bg);
        }
        p.line_segment(
            [
                egui::pos2(mid_x, rect.top() + 1.0),
                egui::pos2(mid_x, rect.bottom() - 1.0),
            ],
            Stroke::new(1.0_f32, div_col),
        );
        p.rect_stroke(
            rect,
            CornerRadius::ZERO,
            Stroke::new(1.0_f32, border_col),
            StrokeKind::Inside,
        );

        let font_id = egui::FontId::new(11.0, mono_semibold_family());
        let (g_on, g_off) = ui.ctx().fonts_mut(|f| {
            (
                f.layout_no_wrap("ON".to_string(), font_id.clone(), on_fg),
                f.layout_no_wrap("OFF".to_string(), font_id, off_fg),
            )
        });
        p.galley(
            egui::pos2(
                (left_half.center().x - g_on.size().x * 0.5).round(),
                (left_half.center().y - g_on.size().y * 0.5).round(),
            ),
            g_on,
            on_fg,
        );
        p.galley(
            egui::pos2(
                (right_half.center().x - g_off.size().x * 0.5).round(),
                (right_half.center().y - g_off.size().y * 0.5).round(),
            ),
            g_off,
            off_fg,
        );
    }
    response
}

fn matches_setting(query: &str, localized: SettingText, english: SettingText, ini_key: &str) -> bool {
    let q = query.trim();
    if q.is_empty() {
        return true;
    }
    let ql = q.to_lowercase();
    localized.title.to_lowercase().contains(&ql)
        || localized.desc.to_lowercase().contains(&ql)
        || english.title.to_lowercase().contains(&ql)
        || english.desc.to_lowercase().contains(&ql)
        || ini_key.to_lowercase().contains(&ql)
}

fn setting_toggle(
    ui: &mut egui::Ui,
    value: &mut bool,
    title: &str,
    desc: &str,
    ini_key: &str,
) -> bool {
    let mut changed = false;
    setting_row_with_control(ui, title, desc, ini_key, RIGHT_CONTROL_W, |ui| {
        changed |= toggle_switch(ui, value).changed();
    });
    changed
}

fn setting_row_with_control(
    ui: &mut egui::Ui,
    title: &str,
    desc: &str,
    ini_key: &str,
    control_width: f32,
    add_control: impl FnOnce(&mut egui::Ui),
) {
    two_column_row(
        ui,
        control_width,
        14.0,
        |ui| {
            ui.scope(|ui| {
                ui.spacing_mut().interact_size.y = 0.0;
                ui.horizontal_wrapped(|ui| {
                    ui.label(
                        RichText::new(title)
                            .size(13.0)
                            .family(semibold_family())
                            .color(TEXT_PRIMARY),
                    );
                    ini_key_chip(ui, ini_key);
                });
            });
            if !desc.is_empty() {
                ui.add_space(2.0);
                ui.add(egui::Label::new(RichText::new(desc).size(12.0).color(TEXT_MUTED)).wrap());
            }
        },
        add_control,
    );
}

fn setting_slider_i32(
    ui: &mut egui::Ui,
    value: &mut i32,
    range: std::ops::RangeInclusive<i32>,
    title: &str,
    desc: &str,
    ini_key: &str,
    suffix: &str,
) -> bool {
    let mut changed = false;
    setting_row_with_control(ui, title, desc, ini_key, RIGHT_CONTROL_W, |ui| {
        let val_w = 58.0;
        let mut dv = egui::DragValue::new(value).range(range.clone());
        if !suffix.is_empty() {
            dv = dv.suffix(suffix);
        }
        changed |= ui.add_sized([val_w, 22.0], dv).changed();
        let track_w = ui.available_width().max(40.0);
        ui.spacing_mut().slider_width = track_w;
        changed |= ui
            .add(egui::Slider::new(value, range).show_value(false))
            .changed();
    });
    changed
}

fn setting_slider_f32(
    ui: &mut egui::Ui,
    value: &mut f32,
    range: std::ops::RangeInclusive<f32>,
    title: &str,
    desc: &str,
    ini_key: &str,
) -> bool {
    let mut changed = false;
    setting_row_with_control(ui, title, desc, ini_key, RIGHT_CONTROL_W, |ui| {
        let val_w = 58.0;
        let dv = egui::DragValue::new(value)
            .range(range.clone())
            .speed(0.01)
            .fixed_decimals(2);
        changed |= ui.add_sized([val_w, 22.0], dv).changed();
        let track_w = ui.available_width().max(40.0);
        ui.spacing_mut().slider_width = track_w;
        changed |= ui
            .add(egui::Slider::new(value, range).show_value(false))
            .changed();
    });
    changed
}
