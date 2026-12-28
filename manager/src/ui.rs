use eframe::egui::{self, Color32, CornerRadius, RichText, Stroke, StrokeKind, Vec2};
use std::path::{Path, PathBuf};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::Arc;

use crate::config_ini::{ConfigPreset, PrOptiConfig};
use crate::constants::{
    github_releases_page_url, APP_NAME, APP_VERSION, CRASH_LOG_FILE_NAME,
    CRASH_PREV_LOG_FILE_NAME, DLL_BF2_OPENAL, DLL_D3D9, DLL_D3D9_CHAIN, DLL_MEMORY, DLL_PR_OPTI,
    DLL_PR_QOL, INI_FILE_NAME, LOADER_LOG_FILE_NAME, LOG_FILE_NAME, QOL_INI_FILE_NAME,
    QOL_LOG_FILE_NAME,
};
use crate::detect::discover_pr_installs;
use crate::hash::short_hash;
use crate::installer::{
    inspect_install, install_components, uninstall_components, ComponentHealth, InstallComponents,
    InstallReport,
};
use crate::manifest::{compare_versions, ManagerBinaryInfo, ReleaseManifest, UpdateSource};
use crate::qol_ini::{PrQolConfig, QolPreset};
use crate::settings::{AppPreferences, SourceKind};
use crate::support::{
    clear_crash_reports, export_support_bundle, read_runtime_log, resolve_runtime_log,
};
use crate::updater::{fetch_manifest, relaunch_manager, self_update_manager, stage_payload};
use crate::wine::{
    apply_d3d9_override, check_d3d9_override, discover_wine_prefixes, WineOverrideStatus,
};

// Site-Native Tactical 2005 Palette Tokens (matching site/index.html)
const BG_OUTER: Color32 = Color32::from_rgb(16, 19, 17);       // #101311
const BG_CANVAS: Color32 = Color32::from_rgb(18, 21, 19);      // #121513
const BG_CHROME: Color32 = Color32::from_rgb(21, 25, 22);      // #151916
const BG_BANNER_TOP: Color32 = Color32::from_rgb(43, 50, 43);  // #2b322b
const BG_BANNER_BOT: Color32 = Color32::from_rgb(22, 26, 23);  // #161a17
const BG_CARD: Color32 = Color32::from_rgb(23, 27, 24);        // #171b18 (.box)
const BG_BOX_HEAD_TOP: Color32 = Color32::from_rgb(43, 50, 44);// #2b322c
const BG_BOX_HEAD_BOT: Color32 = Color32::from_rgb(31, 36, 32);// #1f2420
const BG_SUBCARD: Color32 = Color32::from_rgb(27, 31, 28);     // #1b1f1c (.shell / toolbar)
const BG_ROW_ALT: Color32 = Color32::from_rgb(26, 31, 27);     // #1a1f1b
const BG_INSET: Color32 = Color32::from_rgb(18, 22, 19);       // #121613 (status well)
const BG_CODE: Color32 = Color32::from_rgb(16, 20, 17);        // #101411 (log well)

const BORDER_SUBTLE: Color32 = Color32::from_rgb(53, 61, 54);  // #353d36 (.box border)
const BORDER_DIM: Color32 = Color32::from_rgb(41, 48, 42);     // #29302a
const BORDER_STRONG: Color32 = Color32::from_rgb(76, 86, 77);  // #4c564d (bevel hi)
const BEVEL_LO: Color32 = Color32::from_rgb(30, 35, 31);       // #1e231f (bevel lo)

const TEXT_PRIMARY: Color32 = Color32::from_rgb(239, 244, 238);// #eff4ee
const TEXT_SECONDARY: Color32 = Color32::from_rgb(207, 214, 206);// #cfd6ce
const TEXT_MUTED: Color32 = Color32::from_rgb(147, 158, 148);  // #939e94
const TEXT_DIM: Color32 = Color32::from_rgb(111, 122, 112);    // #6f7a70

const ACCENT_GOLD: Color32 = Color32::from_rgb(226, 177, 74);  // #e2b14a
const ACCENT_GOLD_BAR: Color32 = Color32::from_rgb(212, 161, 60);// #d4a13c
const ACCENT_GOLD_TOP: Color32 = Color32::from_rgb(236, 192, 94);// #ecc05e
const ACCENT_GOLD_BOT: Color32 = Color32::from_rgb(184, 135, 41);// #b88729
const ACCENT_GOLD_HI: Color32 = Color32::from_rgb(250, 224, 158);// #fae09e
const ACCENT_GOLD_LO: Color32 = Color32::from_rgb(110, 79, 18);// #6e4f12
const GOLD_BTN_TEXT: Color32 = Color32::from_rgb(17, 20, 17);  // #111411

const ACCENT_GREEN: Color32 = Color32::from_rgb(114, 212, 126);// #72d47e
const GREEN_BG: Color32 = Color32::from_rgb(23, 43, 27);       // #172b1b
const GREEN_BD: Color32 = Color32::from_rgb(46, 93, 54);       // #2e5d36
const FILE_SAGE: Color32 = Color32::from_rgb(141, 184, 143);   // #8db88f

const ACCENT_BLUE: Color32 = Color32::from_rgb(126, 196, 245); // #7ec4f5
const BLUE_BG: Color32 = Color32::from_rgb(22, 37, 51);        // #162533
const BLUE_BD: Color32 = Color32::from_rgb(49, 86, 120);       // #315678

const AMBER_BG: Color32 = Color32::from_rgb(44, 36, 20);       // #2c2414
const AMBER_BD: Color32 = Color32::from_rgb(105, 80, 34);      // #695022

const ACCENT_RED: Color32 = Color32::from_rgb(229, 122, 116);  // #e57a74
const RED_BG: Color32 = Color32::from_rgb(46, 24, 24);         // #2e1818
const RED_BD: Color32 = Color32::from_rgb(109, 49, 49);        // #6d3131

const RIGHT_CONTROL_W: f32 = 196.0;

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
    let image = egui::ColorImage::from_rgba_unmultiplied([ICON_W as usize, ICON_H as usize], ICON_RGBA);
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
    fonts.families.insert(mono_semibold_family(), mono_semibold);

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

    fn label(self) -> &'static str {
        match self {
            Self::All => "[ ALL ]",
            Self::Graphics => "GRAPHICS",
            Self::Audio => "AUDIO",
            Self::Input => "INPUT",
            Self::Network => "NETWORK",
            Self::Bugfixes => "BUGFIXES",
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
    opti_filter: String,

    qol_cfg: PrQolConfig,
    qol_dirty: bool,
    qol_loaded_from: Option<PathBuf>,
    qol_filter: String,

    log_view: LogView,
    log_preview: String,
    log_full: String,
    log_source_note: String,
    crash_log_present: bool,
    activity_log: Vec<String>,
    status_banner: Option<(Color32, String)>,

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
    pub fn new(cc: &eframe::CreationContext<'_>) -> Self {
        configure_visuals(&cc.egui_ctx);
        let logo_tex = load_logo_texture(&cc.egui_ctx);

        let mut prefs = AppPreferences::load();
        let discovered_dirs = discover_pr_installs();
        if prefs.game_dir.trim().is_empty() {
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
            opti_filter: String::new(),
            qol_cfg: PrQolConfig::recommended(),
            qol_dirty: false,
            qol_loaded_from: None,
            qol_filter: String::new(),
            log_view: LogView::Opti,
            log_preview: String::new(),
            log_full: String::new(),
            log_source_note: String::new(),
            crash_log_present: false,
            activity_log: Vec::new(),
            status_banner: None,
            purge_config_on_uninstall: false,
            last_check_was_startup: false,
            auto_self_update_attempted: false,
            update_source_expanded,
            busy: None,
            logo_tex,
            tx,
            rx,
        };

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

    fn current_source(&self) -> Result<UpdateSource, String> {
        match self.prefs.source_kind {
            SourceKind::GitHub => {
                let r = self.prefs.github_repo.trim();
                if r.is_empty() {
                    return Err("GitHub repository is empty (expected owner/repo).".to_string());
                }
                Ok(UpdateSource::GitHubRepo(r.to_string()))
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

    fn refresh_local_state(&mut self) {
        let dir = self.game_dir_path();
        if !self.prefs.game_dir.trim().is_empty() {
            self.report = Some(inspect_install(&dir, self.manifest.as_ref()));
            self.reload_ini_if_needed(&dir);
            self.reload_qol_if_needed(&dir);
            self.refresh_log_preview(&dir);
        } else {
            self.report = None;
            self.log_preview.clear();
            self.log_full.clear();
            self.log_source_note.clear();
            self.crash_log_present = false;
        }
    }

    fn reload_qol_if_needed(&mut self, dir: &Path) {
        let qol_path = dir.join(QOL_INI_FILE_NAME);
        if self.qol_dirty && self.qol_loaded_from.as_deref() == Some(qol_path.as_path()) {
            return;
        }
        if qol_path.is_file() {
            if let Ok(cfg) = PrQolConfig::load_from_file(&qol_path) {
                self.qol_cfg = cfg;
                self.qol_dirty = false;
                self.qol_loaded_from = Some(qol_path);
                return;
            }
        }
        self.qol_cfg = PrQolConfig::recommended();
        self.qol_dirty = false;
        self.qol_loaded_from = Some(qol_path);
    }

    fn reload_ini_if_needed(&mut self, dir: &Path) {
        let ini_path = dir.join(INI_FILE_NAME);
        if self.ini_dirty && self.ini_loaded_from.as_deref() == Some(ini_path.as_path()) {
            return;
        }
        if ini_path.is_file() {
            if let Ok(cfg) = PrOptiConfig::load_from_file(&ini_path) {
                self.ini_cfg = cfg;
                self.ini_dirty = false;
                self.ini_loaded_from = Some(ini_path);
                return;
            }
        }
        self.ini_cfg = PrOptiConfig::recommended();
        self.ini_dirty = false;
        self.ini_loaded_from = Some(ini_path);
    }

    fn save_opti_ini(&mut self) {
        if !self.valid_game_dir() {
            return;
        }
        let ini_path = self.game_dir_path().join(INI_FILE_NAME);
        match self.ini_cfg.save_to_file(&ini_path) {
            Ok(()) => {
                self.ini_dirty = false;
                let msg = format!("Saved {}", ini_path.display());
                self.push_log(msg.clone());
                self.status_banner = Some((ACCENT_GREEN, msg));
            }
            Err(e) => {
                self.status_banner = Some((ACCENT_RED, e));
            }
        }
    }

    fn save_qol_ini(&mut self) {
        if !self.valid_game_dir() {
            return;
        }
        let qol_path = self.game_dir_path().join(QOL_INI_FILE_NAME);
        match self.qol_cfg.save_to_file(&qol_path) {
            Ok(()) => {
                self.qol_dirty = false;
                let msg = format!("Saved {}", qol_path.display());
                self.push_log(msg.clone());
                self.status_banner = Some((ACCENT_GREEN, msg));
            }
            Err(e) => {
                self.status_banner = Some((ACCENT_RED, e));
            }
        }
    }

    fn refresh_log_preview(&mut self, dir: &Path) {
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
                self.log_source_note = format!(
                    "Showing last {} of {} lines ({}) — Copy Full Log copies all lines.",
                    total - start,
                    total,
                    where_str
                );
            } else {
                self.log_source_note = format!("{} lines ({})", total, where_str);
            }
        } else {
            self.log_preview = format!("No {} found in game folder or fallback logs yet.", fname);
            self.log_full.clear();
            self.log_source_note.clear();
        }
    }

    fn export_support_bundle_dialog(&mut self) {
        if !self.valid_game_dir() {
            return;
        }
        let Some(dest) = rfd::FileDialog::new()
            .set_title("Save PR Opti Support Bundle")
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
                self.push_log(format!("Support bundle error: {}", e));
                self.status_banner = Some((ACCENT_RED, e));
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
        self.busy = Some(if is_startup {
            "Checking for updates...".to_string()
        } else {
            "Checking release manifest...".to_string()
        });
        self.manifest_error = None;
        let tx = self.tx.clone();
        std::thread::spawn(move || {
            let res = fetch_manifest(&source);
            let _ = tx.send(WorkerMsg::ManifestFetched(res));
        });
    }

    fn trigger_install(&mut self, components: InstallComponents) {
        if self.busy.is_some() {
            return;
        }
        let source = match self.current_source() {
            Ok(s) => s,
            Err(e) => {
                self.status_banner = Some((ACCENT_RED, e));
                return;
            }
        };
        let game_dir = self.game_dir_path();
        let allow_unverified = self.prefs.allow_unverified_game;
        let cached_manifest = self.manifest.clone();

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
        self.busy = Some(label.to_string());
        let tx = self.tx.clone();
        std::thread::spawn(move || {
            let res = (|| -> Result<Vec<String>, String> {
                let manifest = match cached_manifest {
                    Some(m) => m,
                    None => fetch_manifest(&source)?,
                };
                let payload = stage_payload(&source, &manifest)?;
                // For bulk installs (PR Opti + optional components), gracefully clamp optional
                // DLLs to those actually present in the staged payload (e.g. if triggered before
                // the manifest finished loading or against a local dir without BF2OpenAL.dll).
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
            })();
            let _ = tx.send(WorkerMsg::InstallFinished(res));
        });
    }

    fn trigger_uninstall(&mut self, components: InstallComponents) {
        if self.busy.is_some() {
            return;
        }
        let game_dir = self.game_dir_path();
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
        self.busy = Some(label.to_string());
        let tx = self.tx.clone();
        std::thread::spawn(move || {
            let res = uninstall_components(&game_dir, components, purge);
            let _ = tx.send(WorkerMsg::UninstallFinished(res));
        });
    }

    fn trigger_self_update(&mut self, info: ManagerBinaryInfo) {
        if self.busy.is_some() {
            return;
        }
        self.busy = Some(format!("Updating {} to v{}...", APP_NAME, info.version));
        let tx = self.tx.clone();
        std::thread::spawn(move || {
            let res = self_update_manager(&info);
            let _ = tx.send(WorkerMsg::SelfUpdateFinished(res));
        });
    }

    fn poll_worker(&mut self, ctx: &egui::Context) {
        while let Ok(msg) = self.rx.try_recv() {
            self.busy = None;
            match msg {
                WorkerMsg::ManifestFetched(Ok(m)) => {
                    let version_label = m.version.clone();
                    self.push_log(format!(
                        "Loaded release manifest v{} ({})",
                        m.version, m.released_at
                    ));
                    self.manifest = Some(m);
                    self.manifest_error = None;
                    self.refresh_local_state();

                    // Auto-update the manager binary on startup when enabled (release builds only,
                    // remote manifest sources only, at most once per process, and never over dirty .ini edits).
                    let allow_auto_self_update = self.last_check_was_startup
                        && self.prefs.auto_update_manager_on_startup
                        && !self.auto_self_update_attempted
                        && !cfg!(debug_assertions)
                        && !self.ini_dirty
                        && !self.qol_dirty
                        && matches!(
                            self.prefs.source_kind,
                            SourceKind::GitHub | SourceKind::CustomManifestUrl
                        );
                    if allow_auto_self_update {
                        if let Some(mgr_update) = self.available_manager_update() {
                            self.auto_self_update_attempted = true;
                            self.push_log(format!(
                                "Auto-updating {} to v{}...",
                                APP_NAME, mgr_update.version
                            ));
                            self.trigger_self_update(mgr_update);
                            continue;
                        }
                    }

                    if let Some(mgr_update) = self.available_manager_update() {
                        self.status_banner = Some((
                            Color32::from_rgb(138, 202, 255),
                            format!("{} v{} is available.", APP_NAME, mgr_update.version),
                        ));
                    } else if self.has_runtime_update_available() {
                        self.status_banner = Some((
                            Color32::from_rgb(138, 202, 255),
                            format!("Updates available (PR Opti v{}).", version_label),
                        ));
                    } else if self.all_available_components_up_to_date() {
                        self.status_banner = Some((
                            ACCENT_GREEN,
                            format!("Up to date (PR Opti v{}).", version_label),
                        ));
                    } else {
                        self.status_banner = Some((
                            TEXT_SECONDARY,
                            format!("Latest release: PR Opti v{}.", version_label),
                        ));
                    }
                }
                WorkerMsg::ManifestFetched(Err(e)) => {
                    self.push_log(format!("Check failed: {}", e));
                    self.manifest_error = Some(e.clone());
                    if self.last_check_was_startup && self.prefs.source_kind == SourceKind::GitHub {
                        self.status_banner = Some((
                            TEXT_MUTED,
                            "Offline — couldn't reach GitHub Releases (click Check Updates to retry)."
                                .to_string(),
                        ));
                    } else {
                        self.update_source_expanded = true;
                        self.status_banner = Some((ACCENT_RED, e));
                    }
                }
                WorkerMsg::InstallFinished(Ok(lines)) => {
                    let migrated_opti = lines.iter().any(|l| l.starts_with("Migrated pr_opti.ini"));
                    let migrated_qol = lines.iter().any(|l| l.starts_with("Migrated pr_qol.ini"));
                    for l in lines {
                        self.push_log(l);
                    }
                    if migrated_opti {
                        self.ini_dirty = false;
                    }
                    if migrated_qol {
                        self.qol_dirty = false;
                    }
                    self.status_banner = Some((
                        ACCENT_GREEN,
                        "Runtime DLLs installed successfully.".to_string(),
                    ));
                    // Preserve any unsaved in-memory .ini edits unless a migration updated the file on disk.
                    self.refresh_local_state();
                }
                WorkerMsg::InstallFinished(Err(e)) => {
                    self.push_log(format!("Install error: {}", e));
                    self.status_banner = Some((ACCENT_RED, e));
                    self.refresh_local_state();
                }
                WorkerMsg::UninstallFinished(Ok(lines)) => {
                    for l in lines {
                        self.push_log(l);
                    }
                    self.status_banner = Some((
                        ACCENT_GREEN,
                        "Uninstalled and restored vanilla files.".to_string(),
                    ));
                    self.refresh_local_state();
                }
                WorkerMsg::UninstallFinished(Err(e)) => {
                    self.push_log(format!("Uninstall error: {}", e));
                    self.status_banner = Some((ACCENT_RED, e));
                }
                WorkerMsg::SelfUpdateFinished(Ok((exe_path, ver))) => {
                    match relaunch_manager(&exe_path) {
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
                    self.push_log(format!("Self-update error: {}", e));
                    self.status_banner = Some((ACCENT_RED, e));
                }
            }
        }
    }

    fn available_manager_update(&self) -> Option<ManagerBinaryInfo> {
        let m = self.manifest.as_ref()?;
        let bin = m.current_platform_manager_binary()?;
        if compare_versions(&bin.version, APP_VERSION) == std::cmp::Ordering::Greater {
            Some(bin.clone())
        } else {
            None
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

        // Ctrl+S saves active config tab; Esc clears active filter
        if ctx.input(|i| i.modifiers.command && i.key_pressed(egui::Key::S)) {
            match self.tab {
                Tab::Settings => self.save_opti_ini(),
                Tab::Qol => self.save_qol_ini(),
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

        // Classic 2005 top banner (mirrors site/index.html .banner with 2px gold bottom rule)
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
                        bottom: 10,
                    })
                    .show(ui, |ui| {
                        ui.set_width(ui.available_width());
                        ui.horizontal(|ui| {
                            // Beveled logo box (crisp nearest-neighbor pixel art dog tags)
                            let (logo_rect, _) = ui.allocate_exact_size(
                                Vec2::splat(34.0),
                                egui::Sense::hover(),
                            );
                            ui.painter().rect_filled(logo_rect, CornerRadius::ZERO, BG_INSET);
                            paint_bevel(ui.painter(), logo_rect, BORDER_STRONG, BEVEL_LO);
                            let img_rect = logo_rect.shrink(2.0);
                            egui::Image::new(&self.logo_tex).paint_at(ui, img_rect);

                            ui.add_space(4.0);
                            ui.vertical(|ui| {
                                ui.spacing_mut().item_spacing.y = 1.0;
                                ui.horizontal(|ui| {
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
                                });
                                ui.label(
                                    RichText::new(
                                        "Client-Side Runtime Installer, Updater & .INI Configurator",
                                    )
                                    .size(11.0)
                                    .color(TEXT_MUTED),
                                );
                            });

                            // Right-aligned compact inset monospace status readout box (hug-content width)
                            let (t_lbl, t_col) = match &self.report {
                                Some(rep) => {
                                    if let Some(lbl) = &rep.check.matched_version_label {
                                        (lbl.to_uppercase(), ACCENT_GREEN)
                                    } else if rep.check.valid_dir {
                                        ("UNVERIFIED BUILD".to_string(), ACCENT_GOLD)
                                    } else {
                                        ("INVALID FOLDER".to_string(), ACCENT_RED)
                                    }
                                }
                                None => ("NO FOLDER".to_string(), TEXT_DIM),
                            };
                            let (r_lbl, r_col) = if let Some(m) = &self.manifest {
                                (format!("v{}", m.version), ACCENT_GOLD)
                            } else if self.busy.is_some() {
                                ("CHECKING...".to_string(), ACCENT_BLUE)
                            } else {
                                ("OFFLINE".to_string(), TEXT_DIM)
                            };

                            ui.with_layout(
                                egui::Layout::right_to_left(egui::Align::Center),
                                |ui| {
                                    paint_banner_status_box(ui, &t_lbl, t_col, &r_lbl, r_col);
                                },
                            );
                        });
                    });

                let br = inner.response.rect;
                let mut mesh = egui::epaint::Mesh::default();
                let uv = egui::epaint::WHITE_UV;
                mesh.vertices.push(egui::epaint::Vertex { pos: br.left_top(), uv, color: BG_BANNER_TOP });
                mesh.vertices.push(egui::epaint::Vertex { pos: br.right_top(), uv, color: BG_BANNER_TOP });
                mesh.vertices.push(egui::epaint::Vertex { pos: br.right_bottom(), uv, color: BG_BANNER_BOT });
                mesh.vertices.push(egui::epaint::Vertex { pos: br.left_bottom(), uv, color: BG_BANNER_BOT });
                mesh.indices.extend_from_slice(&[0, 1, 2, 0, 2, 3]);
                ui.painter().set(bg_slot, egui::Shape::mesh(mesh));
                // Signature 2px brass-gold accent divider
                ui.painter().rect_filled(
                    egui::Rect::from_min_max(
                        egui::pos2(br.left(), br.bottom() - 2.0),
                        br.right_bottom(),
                    ),
                    CornerRadius::ZERO,
                    ACCENT_GOLD_BAR,
                );
            });

        // Subchrome: compact PR:BF2 path bar + attached 2005 folder tabs (custom bottom border so active tab connects seamlessly!)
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
                // Row 1: PR:BF2 directory picker
                ui.horizontal(|ui| {
                    ui.label(
                        RichText::new("PR:BF2 DIR ::")
                            .size(11.0)
                            .family(mono_semibold_family())
                            .color(ACCENT_GOLD),
                    );
                    let right_reserve = if self.discovered_dirs.is_empty() {
                        152.0
                    } else {
                        246.0
                    };
                    let edit_w = (ui.available_width() - right_reserve).max(160.0);
                    let resp = ui.add(
                        egui::TextEdit::singleline(&mut self.prefs.game_dir)
                            .font(egui::TextStyle::Monospace)
                            .desired_width(edit_w)
                            .hint_text("Select folder containing PRBF2.exe and RendDX9.dll"),
                    );
                    if resp.changed() {
                        self.prefs.save();
                        self.refresh_local_state();
                    }
                    if retro_button(ui, "Browse...", Vec2::new(72.0, 23.0), true, false).clicked() {
                        if let Some(dir) = rfd::FileDialog::new()
                            .set_title("Select Project Reality: BF2 Directory")
                            .pick_folder()
                        {
                            self.prefs.game_dir = dir.to_string_lossy().into_owned();
                            self.prefs.save();
                            self.refresh_local_state();
                        }
                    }
                    if !self.discovered_dirs.is_empty() {
                        egui::ComboBox::from_id_salt("detected_dirs_combo")
                            .selected_text("Detected")
                            .width(86.0)
                            .show_ui(ui, |ui| {
                                for p in self.discovered_dirs.clone() {
                                    let label = p.to_string_lossy().into_owned();
                                    if ui
                                        .selectable_label(self.prefs.game_dir == label, &label)
                                        .clicked()
                                    {
                                        self.prefs.game_dir = label;
                                        self.prefs.save();
                                        self.refresh_local_state();
                                    }
                                }
                            });
                    }
                    if retro_button(ui, "Rescan", Vec2::new(62.0, 23.0), !checking, false).clicked()
                    {
                        self.discovered_dirs = discover_pr_installs();
                        self.discovered_prefixes = discover_wine_prefixes();
                        self.refresh_local_state();
                    }
                });

                ui.add_space(7.0);

                // Row 2: Classic attached 2005 folder tabs + Check Updates on right
                let has_any_update = self.has_runtime_update_available()
                    || self.available_manager_update().is_some();
                let mut active_tab_rect: Option<egui::Rect> = None;
                let row_resp = ui.horizontal(|ui| {
                    ui.spacing_mut().item_spacing.x = 3.0;
                    if let Some(r) = nav_tab_button(
                        ui,
                        &mut self.tab,
                        Tab::Install,
                        "Install & Update",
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
                        "Opti (pr_opti.ini)",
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
                        "QoL (pr_qol.ini)",
                        if self.qol_dirty {
                            Some(ACCENT_GOLD)
                        } else {
                            None
                        },
                    ) {
                        active_tab_rect = Some(r);
                    }
                    let diag_label = if cfg!(target_os = "linux") {
                        "Diagnostics & Linux"
                    } else {
                        "Diagnostics"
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

                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        if retro_button(
                            ui,
                            "Check Updates",
                            Vec2::new(102.0, 22.0),
                            !checking,
                            false,
                        )
                        .clicked()
                        {
                            self.trigger_check_updates(false);
                        }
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
                            RichText::new(format!("BUSY :: {}", busy_msg))
                                .monospace()
                                .size(11.0)
                                .color(ACCENT_BLUE),
                        );
                    } else if let Some((color, msg)) = &self.status_banner {
                        ui.label(
                            RichText::new(format!("STATUS :: {}", msg))
                                .monospace()
                                .size(11.0)
                                .color(*color),
                        );
                    } else {
                        ui.label(
                            RichText::new("READY :: 100% client-side runtime DLL manager")
                                .monospace()
                                .size(11.0)
                                .color(ACCENT_GREEN),
                        );
                    }
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        let hint = if matches!(self.tab, Tab::Settings | Tab::Qol) {
                            "Ctrl+S Save · Esc Clear Filter · 100% Client-Side"
                        } else {
                            "100% Client-Side · Unmodified Retail PR:BF2"
                        };
                        ui.label(
                            RichText::new(hint)
                                .monospace()
                                .size(11.0)
                                .color(TEXT_DIM),
                        );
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
                        right: 12,
                        top: 10,
                        bottom: 10,
                    }),
            )
            .show(ui, |ui| {
                let panel_rect = ui.max_rect().expand2(Vec2::new(14.0, 10.0));
                paint_scanlines(ui.painter(), panel_rect);

                // Optional manager self-update banner
                if let Some(mgr_update) = self.available_manager_update() {
                    full_width_card(ui, BLUE_BG, BLUE_BD, |ui| {
                        ui.horizontal(|ui| {
                            ui.label(
                                RichText::new(format!(
                                    "{} v{} is available (current: v{})",
                                    APP_NAME, mgr_update.version, APP_VERSION
                                ))
                                .family(semibold_family())
                                .size(12.0)
                                .color(ACCENT_BLUE),
                            );
                            ui.with_layout(
                                egui::Layout::right_to_left(egui::Align::Center),
                                |ui| {
                                    if gold_cta_button(
                                        ui,
                                        "Update & Restart",
                                        Vec2::new(124.0, 24.0),
                                        self.busy.is_none(),
                                    )
                                    .clicked()
                                    {
                                        self.trigger_self_update(mgr_update);
                                    }
                                },
                            );
                        });
                    });
                    ui.add_space(9.0);
                }

                // Sticky action/filter bar for Opti & QoL tabs
                match self.tab {
                    Tab::Settings => {
                        egui::Frame::NONE
                            .inner_margin(egui::Margin {
                                left: 0,
                                right: 12,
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
                                right: 12,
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
                                right: 8,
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

        section_box(
            ui,
            "Runtime Components",
            Some("Toggleable · Stock DLLs backed up automatically"),
            |_| {},
            |ui| {
                if !valid_dir {
                    callout_banner(
                        ui,
                        RED_BG,
                        RED_BD,
                        ACCENT_RED,
                        "Select a valid Project Reality: BF2 folder above containing PRBF2.exe and RendDX9.dll.",
                    );
                    return;
                }

                // 1. PR Opti
                let (opti_txt, opti_bg, opti_bd, opti_fg, opti_btn, opti_installed, opti_pri) =
                    format_comp_status(&opti_health);
                let mut install_opti = false;
                let mut uninstall_opti = false;
                component_row(
                    ui,
                    false,
                    "PR Opti — Performance",
                    DLL_PR_OPTI,
                    "SM 3.0 hardware instancing, physical-core MT culling/OverGrowth, thread-safe allocator & ~4x faster loads.",
                    &opti_txt,
                    opti_bg,
                    opti_bd,
                    opti_fg,
                    opti_btn,
                    opti_pri,
                    can_act,
                    "Uninstall",
                    can_act && opti_installed,
                    &mut install_opti,
                    &mut uninstall_opti,
                );
                if install_opti {
                    self.trigger_install(InstallComponents::OPTI_ONLY);
                }
                if uninstall_opti {
                    self.trigger_uninstall(InstallComponents::OPTI_ONLY);
                }

                ui.add_space(5.0);

                // 2. PR QoL
                let (qol_txt, qol_bg, qol_bd, qol_fg, qol_btn, qol_installed, qol_pri) =
                    format_comp_status(&qol_health);
                let mut install_qol = false;
                let mut uninstall_qol = false;
                component_row(
                    ui,
                    true,
                    "PR QoL — Graphics, Audio & Fixes",
                    DLL_PR_QOL,
                    "Raw Input, net interp, frame pacer, 16x AF, MSAA ATOC, 2048-4096px shadows, 3D audio & verified bugfixes.",
                    &qol_txt,
                    qol_bg,
                    qol_bd,
                    qol_fg,
                    qol_btn,
                    qol_pri,
                    can_act && qol_available,
                    "Uninstall",
                    can_act && qol_installed,
                    &mut install_qol,
                    &mut uninstall_qol,
                );
                if install_qol {
                    self.trigger_install(InstallComponents::QOL_ONLY);
                }
                if uninstall_qol {
                    self.trigger_uninstall(InstallComponents::QOL_ONLY);
                }

                ui.add_space(5.0);

                // 3. OpenAL Soft
                let (oal_txt, oal_bg, oal_bd, oal_fg, oal_btn, oal_installed, oal_pri) =
                    format_comp_status(&openal_health);
                let oal_status_display = if !oal_installed && !openal_available {
                    "NOT IN SOURCE".to_string()
                } else {
                    oal_txt
                };
                let oal_desc = if !oal_installed && !openal_available {
                    "OpenAL Soft 1.25.2 (cuts audio frametime spikes, adds HRTF & EAX 3/5) — build runtime/openal/build_openal.sh for local install."
                } else {
                    "OpenAL Soft 1.25.2 — cuts audio frametime spikes, adds EAX 3.0/5.0, binaural HRTF & hot-plug; backs up stock Creative DLL."
                };
                let mut install_oal = false;
                let mut uninstall_oal = false;
                component_row(
                    ui,
                    false,
                    "OpenAL Soft 3D Audio + HRTF",
                    DLL_BF2_OPENAL,
                    oal_desc,
                    &oal_status_display,
                    oal_bg,
                    oal_bd,
                    oal_fg,
                    oal_btn,
                    oal_pri,
                    can_act && openal_available,
                    "Restore Stock",
                    can_act && oal_installed,
                    &mut install_oal,
                    &mut uninstall_oal,
                );
                if install_oal {
                    self.trigger_install(InstallComponents::OPENAL_ONLY);
                }
                if uninstall_oal {
                    self.trigger_uninstall(InstallComponents::OPENAL_ONLY);
                }

                // Inline release notes callout when an update is available
                let has_runtime_update = self.has_runtime_update_available();
                if has_runtime_update {
                    if let Some(m) = &self.manifest {
                        let notes = m.notes.trim();
                        if !notes.is_empty() {
                            ui.add_space(7.0);
                            callout_banner(
                                ui,
                                BLUE_BG,
                                BLUE_BD,
                                Color32::from_rgb(184, 220, 250),
                                &format!("What's new in v{}: {}", m.version, notes),
                            );
                        }
                    }
                }

                // Third-party d3d9 chaining note
                if let Some(rep) = &self.report {
                    if rep.check.d3d9_chain_present {
                        ui.add_space(7.0);
                        callout_banner(
                            ui,
                            AMBER_BG,
                            AMBER_BD,
                            Color32::from_rgb(235, 208, 140),
                            "Chaining active: existing third-party d3d9.dll -> d3d9_chain.dll",
                        );
                    } else if rep.state.is_none()
                        && rep.check.d3d9_dll_sha256.is_some()
                        && !rep.check.d3d9_is_propti_loader
                    {
                        ui.add_space(7.0);
                        callout_banner(
                            ui,
                            AMBER_BG,
                            AMBER_BD,
                            Color32::from_rgb(235, 208, 140),
                            "Detected an existing third-party d3d9.dll (e.g. DXVK/ReShade). On install it will be preserved as d3d9_chain.dll and chained automatically.",
                        );
                    }
                }

                ui.add_space(9.0);
                subtle_divider(ui);
                ui.add_space(8.0);

                // Bulk actions row
                let any_installed = opti_installed || qol_installed || oal_installed;
                let all_up_to_date = matches!(opti_health, ComponentHealth::UpToDate { .. })
                    && (!qol_available || matches!(qol_health, ComponentHealth::UpToDate { .. }))
                    && (!openal_available
                        || matches!(openal_health, ComponentHealth::UpToDate { .. }));
                let all_enabled = can_act && qol_available && !all_up_to_date;

                ui.horizontal(|ui| {
                    let all_label = if openal_available {
                        "INSTALL / UPDATE ALL"
                    } else {
                        "INSTALL / UPDATE BOTH"
                    };
                    if gold_cta_button(ui, all_label, Vec2::new(166.0, 28.0), all_enabled).clicked()
                    {
                        self.trigger_install(if openal_available {
                            InstallComponents::ALL
                        } else {
                            InstallComponents::BOTH
                        });
                    }

                    if all_up_to_date {
                        ui.add_space(4.0);
                        rect_tag(ui, "ALL UP TO DATE", GREEN_BG, GREEN_BD, ACCENT_GREEN);
                    }

                    ui.add_space(4.0);
                    if retro_button(
                        ui,
                        "Uninstall All / Restore Stock",
                        Vec2::new(172.0, 28.0),
                        can_act && any_installed,
                        true,
                    )
                    .clicked()
                    {
                        self.trigger_uninstall(InstallComponents::ALL);
                    }

                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        ui.checkbox(&mut self.purge_config_on_uninstall, "Purge .ini / .log")
                            .on_hover_text(
                                "Also delete pr_opti.ini, pr_qol.ini, and runtime .log files on uninstall.",
                            );
                    });
                });
            },
        );

        ui.add_space(10.0);

        // 2. Release Source box (collapsible by default in GitHub mode)
        let source_summary = match self.prefs.source_kind {
            SourceKind::GitHub => format!("GitHub: {}", self.prefs.github_repo.trim()),
            SourceKind::LocalDir => "Local DLL Folder".to_string(),
            SourceKind::LocalZip => "Local ZIP Bundle".to_string(),
            SourceKind::CustomManifestUrl => "Custom Manifest URL".to_string(),
        };
        let manifest_ver_pill = self
            .manifest
            .as_ref()
            .map(|m| format!("Latest v{}", m.version));
        let force_show_error = self.manifest_error.is_some();
        let header_sub = if let Some(ver) = &manifest_ver_pill {
            format!("{} · {}", source_summary, ver)
        } else {
            source_summary.clone()
        };

        let mut toggle_source = false;
        let expanded = self.update_source_expanded;
        section_box(
            ui,
            "Update Source & Startup",
            Some(&header_sub),
            |ui| {
                let toggle_lbl = if expanded { "Hide" } else { "Configure" };
                if retro_button(ui, toggle_lbl, Vec2::new(72.0, 21.0), true, false).clicked() {
                    toggle_source = true;
                }
            },
            |ui| {
                if !expanded {
                    ui.horizontal_wrapped(|ui| {
                        ui.spacing_mut().item_spacing.x = 14.0;
                        if matches!(
                            self.prefs.source_kind,
                            SourceKind::GitHub | SourceKind::CustomManifestUrl
                        ) {
                            if ui
                                .checkbox(
                                    &mut self.prefs.auto_check_on_startup,
                                    "Check for updates on launch",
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
                                        "Auto-update Manager on launch",
                                    ),
                                )
                                .changed()
                            {
                                self.prefs.save();
                            }
                        } else {
                            ui.label(
                                RichText::new(format!("Active source: {}", source_summary))
                                    .size(12.0)
                                    .color(TEXT_MUTED),
                            );
                        }
                        if self.prefs.source_kind == SourceKind::GitHub {
                            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                                if retro_button(ui, "Open Releases »", Vec2::new(104.0, 22.0), true, false).clicked() {
                                    let _ = open::that(github_releases_page_url(&self.prefs.github_repo));
                                }
                            });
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
                        .radio_value(
                            &mut self.prefs.source_kind,
                            SourceKind::GitHub,
                            "GitHub Releases",
                        )
                        .changed();
                    source_changed |= ui
                        .radio_value(
                            &mut self.prefs.source_kind,
                            SourceKind::LocalDir,
                            "Local DLL Folder",
                        )
                        .changed();
                    source_changed |= ui
                        .radio_value(
                            &mut self.prefs.source_kind,
                            SourceKind::LocalZip,
                            "Local ZIP Bundle",
                        )
                        .changed();
                    source_changed |= ui
                        .radio_value(
                            &mut self.prefs.source_kind,
                            SourceKind::CustomManifestUrl,
                            "Custom Manifest URL",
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
                            ui.label(RichText::new("Repository:").color(TEXT_SECONDARY));
                            let w = (ui.available_width() - 122.0).max(160.0);
                            if ui
                                .add(
                                    egui::TextEdit::singleline(&mut self.prefs.github_repo)
                                        .font(egui::TextStyle::Monospace)
                                        .desired_width(w)
                                        .hint_text("owner/prbf2-opti"),
                                )
                                .changed()
                            {
                                self.prefs.save();
                            }
                            if retro_button(ui, "Open Releases", Vec2::new(102.0, 23.0), true, false)
                                .clicked()
                            {
                                let _ = open::that(github_releases_page_url(&self.prefs.github_repo));
                            }
                        });
                    }
                    SourceKind::LocalDir => {
                        ui.horizontal(|ui| {
                            ui.label(RichText::new("DLL Folder:").color(TEXT_SECONDARY));
                            let w = (ui.available_width() - 88.0).max(160.0);
                            if ui
                                .add(
                                    egui::TextEdit::singleline(&mut self.prefs.local_dir)
                                        .font(egui::TextStyle::Monospace)
                                        .desired_width(w)
                                        .hint_text("Path to runtime/build containing the DLLs"),
                                )
                                .changed()
                            {
                                self.prefs.save();
                            }
                            if retro_button(ui, "Browse...", Vec2::new(74.0, 23.0), true, false)
                                .clicked()
                            {
                                if let Some(dir) = rfd::FileDialog::new()
                                    .set_title("Select folder containing pr_opti.dll and d3d9.dll")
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
                            ui.label(RichText::new("ZIP Bundle:").color(TEXT_SECONDARY));
                            let w = (ui.available_width() - 88.0).max(160.0);
                            if ui
                                .add(
                                    egui::TextEdit::singleline(&mut self.prefs.local_zip)
                                        .font(egui::TextStyle::Monospace)
                                        .desired_width(w)
                                        .hint_text("Path to pr-opti-runtime-vX.Y.Z.zip"),
                                )
                                .changed()
                            {
                                self.prefs.save();
                            }
                            if retro_button(ui, "Browse...", Vec2::new(74.0, 23.0), true, false)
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
                            ui.label(RichText::new("Manifest URL:").color(TEXT_SECONDARY));
                            let w = (ui.available_width() - 8.0).max(160.0);
                            if ui
                                .add(
                                    egui::TextEdit::singleline(&mut self.prefs.custom_manifest_url)
                                        .font(egui::TextStyle::Monospace)
                                        .desired_width(w)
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
                                "Check for updates on launch",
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
                                    "Auto-update Manager on launch",
                                ),
                            )
                            .on_hover_text(
                                "Automatically download, verify SHA-256, and relaunch when a newer PR Opti Manager is released.",
                            )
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
                            RichText::new("AVAILABLE:")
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
                        if m.runtime.files.contains_key(DLL_BF2_OPENAL) {
                            rect_tag(
                                ui,
                                "OpenAL Soft v1.25.2",
                                AMBER_BG,
                                AMBER_BD,
                                ACCENT_GOLD,
                            );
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

        // 3. Activity log
        if !self.activity_log.is_empty() {
            ui.add_space(10.0);
            let mut clear_log = false;
            section_box(
                ui,
                "Activity Log",
                None,
                |ui| {
                    if retro_button(ui, "Clear", Vec2::new(50.0, 20.0), true, false).clicked() {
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
        let valid_dir = self.valid_game_dir();
        full_width_card(ui, BG_SUBCARD, BORDER_SUBTLE, |ui| {
            ui.horizontal(|ui| {
                ui.spacing_mut().item_spacing.x = 5.0;
                ui.label(
                    RichText::new("PRESETS:")
                        .size(10.5)
                        .family(mono_semibold_family())
                        .color(TEXT_MUTED),
                );
                if retro_button(ui, "Recommended", Vec2::new(0.0, 23.0), true, false).clicked() {
                    self.ini_cfg.apply_preset(ConfigPreset::Recommended);
                    self.ini_dirty = true;
                }
                if retro_button(ui, "Safe (1T)", Vec2::new(0.0, 23.0), true, false).clicked() {
                    self.ini_cfg.apply_preset(ConfigPreset::SafeSingleThread);
                    self.ini_dirty = true;
                }
                if retro_button(ui, "Load-Time", Vec2::new(0.0, 23.0), true, false).clicked() {
                    self.ini_cfg.apply_preset(ConfigPreset::LoadTimeOnly);
                    self.ini_dirty = true;
                }
                if retro_button(ui, "Off", Vec2::new(0.0, 23.0), true, false)
                    .on_hover_text("Disable PR Opti master switch")
                    .clicked()
                {
                    self.ini_cfg.apply_preset(ConfigPreset::Disabled);
                    self.ini_dirty = true;
                }

                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    ui.spacing_mut().item_spacing.x = 5.0;
                    if gold_cta_button(ui, "Save pr_opti.ini", Vec2::new(112.0, 23.0), valid_dir)
                        .clicked()
                    {
                        self.save_opti_ini();
                    }
                    if retro_button(ui, "Reload", Vec2::new(54.0, 23.0), valid_dir, false).clicked()
                    {
                        self.ini_dirty = false;
                        let dir = self.game_dir_path();
                        self.reload_ini_if_needed(&dir);
                    }
                    if self.ini_dirty {
                        rect_tag(ui, "UNSAVED", AMBER_BG, AMBER_BD, ACCENT_GOLD);
                    }
                    if !self.opti_filter.is_empty()
                        && retro_button(ui, "×", Vec2::new(22.0, 23.0), true, false).clicked()
                    {
                        self.opti_filter.clear();
                    }
                    let fw = ui.available_width().clamp(115.0, 190.0);
                    ui.add(
                        egui::TextEdit::singleline(&mut self.opti_filter)
                            .font(egui::TextStyle::Monospace)
                            .desired_width(fw)
                            .hint_text("Filter name or key..."),
                    );
                });
            });
        });
    }

    fn draw_settings_tab(&mut self, ui: &mut egui::Ui) {
        let mut changed = false;
        let q = self.opti_filter.clone();
        let mut any_shown = false;

        // Master switches
        {
            let rows: [(&str, &str, &str, bool); 3] = [
                (
                    "Enable PR Opti runtime hooks",
                    "Master switch for all CPU, renderer, and load-time hooks in pr_opti.dll.",
                    "enabled",
                    self.ini_cfg.enabled,
                ),
                (
                    "Write startup & shutdown stats to pr_opti.log",
                    "Logs active hooks, hardware/overlay census, and load timings (rotates per session).",
                    "log",
                    self.ini_cfg.log,
                ),
                (
                    "Write crash report & minidump on unexpected crash",
                    "Captures pr_opti_crash.log + compact pr_opti_crash.dmp on CTD for troubleshooting.",
                    "crash_dumps",
                    self.ini_cfg.crash_dumps,
                ),
            ];
            let visible: Vec<usize> = rows
                .iter()
                .enumerate()
                .filter(|(_, (t, d, k, _))| matches_filter(&q, t, d, k))
                .map(|(i, _)| i)
                .collect();
            if !visible.is_empty() {
                any_shown = true;
                let on_count = rows.iter().filter(|r| r.3).count();
                let sub = format!("{}/{} ON · Master runtime controls for pr_opti.dll", on_count, rows.len());
                section_box(ui, "General", Some(&sub), |_| {}, |ui| {
                    for (pos, idx) in visible.iter().enumerate() {
                        if pos > 0 {
                            row_spacer(ui);
                        }
                        let (t, d, k, _) = rows[*idx];
                        let val = match idx {
                            0 => &mut self.ini_cfg.enabled,
                            1 => &mut self.ini_cfg.log,
                            _ => &mut self.ini_cfg.crash_dumps,
                        };
                        changed |= setting_toggle(ui, val, t, d, k);
                    }
                });
                ui.add_space(10.0);
            }
        }

        let master_enabled = self.ini_cfg.enabled;
        if !master_enabled {
            callout_banner(
                ui,
                AMBER_BG,
                AMBER_BD,
                ACCENT_GOLD,
                "PR Opti master switch is disabled — the options below will not take effect until enabled.",
            );
            ui.add_space(10.0);
        }

        ui.add_enabled_ui(master_enabled, |ui| {
            // Tier 1
            {
                let rows: [(&str, &str, &str, bool); 7] = [
                    (
                        "Occluder culling prep & flat plane arena",
                        "Flattens occluder plane storage for faster cache-friendly visibility tests.",
                        "cull",
                        self.ini_cfg.cull,
                    ),
                    (
                        "Flat ObjectMgr / PhysicsNode / FrameInterp updates",
                        "Replaces pointer-chasing traversal in simulation and frame interpolation loops.",
                        "sim",
                        self.ini_cfg.sim,
                    ),
                    (
                        "Fast-skip empty visible light gather",
                        "Skips redundant per-object dynamic light gather work when no lights are active.",
                        "light_fast",
                        self.ini_cfg.light_fast,
                    ),
                    (
                        "Direct D3D9 shader constant binding",
                        "Bypasses redundant wrapper indirection during renderer shader constant uploads.",
                        "rashader",
                        self.ini_cfg.rashader,
                    ),
                    (
                        "D3D9 SM 3.0 hardware instancing (StaticMesh & OverGrowth)",
                        "Collapses repeated opaque static/foliage draws into single instanced draw calls (-62% to -72% DCs).",
                        "instancing",
                        self.ini_cfg.instancing,
                    ),
                    (
                        "Terrain drawDetailPass & effect param dedup",
                        "Caches terrain effect techniques and deduplicates redundant parameter uploads.",
                        "terrain",
                        self.ini_cfg.terrain,
                    ),
                    (
                        "Fast HUD & split/cull node rendering",
                        "Optimizes per-frame Ref2, HudManager, SplitNode, and CullNode render paths.",
                        "hud_render",
                        self.ini_cfg.hud_render,
                    ),
                ];
                let visible: Vec<usize> = rows
                    .iter()
                    .enumerate()
                    .filter(|(_, (t, d, k, _))| matches_filter(&q, t, d, k))
                    .map(|(i, _)| i)
                    .collect();
                if !visible.is_empty() {
                    any_shown = true;
                    let on_count = rows.iter().filter(|r| r.3).count();
                    let sub = format!("{}/{} ON · Zero threading overhead", on_count, rows.len());
                    section_box(
                        ui,
                        "Tier 1 — Single-Threaded CPU Optimizations",
                        Some(&sub),
                        |_| {},
                        |ui| {
                            for (pos, idx) in visible.iter().enumerate() {
                                if pos > 0 {
                                    row_spacer(ui);
                                }
                                let (t, d, k, _) = rows[*idx];
                                let val = match idx {
                                    0 => &mut self.ini_cfg.cull,
                                    1 => &mut self.ini_cfg.sim,
                                    2 => &mut self.ini_cfg.light_fast,
                                    3 => &mut self.ini_cfg.rashader,
                                    4 => &mut self.ini_cfg.instancing,
                                    5 => &mut self.ini_cfg.terrain,
                                    _ => &mut self.ini_cfg.hud_render,
                                };
                                changed |= setting_toggle(ui, val, t, d, k);
                            }
                        },
                    );
                    ui.add_space(10.0);
                }
            }

            // Tier 2 MT
            {
                let bool_rows: [(&str, &str, &str, bool); 4] = [
                    (
                        "Parallel occluder culling",
                        "Splits scene occluder visibility checks across worker threads.",
                        "mt_cull",
                        self.ini_cfg.mt_cull,
                    ),
                    (
                        "Parallel ObjectDrawer enqueue & queue merge",
                        "Builds per-worker draw lists in parallel and merges them before submission.",
                        "mt_enqueue",
                        self.ini_cfg.mt_enqueue,
                    ),
                    (
                        "Async ParticleMgr / BfSound overlap",
                        "Overlaps particle and sound frame updates with renderer work.",
                        "mt_overlap",
                        self.ini_cfg.mt_overlap,
                    ),
                    (
                        "Parallel OverGrowth culling & StaticMesh enqueue",
                        "Parallelizes foliage/overgrowth culling and static mesh enqueue passes.",
                        "mt_overgrowth",
                        self.ini_cfg.mt_overgrowth,
                    ),
                ];
                let visible_bools: Vec<usize> = bool_rows
                    .iter()
                    .enumerate()
                    .filter(|(_, (t, d, k, _))| matches_filter(&q, t, d, k))
                    .map(|(i, _)| i)
                    .collect();
                let show_threads = matches_filter(
                    &q,
                    "Worker thread count",
                    "0 = auto (based on physical CPU cores, max 4); recommended for all CPUs.",
                    "threads",
                );
                if !visible_bools.is_empty() || show_threads {
                    any_shown = true;
                    let on_count = bool_rows.iter().filter(|r| r.3).count();
                    let sub = format!("{}/{} ON · Physical-core-aware worker pool", on_count, bool_rows.len());
                    section_box(
                        ui,
                        "Tier 2 — Worker-Thread Parallelization",
                        Some(&sub),
                        |_| {},
                        |ui| {
                            let mut rendered = 0usize;
                            for idx in visible_bools {
                                if rendered > 0 {
                                    row_spacer(ui);
                                }
                                let (t, d, k, _) = bool_rows[idx];
                                let val = match idx {
                                    0 => &mut self.ini_cfg.mt_cull,
                                    1 => &mut self.ini_cfg.mt_enqueue,
                                    2 => &mut self.ini_cfg.mt_overlap,
                                    _ => &mut self.ini_cfg.mt_overgrowth,
                                };
                                changed |= setting_toggle(ui, val, t, d, k);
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
                                    "Worker thread count",
                                    "0 = auto (based on physical CPU cores, max 4); recommended for all CPUs.",
                                    "threads",
                                    "",
                                );
                            }
                        },
                    );
                    ui.add_space(10.0);
                }
            }

            // Load-time L1-L11
            {
                let rows: [(&str, &str, &str, bool); 11] = [
                    (
                        "Bypass dead GameSpy availability timeout",
                        "Eliminates the startup stall waiting on deprecated GameSpy endpoints.",
                        "fast_gamespy_check",
                        self.ini_cfg.fast_gamespy_check,
                    ),
                    (
                        "Skip redundant first-load shader reload",
                        "Avoids compiling the full shader set twice during initial boot.",
                        "skip_first_shader_reload",
                        self.ini_cfg.skip_first_shader_reload,
                    ),
                    (
                        "Fix double-read .cfx shader cache bug",
                        "Reads each cached .cfx shader file once instead of twice per map load.",
                        "single_read_cfx",
                        self.ini_cfg.single_read_cfx,
                    ),
                    (
                        "Unified O(1) archive hash index",
                        "Replaces linear ZIP archive scans with a single O(1) hash table lookup.",
                        "fast_archive_index",
                        self.ini_cfg.fast_archive_index,
                    ),
                    (
                        "Zero-alloc console parser & O(1) lookup",
                        "Speeds up parsing thousands of .con script commands during map load.",
                        "fast_console",
                        self.ini_cfg.fast_console,
                    ),
                    (
                        "Parallel ZIP asset inflate prefetch during load",
                        "Decompresses textures, meshes, and audio asynchronously ahead of upload.",
                        "tex_prefetch",
                        self.ini_cfg.tex_prefetch,
                    ),
                    (
                        "O(1) HUD texture & NameTree cache",
                        "Eliminates quadratic HUD template and texture lookups at map start.",
                        "fast_hud_init",
                        self.ini_cfg.fast_hud_init,
                    ),
                    (
                        "Fast startup CPU frequency probe",
                        "Shortens the 1000ms startup CPU MHz Sleep probe to 20ms (~1.0s saved).",
                        "fast_cpu_probe",
                        self.ini_cfg.fast_cpu_probe,
                    ),
                    (
                        "Persistent binary .fx shader cache",
                        "Caches compiled D3DX .fx shaders on disk to cut startup black screen by ~4.4s.",
                        "shader_fx_cache",
                        self.ini_cfg.shader_fx_cache,
                    ),
                    (
                        "Fast Swiff/UI texture loader",
                        "Skips unnecessary CPU mipmap generation and dithering on UI textures (~1.2s saved).",
                        "fast_ui_tex_load",
                        self.ini_cfg.fast_ui_tex_load,
                    ),
                    (
                        "Lazy deferred shader compile (opt-in)",
                        "Off by default to prevent mid-match shader compilation hitches.",
                        "deferred_shaders",
                        self.ini_cfg.deferred_shaders,
                    ),
                ];
                let visible: Vec<usize> = rows
                    .iter()
                    .enumerate()
                    .filter(|(_, (t, d, k, _))| matches_filter(&q, t, d, k))
                    .map(|(i, _)| i)
                    .collect();
                if !visible.is_empty() {
                    any_shown = true;
                    let on_count = rows.iter().filter(|r| r.3).count();
                    let sub = format!("{}/{} ON · ~80s -> ~20s map loads", on_count, rows.len());
                    section_box(ui, "Load-Time Optimizations", Some(&sub), |_| {}, |ui| {
                        for (pos, idx) in visible.iter().enumerate() {
                            if pos > 0 {
                                row_spacer(ui);
                            }
                            let (t, d, k, _) = rows[*idx];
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
                                _ => &mut self.ini_cfg.deferred_shaders,
                            };
                            changed |= setting_toggle(ui, val, t, d, k);
                        }
                    });
                }
            }
        });

        if !any_shown {
            full_width_card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
                ui.label(
                    RichText::new(format!("No pr_opti.ini settings match \"{}\".", q.trim()))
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
    // QoL (pr_qol.ini) Sticky Bar + Tab (Graphics & Audio cleanly separated!)
    // -----------------------------------------------------------------------
    fn draw_qol_sticky_bar(&mut self, ui: &mut egui::Ui) {
        let valid_dir = self.valid_game_dir();
        full_width_card(ui, BG_SUBCARD, BORDER_SUBTLE, |ui| {
            // Row 1: Presets + Filter + Save / Reload
            ui.horizontal(|ui| {
                ui.label(
                    RichText::new("PRESETS:")
                        .size(10.5)
                        .family(mono_semibold_family())
                        .color(TEXT_MUTED),
                );
                if retro_button(ui, "Recommended", Vec2::new(0.0, 23.0), true, false).clicked() {
                    self.qol_cfg.apply_preset(QolPreset::Recommended);
                    self.qol_dirty = true;
                }
                if retro_button(ui, "Bugfixes Only", Vec2::new(0.0, 23.0), true, false).clicked() {
                    self.qol_cfg.apply_preset(QolPreset::BugfixesOnly);
                    self.qol_dirty = true;
                }
                if retro_button(ui, "Disable All", Vec2::new(0.0, 23.0), true, false).clicked() {
                    self.qol_cfg.apply_preset(QolPreset::Disabled);
                    self.qol_dirty = true;
                }

                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    if gold_cta_button(ui, "Save pr_qol.ini", Vec2::new(116.0, 24.0), valid_dir)
                        .clicked()
                    {
                        self.save_qol_ini();
                    }
                    if retro_button(ui, "Reload", Vec2::new(58.0, 24.0), valid_dir, false).clicked()
                    {
                        self.qol_dirty = false;
                        let dir = self.game_dir_path();
                        self.reload_qol_if_needed(&dir);
                    }
                    if self.qol_dirty {
                        rect_tag(ui, "UNSAVED", AMBER_BG, AMBER_BD, ACCENT_GOLD);
                    }
                });
            });

            ui.add_space(6.0);
            subtle_divider(ui);
            ui.add_space(6.0);

            // Row 2: Crisp rectangular category buttons + live filter box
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
                        RichText::new(cat.label())
                            .size(11.0)
                            .family(mono_semibold_family())
                            .color(text_col),
                    )
                    .fill(fill)
                    .stroke(stroke)
                    .corner_radius(CornerRadius::ZERO)
                    .min_size(Vec2::new(0.0, 22.0));
                    if ui.add(btn).clicked() {
                        self.qol_cat = cat;
                    }
                }

                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    if !self.qol_filter.is_empty()
                        && retro_button(ui, "×", Vec2::new(22.0, 22.0), true, false).clicked()
                    {
                        self.qol_filter.clear();
                    }
                    let fw = ui.available_width().clamp(110.0, 200.0);
                    ui.add(
                        egui::TextEdit::singleline(&mut self.qol_filter)
                            .font(egui::TextStyle::Monospace)
                            .desired_width(fw)
                            .hint_text("Filter (hrtf, shadow, af)..."),
                    );
                });
            });
        });
    }

    fn draw_qol_tab(&mut self, ui: &mut egui::Ui) {
        let mut changed = false;
        let q = self.qol_filter.clone();
        let has_q = !q.trim().is_empty();
        // When typing a filter query in All or a specific category, filter every item cleanly
        let show_all = self.qol_cat == QolCategory::All;
        let m = |t: &str, d: &str, k: &str| matches_filter(&q, t, d, k);
        let mut any_shown = false;

        // General box shown in All view
        if show_all {
            let show_en = m(
                "Enable PR QoL hooks",
                "Master switch for all Graphics, Audio, Input, Network, and Bugfix hooks.",
                "enabled",
            );
            let show_log = m(
                "Write hook status & telemetry to pr_qol.log",
                "Records detected modules, OpenAL parity stats, and active fixes (rotates per session).",
                "log",
            );
            let show_cd = m(
                "Write crash report & minidump on unexpected crash",
                "Captures pr_opti_crash.log + compact pr_opti_crash.dmp on CTD for troubleshooting.",
                "crash_dumps",
            );
            if show_en || show_log || show_cd {
                any_shown = true;
                section_box(
                    ui,
                    "General",
                    Some("Master controls for pr_qol.dll · Changes apply on next launch"),
                    |_| {},
                    |ui| {
                        let mut n = 0usize;
                        if show_en {
                            changed |= setting_toggle(
                                ui,
                                &mut self.qol_cfg.enabled,
                                "Enable PR QoL hooks",
                                "Master switch for all Graphics, Audio, Input, Network, and Bugfix hooks.",
                                "enabled",
                            );
                            n += 1;
                        }
                        if show_log {
                            if n > 0 {
                                row_spacer(ui);
                            }
                            changed |= setting_toggle(
                                ui,
                                &mut self.qol_cfg.log,
                                "Write hook status & telemetry to pr_qol.log",
                                "Records detected modules, OpenAL parity stats, and active fixes (rotates per session).",
                                "log",
                            );
                            n += 1;
                        }
                        if show_cd {
                            if n > 0 {
                                row_spacer(ui);
                            }
                            changed |= setting_toggle(
                                ui,
                                &mut self.qol_cfg.crash_dumps,
                                "Write crash report & minidump on unexpected crash",
                                "Captures pr_opti_crash.log + compact pr_opti_crash.dmp on CTD for troubleshooting.",
                                "crash_dumps",
                            );
                        }
                    },
                );
                ui.add_space(10.0);
            }
        }

        let master_enabled = self.qol_cfg.enabled;
        if !master_enabled {
            callout_banner(
                ui,
                AMBER_BG,
                AMBER_BD,
                ACCENT_GOLD,
                "PR QoL master switch is disabled — enable it in [ ALL ] -> General for changes to take effect.",
            );
            ui.add_space(10.0);
        }

        let mut switch_to_install = false;

        ui.add_enabled_ui(master_enabled, |ui| {
            // 1. GRAPHICS & DISPLAY
            if show_all || self.qol_cat == QolCategory::Graphics {
                let s_af = m("World anisotropic filtering", "Lifts retail 2x terrain/static & 4x road/vehicle texture filtering caps.", "anisotropy");
                let s_lod = self.qol_cfg.anisotropy >= 2 && m("Texture mipmap LOD bias", "0.00 = stock mip selection; -0.25 to -0.50 yields crisper ground & road detail.", "aniso_lod_bias");
                let s_atoc = m("MSAA Alpha-to-Coverage & AMD/Intel vendor fix", "Smooths chain-link fences, wires, and foliage cutouts under MSAA on all GPUs.", "msaa_atoc");
                let s_sm = m("Dynamic shadow map resolution", "Raises dynamic sun shadow map resolution above stock PR's 1024px.", "shadow_map_size");
                let s_ss = m("World-space texel-snapped sun shadows", "Eliminates shimmering and edge-crawling on dynamic sun shadows while moving.", "shadow_stabilize");
                let s_uw = m("Ultrawide Hor+ FOV beyond 16:9", "Expands horizontal FOV cleanly on 21:9 and 32:9 monitors without vertical crop.", "ultrawide_fov");

                if s_af || s_lod || s_atoc || s_sm || s_ss || s_uw {
                    any_shown = true;
                    section_box(
                        ui,
                        "Graphics & Visual Fidelity",
                        Some("Texture filtering, MSAA ATOC, sun shadows & ultrawide FOV"),
                        |_| {},
                        |ui| {
                            let mut n = 0usize;
                            if s_af {
                                let af_label = match self.qol_cfg.anisotropy {
                                    0 => "Vanilla (2x/4x)".to_string(),
                                    n => format!("{}x AF", n),
                                };
                                setting_row_with_control(
                                    ui,
                                    "World anisotropic filtering",
                                    "Lifts retail 2x terrain/static & 4x road/vehicle texture filtering caps.",
                                    "anisotropy",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_aniso_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(af_label)
                                            .show_ui(ui, |ui| {
                                                for (val, label) in [
                                                    (0, "Vanilla (2x/4x)"),
                                                    (4, "4x AF"),
                                                    (8, "8x AF"),
                                                    (16, "16x AF (Recommended)"),
                                                ] {
                                                    changed |= ui
                                                        .selectable_value(&mut self.qol_cfg.anisotropy, val, label)
                                                        .changed();
                                                }
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_lod {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_slider_f32(
                                    ui,
                                    &mut self.qol_cfg.aniso_lod_bias,
                                    -1.0..=0.0,
                                    "Texture mipmap LOD bias",
                                    "0.00 = stock mip selection; -0.25 to -0.50 yields crisper ground & road detail.",
                                    "aniso_lod_bias",
                                );
                                n += 1;
                            }
                            if s_atoc {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.msaa_atoc,
                                    "MSAA Alpha-to-Coverage & AMD/Intel vendor fix",
                                    "Smooths chain-link fences, wires, and foliage cutouts under MSAA on all GPUs.",
                                    "msaa_atoc",
                                );
                                n += 1;
                            }
                            if s_sm {
                                if n > 0 { row_spacer(ui); }
                                let sm_label = match self.qol_cfg.shadow_map_size {
                                    0 => "Stock (1024px)".to_string(),
                                    1024 => "1024px".to_string(),
                                    2048 => "2048px (Recommended)".to_string(),
                                    4096 => "4096px (Ultra)".to_string(),
                                    v => format!("{}px", v),
                                };
                                setting_row_with_control(
                                    ui,
                                    "Dynamic shadow map resolution",
                                    "Raises dynamic sun shadow map resolution above stock PR's 1024px.",
                                    "shadow_map_size",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_shadow_res_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(sm_label)
                                            .show_ui(ui, |ui| {
                                                for (val, label) in [
                                                    (0, "Stock (1024px)"),
                                                    (2048, "2048px (Recommended)"),
                                                    (4096, "4096px (Ultra)"),
                                                ] {
                                                    changed |= ui
                                                        .selectable_value(&mut self.qol_cfg.shadow_map_size, val, label)
                                                        .changed();
                                                }
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_ss {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.shadow_stabilize,
                                    "World-space texel-snapped sun shadows",
                                    "Eliminates shimmering and edge-crawling on dynamic sun shadows while moving.",
                                    "shadow_stabilize",
                                );
                                n += 1;
                            }
                            if s_uw {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.ultrawide_fov,
                                    "Ultrawide Hor+ FOV beyond 16:9",
                                    "Expands horizontal FOV cleanly on 21:9 and 32:9 monitors without vertical crop.",
                                    "ultrawide_fov",
                                );
                            }
                        },
                    );
                    ui.add_space(10.0);
                }

                let s_fp = m("Hybrid WaitableTimer + QPC frame pacer", "Replaces coarse engine sleep with low-jitter pacing and polite GPU fence waits.", "frame_pacer");
                let s_pm = m("Pacing mode", "Fixed = QPC cap; Reflex = trims GPU-bound queue bloat; Latent VSync = aligns wake to DWM VBlank.", "pacer_mode");
                let s_fg = m("In-game FPS cap", "0 = use engine lockFPS; set to monitor refresh or preferred cap.", "fps_cap_game");
                let s_fm = m("Menu FPS cap", "0 = uncapped; limits GPU power and coil whine in main/spawn menus.", "fps_cap_menu");
                let s_fu = m("Unfocused / Alt-Tab FPS cap", "0 = default behavior; throttles framerate while game window is in background.", "fps_cap_unfocused");
                let s_ra = m("GPU render-ahead limit", "Controls maximum queued frames; Strict reduces click-to-photon latency.", "render_ahead_limit");
                let s_it = m("Double-precision frame-interpolation clock", "Prevents float32 clock precision stutter after 2+ hours of continuous play.", "fix_interp_time_precision");
                let s_ig = m("3D frame-interp teleport guard & seated-soldier snapshot fix", "Keeps fast climbing/diving jets smooth, blocks horizontal teleport smears, and anchors seated soldiers.", "fix_frame_interp_guards");

                if s_fp || s_pm || s_fg || s_fm || s_fu || s_ra || s_it || s_ig {
                    any_shown = true;
                    section_box(
                        ui,
                        "Display Latency & Frame Pacing",
                        Some("Precision frame-time pacing, FPS limits & GPU queue control"),
                        |_| {},
                        |ui| {
                            let mut n = 0usize;
                            if s_fp {
                                changed |= setting_toggle(
                                    ui,
                                    &mut self.qol_cfg.frame_pacer,
                                    "Hybrid WaitableTimer + QPC frame pacer",
                                    "Replaces coarse engine sleep with low-jitter pacing and polite GPU fence waits.",
                                    "frame_pacer",
                                );
                                n += 1;
                            }
                            if s_pm {
                                if n > 0 { row_spacer(ui); }
                                let pm_label = match self.qol_cfg.pacer_mode {
                                    1 => "Reflex (GPU Anti-Bloat)",
                                    2 => "Latent VSync (DWM VBlank)",
                                    _ => "Fixed (Default)",
                                };
                                setting_row_with_control(
                                    ui,
                                    "Pacing mode",
                                    "Fixed = QPC cap; Reflex = trims GPU-bound queue bloat; Latent VSync = aligns wake to DWM VBlank.",
                                    "pacer_mode",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_pacer_mode_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(pm_label)
                                            .show_ui(ui, |ui| {
                                                changed |= ui.selectable_value(&mut self.qol_cfg.pacer_mode, 0, "Fixed (Default)").changed();
                                                changed |= ui.selectable_value(&mut self.qol_cfg.pacer_mode, 1, "Reflex (GPU Anti-Bloat)").changed();
                                                changed |= ui.selectable_value(&mut self.qol_cfg.pacer_mode, 2, "Latent VSync (DWM VBlank)").changed();
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_fg {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_slider_i32(ui, &mut self.qol_cfg.fps_cap_game, 0..=300, "In-game FPS cap", "0 = use engine lockFPS; set to monitor refresh or preferred cap.", "fps_cap_game", " FPS");
                                n += 1;
                            }
                            if s_fm {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_slider_i32(ui, &mut self.qol_cfg.fps_cap_menu, 0..=240, "Menu FPS cap", "0 = uncapped; limits GPU power and coil whine in main/spawn menus.", "fps_cap_menu", " FPS");
                                n += 1;
                            }
                            if s_fu {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_slider_i32(ui, &mut self.qol_cfg.fps_cap_unfocused, 0..=120, "Unfocused / Alt-Tab FPS cap", "0 = default behavior; throttles framerate while game window is in background.", "fps_cap_unfocused", " FPS");
                                n += 1;
                            }
                            if s_ra {
                                if n > 0 { row_spacer(ui); }
                                let ra_label = match self.qol_cfg.render_ahead_limit {
                                    1 => "Strict 0-Queue (Lowest Latency)",
                                    _ => "Default (2, Best FPS)",
                                };
                                setting_row_with_control(
                                    ui,
                                    "GPU render-ahead limit",
                                    "Controls maximum queued frames; Strict reduces click-to-photon latency.",
                                    "render_ahead_limit",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_render_ahead_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(ra_label)
                                            .show_ui(ui, |ui| {
                                                changed |= ui.selectable_value(&mut self.qol_cfg.render_ahead_limit, 0, "Default (2, Best FPS)").changed();
                                                changed |= ui.selectable_value(&mut self.qol_cfg.render_ahead_limit, 1, "Strict 0-Queue (Lowest Latency)").changed();
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_it {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.fix_interp_time_precision, "Double-precision frame-interpolation clock", "Prevents float32 clock precision stutter after 2+ hours of continuous play.", "fix_interp_time_precision");
                                n += 1;
                            }
                            if s_ig {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.fix_frame_interp_guards, "3D frame-interp teleport guard & seated-soldier snapshot fix", "Keeps fast climbing/diving jets smooth, blocks horizontal teleport smears, and anchors seated soldiers.", "fix_frame_interp_guards");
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
                let s_hrtf = m("OpenAL Soft binaural HRTF", "3D directional headphone spatialization (requires OpenAL Soft BF2OpenAL.dll).", "audio_hrtf");
                let s_hid = self.qol_cfg.audio_hrtf != 2 && m("HRTF profile ID", "-1 = default / alsoft.ini; 0–64 = specific OpenAL Soft ALC_HRTF_ID_SOFT index.", "audio_hrtf_id");
                let s_mv = m("Simultaneous 3D audio voices", "Lifts retail High preset's 32-voice cap to prevent gunfire & explosions cutting out.", "audio_max_voices");
                let s_rl = m("Render-rate 3D listener orientation", "Updates listener head rotation every render frame, eliminating 33ms HRTF stepping on 120-240Hz displays.", "audio_render_listener");
                let s_lim = m("OpenAL Soft output peak limiter", "Prevents harsh digital clipping during dense artillery barrages and vehicle explosions.", "audio_limiter");
                let s_hp = m("Audio output hot-plug monitor & auto-reopen", "Automatically switches OpenAL Soft to newly connected USB/Bluetooth headsets without restarting.", "audio_hotplug");
                let s_dop = m("Doppler teleport & supersonic velocity clamp", "Fixes ear-piercing pitch spikes on spawn, vehicle exit, or fast camera cuts.", "fix_audio_doppler");
                let s_ram = m("4 GB+ RAM audio detection wrap fix", "Fixes 32-bit RAM overflow that forced modern systems onto Low audio buffer settings.", "fix_audio_ram");

                if s_hrtf || s_hid || s_mv || s_rl || s_lim || s_hp || s_dop || s_ram {
                    any_shown = true;
                    section_box(
                        ui,
                        "Audio & OpenAL Soft 3D Engine",
                        Some("Binaural HRTF, 128 voices, listener smoothing & hot-plug"),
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
                                                "OpenAL Soft BF2OpenAL.dll detected — HRTF, EAX 3.0/5.0, peak limiter & live hot-plug are active.",
                                            );
                                        } else {
                                            egui::Frame::NONE
                                                .fill(AMBER_BG)
                                                .corner_radius(CornerRadius::ZERO)
                                                .stroke(Stroke::new(1.0_f32, AMBER_BD))
                                                .inner_margin(egui::Margin::symmetric(10, 7))
                                                .show(ui, |ui| {
                                                    ui.set_width(ui.available_width());
                                                    two_column_row(
                                                        ui,
                                                        104.0,
                                                        12.0,
                                                        |ui| {
                                                            ui.add(
                                                                egui::Label::new(
                                                                    RichText::new("Stock Creative 2005 BF2OpenAL.dll detected — install OpenAL Soft on the Install tab to reduce audio frametime spikes and enable HRTF & peak limiter.")
                                                                        .size(11.2)
                                                                        .color(Color32::from_rgb(235, 208, 140)),
                                                                )
                                                                .wrap(),
                                                            );
                                                        },
                                                        |ui| {
                                                            if gold_cta_button(ui, "Open Install", Vec2::new(98.0, 24.0), true).clicked() {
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
                                    0 => "Auto / alsoft.ini",
                                    1 => "On — Headphones",
                                    2 => "Off — Speakers",
                                    _ => "Auto / alsoft.ini",
                                };
                                setting_row_with_control(
                                    ui,
                                    "OpenAL Soft binaural HRTF",
                                    "3D directional headphone spatialization (requires OpenAL Soft BF2OpenAL.dll).",
                                    "audio_hrtf",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_audio_hrtf_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(hrtf_label)
                                            .show_ui(ui, |ui| {
                                                for (val, label) in [
                                                    (0, "Auto / alsoft.ini"),
                                                    (1, "On — Headphones (Recommended)"),
                                                    (2, "Off — Speakers"),
                                                ] {
                                                    changed |= ui.selectable_value(&mut self.qol_cfg.audio_hrtf, val, label).changed();
                                                }
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_hid {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_slider_i32(ui, &mut self.qol_cfg.audio_hrtf_id, -1..=64, "HRTF profile ID", "-1 = default / alsoft.ini; 0–64 = specific OpenAL Soft ALC_HRTF_ID_SOFT index.", "audio_hrtf_id", "");
                                n += 1;
                            }
                            if s_mv {
                                if n > 0 { row_spacer(ui); }
                                let mv_label = match self.qol_cfg.audio_max_voices {
                                    0 => "Stock (16/32/32/128)".to_string(),
                                    64 => "64 voices".to_string(),
                                    128 => "128 voices (Recommended)".to_string(),
                                    v => format!("{} voices", v),
                                };
                                setting_row_with_control(
                                    ui,
                                    "Simultaneous 3D audio voices",
                                    "Lifts retail High preset's 32-voice cap to prevent gunfire & explosions cutting out.",
                                    "audio_max_voices",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_audio_max_voices_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(mv_label)
                                            .show_ui(ui, |ui| {
                                                for (val, label) in [
                                                    (0, "Stock (16/32/32/128)"),
                                                    (64, "64 voices"),
                                                    (128, "128 voices (Recommended)"),
                                                ] {
                                                    changed |= ui.selectable_value(&mut self.qol_cfg.audio_max_voices, val, label).changed();
                                                }
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_rl {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.audio_render_listener, "Render-rate 3D listener orientation", "Updates listener head rotation every render frame, eliminating 33ms HRTF stepping on 120-240Hz displays.", "audio_render_listener");
                                n += 1;
                            }
                            if s_lim {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.audio_limiter, "OpenAL Soft output peak limiter", "Prevents harsh digital clipping during dense artillery barrages and vehicle explosions.", "audio_limiter");
                                n += 1;
                            }
                            if s_hp {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.audio_hotplug, "Audio output hot-plug monitor & auto-reopen", "Automatically switches OpenAL Soft to newly connected USB/Bluetooth headsets without restarting.", "audio_hotplug");
                                n += 1;
                            }
                            if s_dop {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.fix_audio_doppler, "Doppler teleport & supersonic velocity clamp", "Fixes ear-piercing pitch spikes on spawn, vehicle exit, or fast camera cuts.", "fix_audio_doppler");
                                n += 1;
                            }
                            if s_ram {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.fix_audio_ram, "4 GB+ RAM audio detection wrap fix", "Fixes 32-bit RAM overflow that forced modern systems onto Low audio buffer settings.", "fix_audio_ram");
                            }
                        },
                    );
                    ui.add_space(10.0);
                }

                let s_uv = m("Unfocused / Alt-Tab game volume", "1.00 = disabled; smoothly fades game audio while tabbed out.", "unfocused_volume");
                let s_lv = m("Menu / loading-screen volume", "1.00 = disabled; lowers loud menu/loading audio while waiting for maps.", "loading_volume");
                let s_ek = m("Earplugs toggle hotkey", "Instantly attenuates loud vehicles/choppers while keeping squad comms clear.", "earplugs_key");
                let s_ev = self.qol_cfg.earplugs_key != 0 && m("Earplugs volume level", "Attenuated game volume while earplugs are toggled on (0.25 = 25%).", "earplugs_volume");

                if s_uv || s_lv || s_ek || s_ev {
                    any_shown = true;
                    section_box(
                        ui,
                        "Volume Ergonomics & Earplugs",
                        Some("Game-only WASAPI attenuation · PRMumble stays untouched"),
                        |_| {},
                        |ui| {
                            let mut n = 0usize;
                            if s_uv {
                                changed |= setting_slider_f32(ui, &mut self.qol_cfg.unfocused_volume, 0.0..=1.0, "Unfocused / Alt-Tab game volume", "1.00 = disabled; smoothly fades game audio while tabbed out.", "unfocused_volume");
                                n += 1;
                            }
                            if s_lv {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_slider_f32(ui, &mut self.qol_cfg.loading_volume, 0.0..=1.0, "Menu / loading-screen volume", "1.00 = disabled; lowers loud menu/loading audio while waiting for maps.", "loading_volume");
                                n += 1;
                            }
                            if s_ek {
                                if n > 0 { row_spacer(ui); }
                                let ep_label = match self.qol_cfg.earplugs_key {
                                    0 => "Disabled".to_string(),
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
                                    "Earplugs toggle hotkey",
                                    "Instantly attenuates loud vehicles/choppers while keeping squad comms clear.",
                                    "earplugs_key",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_earplugs_key_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(ep_label)
                                            .show_ui(ui, |ui| {
                                                for (vk, label) in [
                                                    (0, "Disabled"),
                                                    (0x77, "F8"),
                                                    (0x78, "F9"),
                                                    (0x79, "F10"),
                                                    (0x7A, "F11"),
                                                    (0x13, "Pause"),
                                                    (0x91, "ScrollLock"),
                                                    (0x6D, "Numpad -"),
                                                ] {
                                                    changed |= ui.selectable_value(&mut self.qol_cfg.earplugs_key, vk, label).changed();
                                                }
                                            });
                                    },
                                );
                                n += 1;
                            }
                            if s_ev {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_slider_f32(ui, &mut self.qol_cfg.earplugs_volume, 0.0..=1.0, "Earplugs volume level", "Attenuated game volume while earplugs are toggled on (0.25 = 25%).", "earplugs_volume");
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
                let in_rows: [(&str, &str, &str); 6] = [
                    ("Raw Input (WM_INPUT) mouse aiming", "Eliminates 1k-8kHz DirectInput buffer overflow and 15.6ms polling jitter.", "raw_input"),
                    ("Keyboard DirectInput overflow fix", "Expands keyboard queue to 1024 events with non-destructive buffer draining.", "kbd_overflow_fix"),
                    ("Remove 0.001 sim-tick look deadzone", "Fixes micro-aim snap-back on high-DPI mice and precision sniping.", "fix_look_deadzone"),
                    ("Carry 1/2048 look quantization residual", "Preserves sub-quantum mouse movement across 30 Hz simulation ticks.", "fix_axis_quantization"),
                    ("Preserve sub-33ms clicks & key taps", "Ensures rapid single-frame mouse clicks and key taps register at 30 Hz sim.", "fix_dropped_taps"),
                    ("Fix joystick / HOTAS disconnect freeze", "Prevents infinite DirectInput Acquire() loops when peripherals disconnect.", "fix_joystick_freeze"),
                ];
                let vis_in: Vec<usize> = in_rows
                    .iter()
                    .enumerate()
                    .filter(|(_, (t, d, k))| m(t, d, k))
                    .map(|(i, _)| i)
                    .collect();
                let s_hc = m(
                    "PR hardware OS cursor (rhooks.dll)",
                    "Auto respects PRLauncher; Force ON/OFF executes pr.hardwaremouse 1/0 once in-game.",
                    "hardware_cursor",
                );
                if !vis_in.is_empty() || s_hc {
                    any_shown = true;
                    section_box(
                        ui,
                        "Input Modernization",
                        Some("Eliminates high-polling DirectInput drops & deadzone snap-back"),
                        |_| {},
                        |ui| {
                            let mut n = 0usize;
                            for idx in vis_in.iter() {
                                if n > 0 { row_spacer(ui); }
                                let (t, d, k) = in_rows[*idx];
                                let val = match idx {
                                    0 => &mut self.qol_cfg.raw_input,
                                    1 => &mut self.qol_cfg.kbd_overflow_fix,
                                    2 => &mut self.qol_cfg.fix_look_deadzone,
                                    3 => &mut self.qol_cfg.fix_axis_quantization,
                                    4 => &mut self.qol_cfg.fix_dropped_taps,
                                    _ => &mut self.qol_cfg.fix_joystick_freeze,
                                };
                                changed |= setting_toggle(ui, val, t, d, k);
                                n += 1;
                            }
                            if s_hc {
                                if n > 0 { row_spacer(ui); }
                                let hc_label = match self.qol_cfg.hardware_cursor {
                                    1 => "Force ON (pr.hardwaremouse 1)",
                                    0 => "Force OFF (pr.hardwaremouse 0)",
                                    _ => "Auto (PRLauncher)",
                                };
                                setting_row_with_control(
                                    ui,
                                    "PR hardware OS cursor (rhooks.dll)",
                                    "Auto respects PRLauncher; Force ON/OFF executes pr.hardwaremouse 1/0 once in-game.",
                                    "hardware_cursor",
                                    RIGHT_CONTROL_W,
                                    |ui| {
                                        egui::ComboBox::from_id_salt("qol_hardware_cursor_combo")
                                            .width(RIGHT_CONTROL_W)
                                            .selected_text(hc_label)
                                            .show_ui(ui, |ui| {
                                                changed |= ui.selectable_value(&mut self.qol_cfg.hardware_cursor, -1, "Auto (PRLauncher)").changed();
                                                changed |= ui.selectable_value(&mut self.qol_cfg.hardware_cursor, 1, "Force ON (pr.hardwaremouse 1)").changed();
                                                changed |= ui.selectable_value(&mut self.qol_cfg.hardware_cursor, 0, "Force OFF (pr.hardwaremouse 0)").changed();
                                            });
                                    },
                                );
                            }
                        },
                    );
                    ui.add_space(10.0);
                }

                let s_zs = m("Uniform Soldier Aiming / focal-length optic scaling", "Matches mouse feel across magnification levels (clamped <= retail cap).", "zoom_sens_scale");
                let s_zc = self.qol_cfg.zoom_sens_scale && m("USA monitor distance coefficient", "0.00 = focal-length (0% MD), 1.00 = linear FOV, 1.33 = BF4 USA default.", "zoom_sens_coeff");
                let s_ads = m("ADS sensitivity multiplier", "1.00 = retail; scales iron-sight, RDS, and optic sensitivity (<= retail cap).", "ads_sens_scale");

                if s_zs || s_zc || s_ads {
                    any_shown = true;
                    section_box(
                        ui,
                        "Aiming & Optic Scaling (Opt-In)",
                        Some("Strictly clamped <= retail turn-rate caps"),
                        |_| {},
                        |ui| {
                            let mut n = 0usize;
                            if s_zs {
                                changed |= setting_toggle(ui, &mut self.qol_cfg.zoom_sens_scale, "Uniform Soldier Aiming / focal-length optic scaling", "Matches mouse feel across magnification levels (clamped <= retail cap).", "zoom_sens_scale");
                                n += 1;
                            }
                            if s_zc {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_slider_f32(ui, &mut self.qol_cfg.zoom_sens_coeff, 0.0..=2.0, "USA monitor distance coefficient", "0.00 = focal-length (0% MD), 1.00 = linear FOV, 1.33 = BF4 USA default.", "zoom_sens_coeff");
                                n += 1;
                            }
                            if s_ads {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_slider_f32(ui, &mut self.qol_cfg.ads_sens_scale, 0.1..=1.0, "ADS sensitivity multiplier", "1.00 = retail; scales iron-sight, RDS, and optic sensitivity (<= retail cap).", "ads_sens_scale");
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
                let s_ni = m("Protect GSInterpolationTime from setConnectionType", "Prevents server join scripts from clobbering your interpolation settings.", "net_interp_fix");
                let s_fl = m("Promote connection tier to Tier 5 / LAN rates", "Uses highest client network update tier regardless of legacy connection preset.", "force_lan_rate");
                let s_im = m("Interpolation time", "Client snapshot interpolation window (50-200 ms, default 100 ms).", "interp_ms");
                let s_em = m("Extrapolation time", "Maximum dead-reckoning window on packet delay (0 = preserve retail, or 50-1200 ms, default 200 ms).", "extrap_ms");
                let s_st = m("Raise UDP socket buffers & disable SIO_UDP_CONNRESET", "Increases recv/send buffers to 512 KB / 256 KB to prevent burst packet drops.", "net_socket_tuning");
                let s_qp = m("Windows qWave QoS / WMM AudioVideo priority (opt-in)", "Tags game UDP traffic for router/Wi-Fi low-latency prioritization.", "net_qos_priority");
                let s_rs = m("Smooth remote soldier yaw, floor-sink & warp-snap fix", "Fixes remote infantry turning seams, stationary floor-sinking, and ring-underflow warp snaps.", "fix_remote_soldier_interp");
                let s_rt = m("Fix remote turret & emplacement extrapolation & wrap", "Fixes remote vehicle turret and fixed-weapon freeze-snaps under jitter and 360-degree seam jumps.", "fix_remote_turret_interp");
                let s_rv = m("Smooth remote vehicle extrapolation & warp-snap fix", "Fixes vehicle ring-underflow forward warps, rotational extrapolation, velocity spikes, and overshoot settle.", "fix_remote_vehicle_interp");
                let s_rp = m("Fix remote projectile warp snaps & bracket rejection", "Clamps projectile ring underflow, fixes lag-spike bracket rejection, and guards bunched-packet spikes.", "fix_remote_projectile_interp");

                if s_ni || s_fl || s_im || s_em || s_st || s_qp || s_rs || s_rt || s_rv || s_rp {
                    any_shown = true;
                    section_box(
                        ui,
                        "Network Compensation, Socket & Remote Interpolation",
                        Some("Remote soldier smoothing ON by default; remaining options opt-in"),
                        |_| {},
                        |ui| {
                            let mut n = 0usize;
                            if s_ni {
                                changed |= setting_toggle(ui, &mut self.qol_cfg.net_interp_fix, "Protect GSInterpolationTime from setConnectionType", "Prevents server join scripts from clobbering your interpolation settings.", "net_interp_fix");
                                n += 1;
                            }
                            if s_fl {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.force_lan_rate, "Promote connection tier to Tier 5 / LAN rates", "Uses highest client network update tier regardless of legacy connection preset.", "force_lan_rate");
                                n += 1;
                            }
                            if s_im {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_slider_i32(ui, &mut self.qol_cfg.interp_ms, 50..=200, "Interpolation time", "Client snapshot interpolation window (50-200 ms, default 100 ms).", "interp_ms", " ms");
                                n += 1;
                            }
                            if s_em {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_slider_i32(ui, &mut self.qol_cfg.extrap_ms, 0..=1200, "Extrapolation time", "Maximum dead-reckoning window on packet delay (0 = preserve retail, or 50-1200 ms, default 200 ms).", "extrap_ms", " ms");
                                n += 1;
                            }
                            if s_st {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.net_socket_tuning, "Raise UDP socket buffers & disable SIO_UDP_CONNRESET", "Increases recv/send buffers to 512 KB / 256 KB to prevent burst packet drops.", "net_socket_tuning");
                                n += 1;
                            }
                            if s_qp {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.net_qos_priority, "Windows qWave QoS / WMM AudioVideo priority (opt-in)", "Tags game UDP traffic for router/Wi-Fi low-latency prioritization.", "net_qos_priority");
                                n += 1;
                            }
                            if s_rs {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.fix_remote_soldier_interp, "Smooth remote soldier yaw, floor-sink & warp-snap fix", "Fixes remote infantry turning seams, stationary floor-sinking, and ring-underflow warp snaps.", "fix_remote_soldier_interp");
                                n += 1;
                            }
                            if s_rt {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.fix_remote_turret_interp, "Fix remote turret & emplacement extrapolation & wrap", "Fixes remote vehicle turret and fixed-weapon freeze-snaps under jitter and 360-degree seam jumps.", "fix_remote_turret_interp");
                                n += 1;
                            }
                            if s_rv {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.fix_remote_vehicle_interp, "Smooth remote vehicle extrapolation & warp-snap fix", "Fixes vehicle ring-underflow forward warps, rotational extrapolation, velocity spikes, and overshoot settle.", "fix_remote_vehicle_interp");
                                n += 1;
                            }
                            if s_rp {
                                if n > 0 { row_spacer(ui); }
                                changed |= setting_toggle(ui, &mut self.qol_cfg.fix_remote_projectile_interp, "Fix remote projectile warp snaps & bracket rejection", "Clamps projectile ring underflow, fixes lag-spike bracket rejection, and guards bunched-packet spikes.", "fix_remote_projectile_interp");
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
                let bug_rows: [(&str, &str, &str); 10] = [
                    ("8km map border visual wobble fix", "Uses double-precision camera-relative WVP transforms to stop distant vertex jitter.", "fix_large_map_jitter"),
                    ("Minimap LAA (>2 GB) icon fix", "Fixes signed pointer comparisons that broke minimap icons above 2 GB address space.", "fix_minimap_laa"),
                    ("3D water 25-30s animation snap fix", "Prevents periodic 3D water mesh phase jump every ~25-30 seconds.", "fix_water_snap"),
                    ("Double-precision shader GlobalTime & per-map reset", "Prevents foliage, cloud, and water shader stutter in long sessions.", "fix_global_time_precision"),
                    ("256-cell water ring buffer overflow guard", "Guards against crashes on large naval maps with >256 active water cells.", "fix_water_ring_guard"),
                    ("GroundEffectBundle raycast hit-material fix", "Restores accurate surface material lookup for tire dust and rotor wash FX.", "fix_ground_fx_mat"),
                    ("ServerLogoManager URL path-traversal filter", "Blocks unsafe relative path characters in server-supplied logo URLs.", "fix_logo_url"),
                    ("First-spawn kit selection desync fix", "Fixes first-spawn UI desync where the wrong kit could appear selected.", "fix_first_spawn_kit"),
                    ("Video mode fallback guard", "Prevents startup display-mode fallback failures on modern refresh rates.", "fix_video_fallback"),
                    ("Flash taskbar icon when map load completes", "Alerts you when a map finishes loading while tabbed out.", "flash_on_load"),
                ];
                let vis_bug: Vec<usize> = bug_rows
                    .iter()
                    .enumerate()
                    .filter(|(_, (t, d, k))| m(t, d, k))
                    .map(|(i, _)| i)
                    .collect();
                if !vis_bug.is_empty() {
                    any_shown = true;
                    section_box(
                        ui,
                        "Verified Retail PR Bugfixes & Window",
                        Some("Surgical fixes for confirmed retail PR:BF2 engine defects"),
                        |_| {},
                        |ui| {
                            for (pos, idx) in vis_bug.iter().enumerate() {
                                if pos > 0 { row_spacer(ui); }
                                let (t, d, k) = bug_rows[*idx];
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
                                    _ => &mut self.qol_cfg.flash_on_load,
                                };
                                changed |= setting_toggle(ui, val, t, d, k);
                            }
                        },
                    );
                }
            }
        });

        if !any_shown {
            full_width_card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
                ui.label(
                    RichText::new(format!("No pr_qol.ini settings match \"{}\".", q.trim()))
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
        let valid_dir = self.valid_game_dir();
        let mut do_export_bundle = false;
        let mut do_clear_crash = false;
        section_box(
            ui,
            "Issue Reporting & Support Bundle",
            None,
            |ui| {
                if gold_cta_button(
                    ui,
                    "Export Support Bundle (.zip)",
                    Vec2::new(190.0, 22.0),
                    valid_dir,
                )
                .clicked()
                {
                    do_export_bundle = true;
                }
            },
            |ui| {
                ui.add(
                    egui::Label::new(
                        RichText::new("Bundles all runtime logs (current & previous session), loader log, crash reports/minidumps, .ini configs, and SHA-256 verification into one ZIP archive for bug reports.")
                            .size(12.0)
                            .color(TEXT_MUTED),
                    )
                    .wrap(),
                );
                if self.crash_log_present {
                    ui.add_space(7.0);
                    callout_banner(
                        ui,
                        RED_BG,
                        RED_BD,
                        ACCENT_RED,
                        "Crash report detected (pr_opti_crash.log). Export a Support Bundle above and attach it when reporting the issue.",
                    );
                    ui.add_space(5.0);
                    ui.horizontal(|ui| {
                        ui.label(
                            RichText::new("Crash reports rotate automatically after one clean launch.")
                                .size(11.0)
                                .color(TEXT_DIM),
                        );
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            if retro_button(
                                ui,
                                "Dismiss / Clear Crash Report",
                                Vec2::new(172.0, 22.0),
                                true,
                                true,
                            )
                            .clicked()
                            {
                                do_clear_crash = true;
                            }
                        });
                    });
                } else {
                    ui.add_space(4.0);
                    ui.label(
                        RichText::new("Logs rotate cleanly each launch (current + .prev.log) and fall back to %LOCALAPPDATA%\\PROpti\\logs if PR:BF2 is inside Program Files.")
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
            let removed = clear_crash_reports(&dir);
            self.refresh_log_preview(&dir);
            self.status_banner = Some((
                ACCENT_GREEN,
                format!("Cleared {} crash report file(s).", removed),
            ));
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
            "File Verification (SHA-256)",
            Some("Hover any digest for full SHA-256"),
            |ui| {
                if retro_button(ui, "Open Game Folder", Vec2::new(118.0, 21.0), valid_dir, false)
                    .clicked()
                {
                    open_game_folder = true;
                }
            },
            |ui| {
                if let Some(rep) = &self.report {
                    let mut rows: Vec<(&str, Option<&str>, Option<(&str, Color32, Color32, Color32)>)> = vec![
                        (
                            "PRBF2.exe",
                            rep.check.prbf2_exe_sha256.as_deref(),
                            rep.check.matched_version_label.as_deref().map(|_| ("PR VERIFIED", GREEN_BG, GREEN_BD, ACCENT_GREEN)),
                        ),
                        (
                            "RendDX9.dll",
                            rep.check.renddx9_sha256.as_deref(),
                            rep.check.matched_version_label.as_deref().map(|_| ("PR VERIFIED", GREEN_BG, GREEN_BD, ACCENT_GREEN)),
                        ),
                        (
                            DLL_MEMORY,
                            rep.check.memory_dll_sha256.as_deref(),
                            if rep.check.is_stock_memory_dll {
                                Some(("STOCK RETAIL", BG_INSET, BORDER_SUBTLE, TEXT_MUTED))
                            } else {
                                None
                            },
                        ),
                        (
                            DLL_BF2_OPENAL,
                            rep.check.bf2openal_dll_sha256.as_deref(),
                            if rep.check.is_stock_bf2openal_dll {
                                Some(("STOCK CREATIVE 2005", BG_INSET, BORDER_SUBTLE, TEXT_MUTED))
                            } else if rep.check.bf2openal_is_openal_soft {
                                Some(("OPENAL SOFT", GREEN_BG, GREEN_BD, ACCENT_GREEN))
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
                                Some(("PR OPTI LOADER", GREEN_BG, GREEN_BD, ACCENT_GREEN))
                            } else {
                                None
                            },
                        ),
                    ];
                    if rep.check.d3d9_chain_present {
                        rows.push((
                            DLL_D3D9_CHAIN,
                            Some("present"),
                            Some(("CHAINED", BLUE_BG, BLUE_BD, ACCENT_BLUE)),
                        ));
                    }

                    // Table header strip
                    let left_cell = |ui: &mut egui::Ui, w: f32, h: f32, add: &mut dyn FnMut(&mut egui::Ui)| {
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
                        .inner_margin(egui::Margin::symmetric(8, 4))
                        .show(ui, |ui| {
                            ui.set_width(ui.available_width());
                            ui.horizontal(|ui| {
                                left_cell(ui, 150.0, 14.0, &mut |ui| {
                                    ui.label(RichText::new("FILE").family(mono_semibold_family()).size(10.0).color(TEXT_MUTED));
                                });
                                left_cell(ui, 160.0, 14.0, &mut |ui| {
                                    ui.label(RichText::new("SHA-256 (SHORT)").family(mono_semibold_family()).size(10.0).color(TEXT_MUTED));
                                });
                                ui.label(RichText::new("IDENTITY").family(mono_semibold_family()).size(10.0).color(TEXT_MUTED));
                            });
                        });

                    for (idx, (name, hash_opt, tag_opt)) in rows.into_iter().enumerate() {
                        let bg = if idx % 2 == 1 { BG_ROW_ALT } else { BG_CARD };
                        egui::Frame::NONE
                            .fill(bg)
                            .inner_margin(egui::Margin::symmetric(8, 5))
                            .show(ui, |ui| {
                                ui.set_width(ui.available_width());
                                ui.horizontal(|ui| {
                                    left_cell(ui, 150.0, 18.0, &mut |ui| {
                                        ui.label(
                                            RichText::new(name)
                                                .family(mono_semibold_family())
                                                .size(12.0)
                                                .color(TEXT_PRIMARY),
                                        );
                                    });
                                    left_cell(ui, 160.0, 18.0, &mut |ui| match hash_opt {
                                        Some("present") => {
                                            ui.label(
                                                RichText::new("present")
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
                                                RichText::new("(not present)")
                                                    .monospace()
                                                    .size(11.0)
                                                    .color(TEXT_DIM),
                                            );
                                        }
                                    });
                                    if let Some((lbl, bg_t, bd_t, fg_t)) = tag_opt {
                                        rect_tag(ui, lbl, bg_t, bd_t, fg_t);
                                    }
                                });
                            });
                    }
                } else {
                    ui.label(RichText::new("No game folder selected.").color(TEXT_MUTED));
                }

                ui.add_space(9.0);
                subtle_divider(ui);
                ui.add_space(7.0);
                if ui
                    .checkbox(
                        &mut self.prefs.allow_unverified_game,
                        "Allow installing on unverified PRBF2.exe / RendDX9.dll builds (advanced)",
                    )
                    .changed()
                {
                    self.prefs.save();
                }
            },
        );
        if open_game_folder {
            let _ = open::that(self.game_dir_path());
        }

        ui.add_space(10.0);

        // Log preview box
        section_box(
            ui,
            "Runtime Log Preview",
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
                        .selectable_value(&mut self.log_view, LogView::Loader, LOADER_LOG_FILE_NAME)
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
                        if retro_button(ui, "Copy Full Log", Vec2::new(92.0, 22.0), true, false)
                            .clicked()
                        {
                            let to_copy = if self.log_full.is_empty() {
                                self.log_preview.clone()
                            } else {
                                self.log_full.clone()
                            };
                            ui.ctx().copy_text(to_copy);
                            self.status_banner = Some((
                                ACCENT_GREEN,
                                "Copied full log to clipboard.".to_string(),
                            ));
                        }
                        if retro_button(ui, "Refresh", Vec2::new(62.0, 22.0), true, false).clicked()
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
        section_box(
            ui,
            "Linux / Wine / Proton DLL Override Helper",
            Some("Set Steam/Proton launch option or patch user.reg"),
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
                                    if retro_button(ui, "Copy", Vec2::new(50.0, 21.0), true, false)
                                        .clicked()
                                    {
                                        ui.ctx().copy_text(snippet.to_string());
                                        self.status_banner = Some((
                                            ACCENT_GREEN,
                                            "Copied Steam/Proton launch option.".to_string(),
                                        ));
                                    }
                                },
                            );
                        });
                    });

                ui.add_space(8.0);
                ui.horizontal(|ui| {
                    ui.label(
                        RichText::new("WINEPREFIX ::")
                            .family(mono_semibold_family())
                            .size(11.0)
                            .color(ACCENT_GOLD),
                    );
                    let reserve = if self.discovered_prefixes.is_empty() {
                        90.0
                    } else {
                        182.0
                    };
                    let w = (ui.available_width() - reserve).max(160.0);
                    if ui
                        .add(
                            egui::TextEdit::singleline(&mut self.prefs.wine_prefix)
                                .font(egui::TextStyle::Monospace)
                                .desired_width(w)
                                .hint_text("Folder containing user.reg"),
                        )
                        .changed()
                    {
                        self.prefs.save();
                    }
                    if retro_button(ui, "Browse...", Vec2::new(72.0, 23.0), true, false).clicked() {
                        if let Some(dir) = rfd::FileDialog::new()
                            .set_title("Select Wine/Proton prefix folder (containing user.reg)")
                            .pick_folder()
                        {
                            self.prefs.wine_prefix = dir.to_string_lossy().into_owned();
                            self.prefs.save();
                        }
                    }
                    if !self.discovered_prefixes.is_empty() {
                        egui::ComboBox::from_id_salt("wine_pfx_combo")
                            .selected_text("Detected")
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
                            rect_tag(
                                ui,
                                "user.reg: d3d9=native,builtin OK",
                                GREEN_BG,
                                GREEN_BD,
                                ACCENT_GREEN,
                            );
                        }
                        WineOverrideStatus::Missing => {
                            rect_tag(
                                ui,
                                "user.reg: d3d9 override missing",
                                AMBER_BG,
                                AMBER_BD,
                                ACCENT_GOLD,
                            );
                            if gold_cta_button(
                                ui,
                                "Add d3d9=native,builtin to user.reg",
                                Vec2::new(210.0, 23.0),
                                true,
                            )
                            .clicked()
                            {
                                match apply_d3d9_override(&pfx_path) {
                                    Ok(msg) => {
                                        self.push_log(msg.clone());
                                        self.status_banner = Some((ACCENT_GREEN, msg));
                                    }
                                    Err(e) => {
                                        self.status_banner = Some((ACCENT_RED, e));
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
                                "Set to native,builtin",
                                Vec2::new(146.0, 23.0),
                                true,
                            )
                            .clicked()
                            {
                                match apply_d3d9_override(&pfx_path) {
                                    Ok(msg) => {
                                        self.push_log(msg.clone());
                                        self.status_banner = Some((ACCENT_GREEN, msg));
                                    }
                                    Err(e) => {
                                        self.status_banner = Some((ACCENT_RED, e));
                                    }
                                }
                            }
                        }
                        WineOverrideStatus::UserRegNotFound => {
                            rect_tag(
                                ui,
                                "user.reg not found in selected prefix",
                                RED_BG,
                                RED_BD,
                                ACCENT_RED,
                            );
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

    // Classic dark-olive solid scrollbar (fixes blinding white foreground_color thumb)
    style.spacing.scroll = egui::style::ScrollStyle::solid();
    style.spacing.scroll.bar_width = 9.0;
    style.spacing.scroll.bar_inner_margin = 4.0;
    style.spacing.scroll.bar_outer_margin = 0.0;
    style.spacing.scroll.foreground_color = false;

    // Crisp integer typography scale across TextEdit, ComboBox, Checkbox, RadioButton
    style.text_styles.insert(
        egui::TextStyle::Body,
        egui::FontId::proportional(12.0),
    );
    style.text_styles.insert(
        egui::TextStyle::Button,
        egui::FontId::proportional(12.0),
    );
    style.text_styles.insert(
        egui::TextStyle::Monospace,
        egui::FontId::monospace(11.0),
    );
    style.text_styles.insert(
        egui::TextStyle::Small,
        egui::FontId::proportional(10.0),
    );
    style.text_styles.insert(
        egui::TextStyle::Heading,
        egui::FontId::new(15.0, semibold_family()),
    );

    let mut visuals = egui::Visuals::dark();
    visuals.text_options.font_hinting = true;
    visuals.text_options.subpixel_binning = false;
    // Linear coverage (gamma = 1.0, matching FreeType/Cairo/Firefox) instead of egui's
    // dark-mode `2c - c^2` boost which bloats AA fringes by +50-75% on dark backgrounds.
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

    // Muted olive handle/widget fill so scrollbar thumb & buttons match site/index.html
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

fn paint_banner_status_box(
    ui: &mut egui::Ui,
    target_val: &str,
    target_col: Color32,
    rel_val: &str,
    rel_col: Color32,
) {
    let mono = egui::FontId::monospace(11.0);
    let mono_b = egui::FontId::new(11.0, mono_semibold_family());
    let (g_t_lbl, g_t_val, g_r_lbl, g_r_val, g_r_tail) = ui.ctx().fonts_mut(|f| {
        (
            f.layout_no_wrap("TARGET: ".to_string(), mono.clone(), TEXT_MUTED),
            f.layout_no_wrap(target_val.to_string(), mono_b.clone(), target_col),
            f.layout_no_wrap("RELEASE: ".to_string(), mono.clone(), TEXT_MUTED),
            f.layout_no_wrap(rel_val.to_string(), mono_b, rel_col),
            f.layout_no_wrap(" · 100% MP-SAFE".to_string(), mono, TEXT_MUTED),
        )
    });

    let line1_w = g_t_lbl.size().x + g_t_val.size().x;
    let line2_w = g_r_lbl.size().x + g_r_val.size().x + g_r_tail.size().x;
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
        // Right-aligned lines inside the tight status readout box (matches site/index.html .status-box)
        let y1 = (rect.top() + pad_y).round();
        let x1 = (rect.right() - pad_x - line1_w).round();
        let w_tl = g_t_lbl.size().x;
        p.galley(egui::pos2(x1, y1), g_t_lbl, TEXT_MUTED);
        p.galley(egui::pos2((x1 + w_tl).round(), y1), g_t_val, target_col);

        let y2 = (y1 + line_h + gap_y).round();
        let x2 = (rect.right() - pad_x - line2_w).round();
        let w_rl = g_r_lbl.size().x;
        let w_rv = g_r_val.size().x;
        p.galley(egui::pos2(x2, y2), g_r_lbl, TEXT_MUTED);
        p.galley(egui::pos2((x2 + w_rl).round(), y2), g_r_val, rel_col);
        p.galley(egui::pos2((x2 + w_rl + w_rv).round(), y2), g_r_tail, TEXT_MUTED);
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
    // Ultra-subtle +3 RGB 1px horizontal stripes matching site/index.html rgba(255,255,255,0.016)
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
    let desired = Vec2::new(
        (galley.size().x + 20.0).max(min_size.x).ceil(),
        (galley.size().y + 10.0).max(min_size.y).ceil(),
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
    let desired = Vec2::new(
        (galley.size().x + 16.0).max(min_size.x).ceil(),
        (galley.size().y + 8.0).max(min_size.y).ceil(),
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
                egui::Rect::from_min_max(rect.left_top(), egui::pos2(rect.right(), rect.top() + 2.0)),
                CornerRadius::ZERO,
                ACCENT_GOLD,
            );
            p.line_segment([r.left_top(), r.left_bottom()], Stroke::new(1.0_f32, BORDER_STRONG));
            p.line_segment(
                [r.right_top(), r.right_bottom()],
                Stroke::new(1.0_f32, Color32::from_rgb(58, 67, 59)),
            );
        } else {
            p.line_segment([r.left_top(), r.right_top()], Stroke::new(1.0_f32, BORDER_SUBTLE));
            p.line_segment([r.left_top(), r.left_bottom()], Stroke::new(1.0_f32, BORDER_SUBTLE));
            p.line_segment([r.right_top(), r.right_bottom()], Stroke::new(1.0_f32, BORDER_SUBTLE));
        }

        let fg = if now_selected {
            ACCENT_GOLD
        } else if response.hovered() {
            TEXT_PRIMARY
        } else {
            TEXT_MUTED
        };
        let text_pos = egui::pos2(
            (rect.left() + 11.0).round(),
            (rect.center().y - galley.size().y * 0.5 + 1.0).round(),
        );
        p.galley(text_pos, galley, fg);

        if let Some(dot_col) = badge_color {
            let dot_rect = egui::Rect::from_center_size(
                egui::pos2((rect.right() - 10.0).round(), (rect.center().y + 1.0).round()),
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
    let outer = egui::Frame::NONE
        .fill(BG_CARD)
        .corner_radius(CornerRadius::ZERO)
        .stroke(Stroke::new(1.0_f32, BORDER_SUBTLE))
        .inner_margin(egui::Margin::ZERO)
        .show(ui, |ui| {
            ui.set_width(ui.available_width());

            let bg_shape = ui.painter().add(egui::Shape::Noop);
            let head_resp = egui::Frame::NONE
                .inner_margin(egui::Margin::symmetric(10, 6))
                .show(ui, |ui| {
                    ui.set_width(ui.available_width());
                    ui.horizontal(|ui| {
                        ui.label(
                            RichText::new(format!(":: {}", title.to_uppercase()))
                                .size(11.0)
                                .family(semibold_family())
                                .color(ACCENT_GOLD),
                        );
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            add_header_action(ui);
                            if let Some(sub) = subtitle {
                                ui.add(
                                    egui::Label::new(
                                        RichText::new(sub).size(11.0).color(TEXT_MUTED),
                                    )
                                    .truncate(),
                                );
                            }
                        });
                    });
                });
            let hr = head_resp.response.rect;
            let mut mesh = egui::epaint::Mesh::default();
            let uv = egui::epaint::WHITE_UV;
            mesh.vertices.push(egui::epaint::Vertex { pos: hr.left_top(), uv, color: BG_BOX_HEAD_TOP });
            mesh.vertices.push(egui::epaint::Vertex { pos: hr.right_top(), uv, color: BG_BOX_HEAD_TOP });
            mesh.vertices.push(egui::epaint::Vertex { pos: hr.right_bottom(), uv, color: BG_BOX_HEAD_BOT });
            mesh.vertices.push(egui::epaint::Vertex { pos: hr.left_bottom(), uv, color: BG_BOX_HEAD_BOT });
            mesh.indices.extend_from_slice(&[0, 1, 2, 0, 2, 3]);
            ui.painter().set(bg_shape, egui::Shape::mesh(mesh));
            ui.painter().line_segment(
                [egui::pos2(hr.left(), hr.bottom() - 0.5), egui::pos2(hr.right(), hr.bottom() - 0.5)],
                Stroke::new(1.0_f32, BORDER_SUBTLE),
            );

            egui::Frame::NONE
                .inner_margin(egui::Margin::symmetric(12, 10))
                .show(ui, |ui| {
                    ui.set_width(ui.available_width());
                    add_body(ui);
                });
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

fn rect_tag(ui: &mut egui::Ui, text: &str, bg: Color32, border: Color32, fg: Color32) -> egui::Response {
    let font_id = egui::FontId::new(11.0, mono_semibold_family());
    let galley = ui
        .ctx()
        .fonts_mut(|f| f.layout_no_wrap(text.to_string(), font_id, fg));
    let desired = Vec2::new((galley.size().x + 12.0).ceil(), (galley.size().y + 5.0).ceil());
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
    let desired = Vec2::new((galley.size().x + 10.0).ceil(), (galley.size().y + 3.0).ceil());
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
    h: &ComponentHealth,
) -> (String, Color32, Color32, Color32, &'static str, bool, bool) {
    match h {
        ComponentHealth::NotInstalled => (
            "NOT INSTALLED".to_string(),
            BG_INSET,
            BORDER_SUBTLE,
            TEXT_MUTED,
            "Install",
            false,
            true,
        ),
        ComponentHealth::UpToDate { version } => (
            format!("UP TO DATE · v{}", version),
            GREEN_BG,
            GREEN_BD,
            ACCENT_GREEN,
            "Reinstall",
            true,
            false,
        ),
        ComponentHealth::UpdateAvailable {
            installed,
            available,
        } => {
            let text = if installed == available {
                format!("UPDATE · v{} (new build)", installed)
            } else {
                format!("UPDATE · v{} -> v{}", installed, available)
            };
            (text, BLUE_BG, BLUE_BD, ACCENT_BLUE, "Update", true, true)
        }
        ComponentHealth::ModifiedExternally { version, details } => (
            format!("MODIFIED · v{} ({})", version, details),
            AMBER_BG,
            AMBER_BD,
            ACCENT_GOLD,
            "Repair",
            true,
            true,
        ),
        ComponentHealth::Unmanaged { .. } => (
            "MANUAL INSTALL".to_string(),
            AMBER_BG,
            AMBER_BD,
            ACCENT_GOLD,
            "Adopt",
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
            let buttons_w = 186.0;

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
                        Vec2::new(92.0, 25.0),
                        secondary_enabled,
                        true,
                    )
                    .clicked()
                    {
                        *out_secondary = true;
                    }
                    if primary_emphasized && primary_enabled {
                        if gold_cta_button(ui, primary_label, Vec2::new(82.0, 25.0), true).clicked()
                        {
                            *out_primary = true;
                        }
                    } else if retro_button(
                        ui,
                        primary_label,
                        Vec2::new(82.0, 25.0),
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

/// Option 1 tactile [ ON | OFF ] hardware rocker switch (replaces rounded iOS toggle)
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
                if *on { Color32::from_rgb(26, 36, 28) } else { Color32::TRANSPARENT },
                TEXT_DIM,
                if !*on { Color32::from_rgb(33, 29, 27) } else { Color32::TRANSPARENT },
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
            [egui::pos2(mid_x, rect.top() + 1.0), egui::pos2(mid_x, rect.bottom() - 1.0)],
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

fn matches_filter(query: &str, title: &str, desc: &str, ini_key: &str) -> bool {
    let q = query.trim();
    if q.is_empty() {
        return true;
    }
    let ql = q.to_ascii_lowercase();
    title.to_ascii_lowercase().contains(&ql)
        || desc.to_ascii_lowercase().contains(&ql)
        || ini_key.to_ascii_lowercase().contains(&ql)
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
                ui.add(
                    egui::Label::new(RichText::new(desc).size(12.0).color(TEXT_MUTED)).wrap(),
                );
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
