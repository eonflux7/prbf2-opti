use eframe::egui::{self, Color32, RichText, Rounding, Stroke, Vec2};
use std::path::{Path, PathBuf};
use std::sync::mpsc::{self, Receiver, Sender};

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

// Palette tokens
const BG_CHROME: Color32 = Color32::from_rgb(16, 20, 26);
const BG_CANVAS: Color32 = Color32::from_rgb(22, 27, 34);
const BG_CARD: Color32 = Color32::from_rgb(29, 35, 45);
const BG_SUBCARD: Color32 = Color32::from_rgb(23, 28, 36);
const BG_CODE: Color32 = Color32::from_rgb(17, 21, 28);
const BORDER_SUBTLE: Color32 = Color32::from_rgb(46, 55, 70);
const BORDER_STRONG: Color32 = Color32::from_rgb(62, 74, 94);

const TEXT_PRIMARY: Color32 = Color32::from_rgb(235, 240, 248);
const TEXT_SECONDARY: Color32 = Color32::from_rgb(168, 180, 198);
const TEXT_MUTED: Color32 = Color32::from_rgb(134, 147, 166);
const TEXT_DIM: Color32 = Color32::from_rgb(106, 118, 136);

const ACCENT_BLUE: Color32 = Color32::from_rgb(49, 124, 214);
const ACCENT_CYAN: Color32 = Color32::from_rgb(56, 168, 212);
const ACCENT_TEAL: Color32 = Color32::from_rgb(46, 152, 126);
const ACCENT_PURPLE: Color32 = Color32::from_rgb(138, 102, 208);
const ACCENT_AMBER: Color32 = Color32::from_rgb(196, 134, 38);
const ACCENT_GREEN: Color32 = Color32::from_rgb(76, 194, 128);
const ACCENT_RED: Color32 = Color32::from_rgb(224, 96, 96);
const ACCENT_SLATE: Color32 = Color32::from_rgb(112, 134, 164);

const RIGHT_CONTROL_W: f32 = 204.0;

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

    fonts.font_data.insert(
        FONT_INTER_REGULAR.to_owned(),
        egui::FontData::from_static(include_bytes!("../assets/fonts/Inter-Regular.ttf")),
    );
    fonts.font_data.insert(
        FONT_INTER_SEMIBOLD.to_owned(),
        egui::FontData::from_static(include_bytes!("../assets/fonts/Inter-SemiBold.ttf")),
    );
    fonts.font_data.insert(
        FONT_PLEX_MONO_REGULAR.to_owned(),
        egui::FontData::from_static(include_bytes!("../assets/fonts/IBMPlexMono-Regular.ttf")),
    );
    fonts.font_data.insert(
        FONT_PLEX_MONO_SEMIBOLD.to_owned(),
        egui::FontData::from_static(include_bytes!("../assets/fonts/IBMPlexMono-SemiBold.ttf")),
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
            Self::All => "All",
            Self::Graphics => "Graphics",
            Self::Audio => "Audio",
            Self::Input => "Input",
            Self::Network => "Network",
            Self::Bugfixes => "Bugfixes",
        }
    }

    fn accent(self) -> Color32 {
        match self {
            Self::All => ACCENT_BLUE,
            Self::Graphics => ACCENT_CYAN,
            Self::Audio => ACCENT_PURPLE,
            Self::Input => ACCENT_TEAL,
            Self::Network => ACCENT_AMBER,
            Self::Bugfixes => ACCENT_SLATE,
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
    InstallFinished {
        result: Result<Vec<String>, String>,
        reset_components: InstallComponents,
    },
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

    qol_cfg: PrQolConfig,
    qol_dirty: bool,
    qol_loaded_from: Option<PathBuf>,

    log_view: LogView,
    log_preview: String,
    log_full: String,
    log_source_note: String,
    crash_log_present: bool,
    activity_log: Vec<String>,
    status_banner: Option<(Color32, String)>,

    purge_config_on_uninstall: bool,
    reset_configs_on_update: bool,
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
            qol_cfg: PrQolConfig::recommended(),
            qol_dirty: false,
            qol_loaded_from: None,
            log_view: LogView::Opti,
            log_preview: String::new(),
            log_full: String::new(),
            log_source_note: String::new(),
            crash_log_present: false,
            activity_log: Vec::new(),
            status_banner: None,
            purge_config_on_uninstall: false,
            reset_configs_on_update: false,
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
        let reset_configs = self.reset_configs_on_update;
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
            let mut reset_components = InstallComponents {
                opti: false,
                qol: false,
                openal: false,
            };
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
                let lines = install_components(
                    &game_dir,
                    &payload,
                    effective,
                    &manifest.compatible_targets,
                    allow_unverified,
                    reset_configs,
                )?;
                if reset_configs {
                    reset_components = effective;
                }
                Ok(lines)
            })();
            let _ = tx.send(WorkerMsg::InstallFinished {
                result: res,
                reset_components,
            });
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
                WorkerMsg::InstallFinished {
                    result: Ok(lines),
                    reset_components,
                } => {
                    for l in lines {
                        self.push_log(l);
                    }
                    let did_reset = reset_components.opti || reset_components.qol;
                    if reset_components.opti {
                        self.ini_dirty = false;
                    }
                    if reset_components.qol {
                        self.qol_dirty = false;
                    }
                    if did_reset {
                        self.reset_configs_on_update = false;
                        self.status_banner = Some((
                            ACCENT_GREEN,
                            "Runtime DLLs installed and config(s) reset to defaults.".to_string(),
                        ));
                    } else {
                        self.status_banner = Some((
                            ACCENT_GREEN,
                            "Runtime DLLs installed successfully.".to_string(),
                        ));
                    }
                    // Reload .ini files (preserves unsaved edits unless reset was requested).
                    self.refresh_local_state();
                }
                WorkerMsg::InstallFinished {
                    result: Err(e), ..
                } => {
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
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        self.poll_worker(ctx);
        if self.busy.is_some() {
            ctx.request_repaint();
        }

        // Ctrl+S saves active config tab
        if ctx.input(|i| i.modifiers.command && i.key_pressed(egui::Key::S)) {
            match self.tab {
                Tab::Settings => self.save_opti_ini(),
                Tab::Qol => self.save_qol_ini(),
                _ => {}
            }
        }

        // Top header bar
        egui::TopBottomPanel::top("header_panel")
            .frame(
                egui::Frame::none()
                    .fill(BG_CHROME)
                    .stroke(Stroke::new(1.0_f32, Color32::from_rgb(34, 41, 52)))
                    .inner_margin(egui::Margin {
                        left: 16.0,
                        right: 16.0,
                        top: 12.0,
                        bottom: 10.0,
                    }),
            )
            .show(ctx, |ui| {
                // Title row
                ui.horizontal(|ui| {
                    // Brand emblem (crisp nearest-neighbor pixel art dog tags)
                    ui.add(
                        egui::Image::new(&self.logo_tex)
                            .fit_to_exact_size(Vec2::splat(30.0)),
                    );
                    ui.add_space(2.0);
                    ui.label(
                        RichText::new(APP_NAME)
                            .size(17.5)
                            .family(semibold_family())
                            .color(TEXT_PRIMARY),
                    );
                    pill_tag(ui, &format!("v{}", APP_VERSION), Color32::from_rgb(30, 37, 48), TEXT_MUTED);

                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        let checking = self.busy.is_some();
                        if ui
                            .add_enabled(
                                !checking,
                                egui::Button::new("Check Updates")
                                    .min_size(Vec2::new(106.0, 26.0)),
                            )
                            .clicked()
                        {
                            self.trigger_check_updates(false);
                        }
                        if ui
                            .add_enabled(
                                !checking,
                                egui::Button::new("Rescan").min_size(Vec2::new(68.0, 26.0)),
                            )
                            .clicked()
                        {
                            self.discovered_dirs = discover_pr_installs();
                            self.discovered_prefixes = discover_wine_prefixes();
                            self.refresh_local_state();
                        }
                    });
                });

                ui.add_space(8.0);

                // Game directory picker bar
                ui.horizontal(|ui| {
                    ui.label(
                        RichText::new("PR:BF2 Folder")
                            .size(12.5)
                            .family(semibold_family())
                            .color(TEXT_SECONDARY),
                    );
                    let right_reserve = if self.discovered_dirs.is_empty() {
                        92.0
                    } else {
                        190.0
                    };
                    let edit_w = (ui.available_width() - right_reserve).max(160.0);
                    let resp = ui.add(
                        egui::TextEdit::singleline(&mut self.prefs.game_dir)
                            .desired_width(edit_w)
                            .hint_text("Select folder containing PRBF2.exe and RendDX9.dll"),
                    );
                    if resp.changed() {
                        self.prefs.save();
                        self.refresh_local_state();
                    }
                    if ui
                        .add(egui::Button::new("Browse...").min_size(Vec2::new(78.0, 24.0)))
                        .clicked()
                    {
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
                            .width(90.0)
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
                });

                ui.add_space(10.0);

                // Primary navigation tabs
                let has_any_update = self.has_runtime_update_available()
                    || self.available_manager_update().is_some();
                let dirty_badge = Color32::from_rgb(245, 200, 108);
                let update_badge = Color32::from_rgb(122, 198, 255);
                ui.horizontal(|ui| {
                    ui.spacing_mut().item_spacing.x = 6.0;
                    nav_tab_button(
                        ui,
                        &mut self.tab,
                        Tab::Install,
                        "Install & Update",
                        if has_any_update {
                            Some(update_badge)
                        } else {
                            None
                        },
                    );
                    nav_tab_button(
                        ui,
                        &mut self.tab,
                        Tab::Settings,
                        "Opti (pr_opti.ini)",
                        if self.ini_dirty {
                            Some(dirty_badge)
                        } else {
                            None
                        },
                    );
                    nav_tab_button(
                        ui,
                        &mut self.tab,
                        Tab::Qol,
                        "QoL (pr_qol.ini)",
                        if self.qol_dirty {
                            Some(dirty_badge)
                        } else {
                            None
                        },
                    );
                    let diag_label = if cfg!(target_os = "linux") {
                        "Diagnostics & Linux"
                    } else {
                        "Diagnostics"
                    };
                    nav_tab_button(ui, &mut self.tab, Tab::Diagnostics, diag_label, None);

                    // Subtle right-side game status pill
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        if let Some(rep) = &self.report {
                            if let Some(label) = &rep.check.matched_version_label {
                                status_pill(ui, label, Color32::from_rgb(30, 88, 58), ACCENT_GREEN);
                            } else if rep.check.valid_dir {
                                status_pill(
                                    ui,
                                    "Unverified PR Binary",
                                    Color32::from_rgb(86, 62, 24),
                                    Color32::from_rgb(244, 194, 96),
                                );
                            } else {
                                status_pill(
                                    ui,
                                    "Invalid Folder",
                                    Color32::from_rgb(92, 34, 38),
                                    Color32::from_rgb(245, 130, 130),
                                );
                            }
                        }
                    });
                });
            });

        // Bottom status bar
        egui::TopBottomPanel::bottom("footer_panel")
            .frame(
                egui::Frame::none()
                    .fill(BG_CHROME)
                    .stroke(Stroke::new(1.0_f32, Color32::from_rgb(34, 41, 52)))
                    .inner_margin(egui::Margin::symmetric(16.0, 7.0)),
            )
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    if let Some(busy_msg) = &self.busy {
                        ui.spinner();
                        ui.label(
                            RichText::new(busy_msg)
                                .size(12.0)
                                .color(Color32::from_rgb(130, 190, 255)),
                        );
                    } else if let Some((color, msg)) = &self.status_banner {
                        ui.label(RichText::new(msg).size(12.0).color(*color));
                    } else {
                        ui.label(
                            RichText::new("Ready — 100% client-side runtime DLL manager")
                                .size(12.0)
                                .color(TEXT_MUTED),
                        );
                    }
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        if matches!(self.tab, Tab::Settings | Tab::Qol) {
                            ui.label(
                                RichText::new("Ctrl+S to save")
                                    .size(11.0)
                                    .color(TEXT_DIM),
                            );
                        }
                    });
                });
            });

        // Main content area
        egui::CentralPanel::default()
            .frame(
                egui::Frame::none()
                    .fill(BG_CANVAS)
                    .inner_margin(egui::Margin {
                        left: 16.0,
                        right: 16.0,
                        top: 12.0,
                        bottom: 12.0,
                    }),
            )
            .show(ctx, |ui| {
                // Optional manager self-update banner
                if let Some(mgr_update) = self.available_manager_update() {
                    full_width_card(ui, Color32::from_rgb(28, 42, 60), Color32::from_rgb(60, 102, 152), |ui| {
                        ui.horizontal(|ui| {
                            ui.label(
                                RichText::new(format!(
                                    "{} v{} is available (current: v{})",
                                    APP_NAME, mgr_update.version, APP_VERSION
                                ))
                                .family(semibold_family())
                                .color(Color32::from_rgb(148, 206, 255)),
                            );
                            ui.with_layout(
                                egui::Layout::right_to_left(egui::Align::Center),
                                |ui| {
                                    if ui
                                        .add_enabled(
                                            self.busy.is_none(),
                                            egui::Button::new(
                                                RichText::new("Update & Restart")
                                                    .family(semibold_family())
                                                    .color(Color32::WHITE),
                                            )
                                            .fill(ACCENT_BLUE),
                                        )
                                        .clicked()
                                    {
                                        self.trigger_self_update(mgr_update);
                                    }
                                },
                            );
                        });
                    });
                    ui.add_space(10.0);
                }

                // Sticky action/filter bar for Opti & QoL tabs so Save & category switches never scroll off
                match self.tab {
                    Tab::Settings => {
                        egui::Frame::none()
                            .inner_margin(egui::Margin {
                                left: 0.0,
                                right: 10.0,
                                top: 0.0,
                                bottom: 0.0,
                            })
                            .show(ui, |ui| {
                                ui.set_width(ui.available_width());
                                self.draw_opti_sticky_bar(ui);
                            });
                        ui.add_space(10.0);
                    }
                    Tab::Qol => {
                        egui::Frame::none()
                            .inner_margin(egui::Margin {
                                left: 0.0,
                                right: 10.0,
                                top: 0.0,
                                bottom: 0.0,
                            })
                            .show(ui, |ui| {
                                ui.set_width(ui.available_width());
                                self.draw_qol_sticky_bar(ui);
                            });
                        ui.add_space(10.0);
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
                        // Reserve right margin so scrollbar never touches card borders
                        egui::Frame::none()
                            .inner_margin(egui::Margin {
                                left: 0.0,
                                right: 10.0,
                                top: 0.0,
                                bottom: 6.0,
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

        section_card(
            ui,
            ACCENT_BLUE,
            "Runtime Components",
            Some("Install independently or all together. Stock files are backed up automatically."),
            |ui| {
                if !valid_dir {
                    callout_banner(
                        ui,
                        Color32::from_rgb(56, 34, 30),
                        Color32::from_rgb(138, 72, 58),
                        Color32::from_rgb(240, 168, 145),
                        "Select a valid Project Reality: BF2 folder above containing PRBF2.exe and RendDX9.dll.",
                    );
                    return;
                }

                // 1. PR Opti
                let (opti_txt, opti_bg, opti_fg, opti_btn, opti_installed, opti_pri) =
                    format_comp_status(&opti_health);
                let mut install_opti = false;
                let mut uninstall_opti = false;
                component_row(
                    ui,
                    ACCENT_BLUE,
                    "PR Opti (Performance)",
                    "pr_opti.dll — CPU/renderer parallelization, integrated thread-safe allocator & fast load times.",
                    &opti_txt,
                    opti_bg,
                    opti_fg,
                    opti_btn,
                    ACCENT_BLUE,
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

                ui.add_space(8.0);

                // 2. PR QoL
                let (qol_txt, qol_bg, qol_fg, qol_btn, qol_installed, qol_pri) =
                    format_comp_status(&qol_health);
                let mut install_qol = false;
                let mut uninstall_qol = false;
                component_row(
                    ui,
                    ACCENT_TEAL,
                    "PR QoL (Graphics, Audio & Retail Fixes)",
                    "pr_qol.dll — Raw Input, net interp, frame pacer, AF/MSAA/shadows, 3D audio & bugfixes.",
                    &qol_txt,
                    qol_bg,
                    qol_fg,
                    qol_btn,
                    ACCENT_TEAL,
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

                ui.add_space(8.0);

                // 3. OpenAL Soft
                let (oal_txt, oal_bg, oal_fg, oal_btn, oal_installed, oal_pri) =
                    format_comp_status(&openal_health);
                let oal_status_display = if !oal_installed && !openal_available {
                    "Not in release source".to_string()
                } else {
                    oal_txt
                };
                let oal_desc = if !oal_installed && !openal_available {
                    "BF2OpenAL.dll (OpenAL Soft 1.25.2 — cuts audio frametime spikes, adds HRTF & EAX 3/5) — build runtime/openal/build_openal.sh for local install."
                } else {
                    "BF2OpenAL.dll (OpenAL Soft 1.25.2 — cuts audio frametime spikes, adds EAX 3.0/5.0, binaural HRTF & hot-plug; backs up stock Creative DLL)."
                };
                let mut install_oal = false;
                let mut uninstall_oal = false;
                component_row(
                    ui,
                    ACCENT_PURPLE,
                    "OpenAL Soft 3D Audio + HRTF (Recommended)",
                    oal_desc,
                    &oal_status_display,
                    oal_bg,
                    oal_fg,
                    oal_btn,
                    ACCENT_PURPLE,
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
                            ui.add_space(8.0);
                            callout_banner(
                                ui,
                                Color32::from_rgb(24, 42, 62),
                                Color32::from_rgb(56, 102, 150),
                                Color32::from_rgb(168, 214, 255),
                                &format!("What's new in v{}: {}", m.version, notes),
                            );
                        }
                    }
                }

                // Third-party d3d9 chaining note
                if let Some(rep) = &self.report {
                    if rep.check.d3d9_chain_present {
                        ui.add_space(8.0);
                        callout_banner(
                            ui,
                            Color32::from_rgb(24, 40, 58),
                            Color32::from_rgb(52, 92, 134),
                            Color32::from_rgb(152, 200, 245),
                            "Chaining active: existing third-party d3d9.dll -> d3d9_chain.dll",
                        );
                    } else if rep.state.is_none()
                        && rep.check.d3d9_dll_sha256.is_some()
                        && !rep.check.d3d9_is_propti_loader
                    {
                        ui.add_space(8.0);
                        callout_banner(
                            ui,
                            Color32::from_rgb(54, 44, 24),
                            Color32::from_rgb(130, 100, 44),
                            Color32::from_rgb(240, 200, 118),
                            "Detected an existing third-party d3d9.dll (e.g. DXVK/ReShade). On install it will be preserved as d3d9_chain.dll and chained automatically.",
                        );
                    }
                }

                ui.add_space(10.0);
                subtle_divider(ui);
                ui.add_space(8.0);

                // Bulk actions row
                let any_installed = opti_installed || qol_installed || oal_installed;
                let all_up_to_date = matches!(opti_health, ComponentHealth::UpToDate { .. })
                    && (!qol_available || matches!(qol_health, ComponentHealth::UpToDate { .. }))
                    && (!openal_available
                        || matches!(openal_health, ComponentHealth::UpToDate { .. }));
                let all_enabled = can_act
                    && qol_available
                    && (!all_up_to_date || self.reset_configs_on_update);

                ui.horizontal(|ui| {
                    let all_label = match (openal_available, all_up_to_date && self.reset_configs_on_update) {
                        (true, true) => "Reinstall & Reset All",
                        (false, true) => "Reinstall & Reset Both",
                        (true, false) => "Install / Update All",
                        (false, false) => "Install / Update Both",
                    };
                    let (btn_fill, btn_fg) = if all_enabled {
                        (ACCENT_BLUE, Color32::WHITE)
                    } else {
                        (Color32::from_rgb(34, 40, 50), TEXT_DIM)
                    };
                    let all_btn = egui::Button::new(
                        RichText::new(all_label)
                            .family(semibold_family())
                            .color(btn_fg),
                    )
                    .fill(btn_fill)
                    .min_size(Vec2::new(152.0, 30.0));
                    if ui.add_enabled(all_enabled, all_btn).clicked() {
                        self.trigger_install(if openal_available {
                            InstallComponents::ALL
                        } else {
                            InstallComponents::BOTH
                        });
                    }

                    if all_up_to_date {
                        ui.add_space(4.0);
                        ui.label(
                            RichText::new("Up to date, installed.")
                                .size(12.5)
                                .family(semibold_family())
                                .color(ACCENT_GREEN),
                        );
                    }

                    ui.add_space(4.0);
                    let uninstall_all_btn = egui::Button::new("Uninstall All / Restore Stock")
                        .min_size(Vec2::new(178.0, 30.0));
                    if ui
                        .add_enabled(can_act && any_installed, uninstall_all_btn)
                        .clicked()
                    {
                        self.trigger_uninstall(InstallComponents::ALL);
                    }
                });
                ui.add_space(6.0);
                ui.horizontal_wrapped(|ui| {
                    ui.spacing_mut().item_spacing.x = 16.0;
                    ui.checkbox(
                        &mut self.reset_configs_on_update,
                        "Reset .ini to defaults on install/update",
                    )
                    .on_hover_text("Overwrite existing pr_opti.ini / pr_qol.ini for installed or updated components with the latest recommended defaults (clears automatically after install).");
                    ui.checkbox(
                        &mut self.purge_config_on_uninstall,
                        "Purge .ini / .log on uninstall",
                    )
                    .on_hover_text("Also delete pr_opti.ini, pr_qol.ini, and runtime .log files on uninstall.");
                });
            },
        );

        ui.add_space(10.0);

        // 2. Release Source card (collapsible by default in GitHub mode to keep the Install tab uncluttered)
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

        full_width_card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
            ui.horizontal(|ui| {
                let (rect, _) = ui.allocate_exact_size(Vec2::new(4.0, 16.0), egui::Sense::hover());
                ui.painter().rect_filled(rect, Rounding::same(2.0), ACCENT_SLATE);
                ui.label(
                    RichText::new("Update Source & Startup")
                        .size(14.5)
                        .family(semibold_family())
                        .color(TEXT_PRIMARY),
                );
                pill_tag(
                    ui,
                    &source_summary,
                    Color32::from_rgb(32, 39, 50),
                    TEXT_SECONDARY,
                );
                if let Some(ver) = &manifest_ver_pill {
                    pill_tag(
                        ui,
                        ver,
                        Color32::from_rgb(28, 48, 72),
                        Color32::from_rgb(138, 198, 255),
                    );
                }
                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    let toggle_lbl = if self.update_source_expanded {
                        "Hide"
                    } else {
                        "Configure"
                    };
                    if ui
                        .add(egui::Button::new(toggle_lbl).min_size(Vec2::new(72.0, 24.0)))
                        .clicked()
                    {
                        self.update_source_expanded = !self.update_source_expanded;
                    }
                });
            });

            if !self.update_source_expanded {
                if let Some(err) = &self.manifest_error {
                    ui.add_space(6.0);
                    callout_banner(
                        ui,
                        Color32::from_rgb(58, 28, 30),
                        Color32::from_rgb(136, 56, 60),
                        Color32::from_rgb(242, 148, 142),
                        err,
                    );
                }
                return;
            }

            ui.add_space(6.0);
            subtle_divider(ui);
            ui.add_space(6.0);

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
                        let w = (ui.available_width() - 126.0).max(160.0);
                        if ui
                            .add(
                                egui::TextEdit::singleline(&mut self.prefs.github_repo)
                                    .desired_width(w)
                                    .hint_text("owner/prbf2-opti"),
                            )
                            .changed()
                        {
                            self.prefs.save();
                        }
                        if ui.button("Open Releases").clicked() {
                            let _ =
                                open::that(github_releases_page_url(&self.prefs.github_repo));
                        }
                    });
                }
                SourceKind::LocalDir => {
                    ui.horizontal(|ui| {
                        ui.label(RichText::new("DLL Folder:").color(TEXT_SECONDARY));
                        let w = (ui.available_width() - 92.0).max(160.0);
                        if ui
                            .add(
                                egui::TextEdit::singleline(&mut self.prefs.local_dir)
                                    .desired_width(w)
                                    .hint_text("Path to runtime/build containing the DLLs"),
                            )
                            .changed()
                        {
                            self.prefs.save();
                        }
                        if ui
                            .add(egui::Button::new("Browse...").min_size(Vec2::new(78.0, 24.0)))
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
                        let w = (ui.available_width() - 92.0).max(160.0);
                        if ui
                            .add(
                                egui::TextEdit::singleline(&mut self.prefs.local_zip)
                                    .desired_width(w)
                                    .hint_text("Path to pr-opti-runtime-vX.Y.Z.zip"),
                            )
                            .changed()
                        {
                            self.prefs.save();
                        }
                        if ui
                            .add(egui::Button::new("Browse...").min_size(Vec2::new(78.0, 24.0)))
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
                        RichText::new("Available:")
                            .size(12.0)
                            .family(semibold_family())
                            .color(TEXT_SECONDARY),
                    );
                    pill_tag(
                        ui,
                        &format!("PR Opti v{}", m.version),
                        Color32::from_rgb(28, 48, 72),
                        Color32::from_rgb(138, 198, 255),
                    );
                    if let Some(qv) = m.effective_qol_version() {
                        pill_tag(
                            ui,
                            &format!("PR QoL v{}", qv),
                            Color32::from_rgb(24, 58, 52),
                            Color32::from_rgb(112, 224, 186),
                        );
                    }
                    if m.runtime.files.contains_key(DLL_BF2_OPENAL) {
                        pill_tag(
                            ui,
                            "OpenAL Soft v1.25.2",
                            Color32::from_rgb(44, 34, 68),
                            Color32::from_rgb(196, 166, 255),
                        );
                    }
                    if !m.released_at.is_empty() {
                        ui.label(
                            RichText::new(&m.released_at)
                                .size(11.5)
                                .color(TEXT_DIM),
                        );
                    }
                });
                if !m.notes.is_empty() {
                    ui.add_space(3.0);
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
                    callout_banner(
                        ui,
                        Color32::from_rgb(58, 28, 30),
                        Color32::from_rgb(136, 56, 60),
                        Color32::from_rgb(242, 148, 142),
                        err,
                    );
                }
            }
        });

        // 3. Activity log
        if !self.activity_log.is_empty() {
            ui.add_space(10.0);
            full_width_card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
                ui.horizontal(|ui| {
                    ui.label(
                        RichText::new("Activity Log")
                            .size(13.5)
                            .family(semibold_family())
                            .color(TEXT_PRIMARY),
                    );
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        if ui.small_button("Clear").clicked() {
                            self.activity_log.clear();
                        }
                    });
                });
                ui.add_space(6.0);
                egui::Frame::none()
                    .fill(BG_CODE)
                    .rounding(Rounding::same(5.0))
                    .stroke(Stroke::new(1.0_f32, Color32::from_rgb(36, 43, 54)))
                    .inner_margin(egui::Margin::symmetric(10.0, 8.0))
                    .show(ui, |ui| {
                        ui.set_width(ui.available_width());
                        for line in self.activity_log.iter().rev().take(8).rev() {
                            ui.add(
                                egui::Label::new(
                                    RichText::new(line)
                                        .monospace()
                                        .size(11.5)
                                        .color(TEXT_SECONDARY),
                                )
                                .wrap(),
                            );
                        }
                    });
            });
        }
    }

    // -----------------------------------------------------------------------
    // Opti (pr_opti.ini) Sticky Bar + Tab
    // -----------------------------------------------------------------------
    fn draw_opti_sticky_bar(&mut self, ui: &mut egui::Ui) {
        let valid_dir = self.valid_game_dir();
        full_width_card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
            ui.horizontal(|ui| {
                ui.label(
                    RichText::new("Presets")
                        .size(12.5)
                        .family(semibold_family())
                        .color(TEXT_SECONDARY),
                );
                if ui.button("Recommended").clicked() {
                    self.ini_cfg.apply_preset(ConfigPreset::Recommended);
                    self.ini_dirty = true;
                }
                if ui.button("Safe (Single-Thread)").clicked() {
                    self.ini_cfg.apply_preset(ConfigPreset::SafeSingleThread);
                    self.ini_dirty = true;
                }
                if ui.button("Load-Time Only").clicked() {
                    self.ini_cfg.apply_preset(ConfigPreset::LoadTimeOnly);
                    self.ini_dirty = true;
                }
                if ui.button("Disable All").clicked() {
                    self.ini_cfg.apply_preset(ConfigPreset::Disabled);
                    self.ini_dirty = true;
                }

                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    let save_btn = egui::Button::new(
                        RichText::new("Save pr_opti.ini")
                            .family(semibold_family())
                            .color(Color32::WHITE),
                    )
                    .fill(if self.ini_dirty {
                        ACCENT_BLUE
                    } else {
                        Color32::from_rgb(44, 88, 146)
                    })
                    .min_size(Vec2::new(118.0, 26.0));
                    if ui.add_enabled(valid_dir, save_btn).clicked() {
                        self.save_opti_ini();
                    }
                    if ui
                        .add_enabled(
                            valid_dir,
                            egui::Button::new("Reload").min_size(Vec2::new(62.0, 26.0)),
                        )
                        .clicked()
                    {
                        self.ini_dirty = false;
                        let dir = self.game_dir_path();
                        self.reload_ini_if_needed(&dir);
                    }
                    if self.ini_dirty {
                        status_pill(
                            ui,
                            "Unsaved",
                            Color32::from_rgb(82, 58, 22),
                            Color32::from_rgb(246, 196, 94),
                        );
                    }
                });
            });
        });
    }

    fn draw_settings_tab(&mut self, ui: &mut egui::Ui) {
        let mut changed = false;

        // Master switches
        section_card(
            ui,
            ACCENT_BLUE,
            "General",
            Some("Master runtime controls for pr_opti.dll. Changes take effect on next game launch."),
            |ui| {
                changed |= setting_toggle(
                    ui,
                    &mut self.ini_cfg.enabled,
                    "Enable PR Opti runtime hooks",
                    "Master switch for all CPU, renderer, and load-time hooks in pr_opti.dll.",
                    "enabled",
                );
                row_spacer(ui);
                changed |= setting_toggle(
                    ui,
                    &mut self.ini_cfg.log,
                    "Write startup & shutdown stats to pr_opti.log",
                    "Logs active hooks, hardware/overlay census, and load timings (rotates per session).",
                    "log",
                );
                row_spacer(ui);
                changed |= setting_toggle(
                    ui,
                    &mut self.ini_cfg.crash_dumps,
                    "Write crash report & minidump on unexpected crash",
                    "Captures pr_opti_crash.log + compact pr_opti_crash.dmp on CTD for troubleshooting.",
                    "crash_dumps",
                );
            },
        );

        ui.add_space(10.0);

        let master_enabled = self.ini_cfg.enabled;
        if !master_enabled {
            callout_banner(
                ui,
                Color32::from_rgb(56, 44, 24),
                Color32::from_rgb(130, 100, 44),
                Color32::from_rgb(240, 200, 118),
                "PR Opti master switch is disabled — the options below will not take effect until enabled.",
            );
            ui.add_space(10.0);
        }

        ui.add_enabled_ui(master_enabled, |ui| {
            // Tier 1
            section_card(
                ui,
                ACCENT_CYAN,
                "Tier 1 — Single-Threaded CPU Optimizations",
                Some("Safe algorithmic improvements with zero threading overhead."),
                |ui| {
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.cull,
                        "Occluder culling prep & flat plane arena",
                        "Flattens occluder plane storage for faster cache-friendly visibility tests.",
                        "cull",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.sim,
                        "Flat ObjectMgr / PhysicsNode / FrameInterp updates",
                        "Replaces pointer-chasing traversal in simulation and frame interpolation loops.",
                        "sim",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.light_fast,
                        "Fast-skip empty visible light gather",
                        "Skips redundant per-object dynamic light gather work when no lights are active.",
                        "light_fast",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.rashader,
                        "Direct D3D9 shader constant binding",
                        "Bypasses redundant wrapper indirection during renderer shader constant uploads.",
                        "rashader",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.instancing,
                        "D3D9 SM 3.0 hardware instancing (StaticMesh & OverGrowth)",
                        "Collapses repeated opaque static/foliage draws into single instanced draw calls (-62% to -72% DCs).",
                        "instancing",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.terrain,
                        "Terrain drawDetailPass & effect param dedup",
                        "Caches terrain effect techniques and deduplicates redundant parameter uploads.",
                        "terrain",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.hud_render,
                        "Fast HUD & split/cull node rendering",
                        "Optimizes per-frame Ref2, HudManager, SplitNode, and CullNode render paths.",
                        "hud_render",
                    );
                },
            );

            ui.add_space(10.0);

            // Tier 2 MT
            section_card(
                ui,
                ACCENT_TEAL,
                "Tier 2 — Worker-Thread Parallelization",
                Some("Distributes culling, draw enqueue, and audio/particles across worker threads (thread-safe allocator integrated at runtime)."),
                |ui| {
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.mt_cull,
                        "Parallel occluder culling",
                        "Splits scene occluder visibility checks across worker threads.",
                        "mt_cull",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.mt_enqueue,
                        "Parallel ObjectDrawer enqueue & queue merge",
                        "Builds per-worker draw lists in parallel and merges them before submission.",
                        "mt_enqueue",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.mt_overlap,
                        "Async ParticleMgr / BfSound overlap",
                        "Overlaps particle and sound frame updates with renderer work.",
                        "mt_overlap",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.mt_overgrowth,
                        "Parallel OverGrowth culling & StaticMesh enqueue",
                        "Parallelizes foliage/overgrowth culling and static mesh enqueue passes.",
                        "mt_overgrowth",
                    );
                    row_spacer(ui);
                    changed |= setting_slider_i32(
                        ui,
                        &mut self.ini_cfg.threads,
                        0..=16,
                        "Worker thread count",
                        "0 = auto (based on physical CPU cores, max 4); recommended for all CPUs.",
                        "threads",
                        "",
                    );
                },
            );

            ui.add_space(10.0);

            // Load-time L1-L8
            section_card(
                ui,
                ACCENT_AMBER,
                "Load-Time Optimizations",
                Some("100% client-side startup and map-load accelerators."),
                |ui| {
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.fast_gamespy_check,
                        "Bypass dead GameSpy availability timeout",
                        "Eliminates the startup stall waiting on deprecated GameSpy endpoints.",
                        "fast_gamespy_check",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.skip_first_shader_reload,
                        "Skip redundant first-load shader reload",
                        "Avoids compiling the full shader set twice during initial boot.",
                        "skip_first_shader_reload",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.single_read_cfx,
                        "Fix double-read .cfx shader cache bug",
                        "Reads each cached .cfx shader file once instead of twice per map load.",
                        "single_read_cfx",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.fast_archive_index,
                        "Unified O(1) archive hash index",
                        "Replaces linear ZIP archive scans with a single O(1) hash table lookup.",
                        "fast_archive_index",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.fast_console,
                        "Zero-alloc console parser & O(1) lookup",
                        "Speeds up parsing thousands of .con script commands during map load.",
                        "fast_console",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.tex_prefetch,
                        "Parallel ZIP asset inflate prefetch during load",
                        "Decompresses textures, meshes, and audio asynchronously ahead of upload.",
                        "tex_prefetch",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.fast_hud_init,
                        "O(1) HUD texture & NameTree cache",
                        "Eliminates quadratic HUD template and texture lookups at map start.",
                        "fast_hud_init",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.fast_cpu_probe,
                        "Fast startup CPU frequency probe",
                        "Shortens the 1000ms startup CPU MHz Sleep probe to 20ms (~1.0s saved).",
                        "fast_cpu_probe",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.shader_fx_cache,
                        "Persistent binary .fx shader cache",
                        "Caches compiled D3DX .fx shaders on disk to cut startup black screen by ~4.4s.",
                        "shader_fx_cache",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.fast_ui_tex_load,
                        "Fast Swiff/UI texture loader",
                        "Skips unnecessary CPU mipmap generation and dithering on UI textures (~1.2s saved).",
                        "fast_ui_tex_load",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.ini_cfg.deferred_shaders,
                        "Lazy deferred shader compile (opt-in)",
                        "Off by default to prevent mid-match shader compilation hitches.",
                        "deferred_shaders",
                    );
                },
            );
        });

        if changed {
            self.ini_dirty = true;
        }
    }

    // -----------------------------------------------------------------------
    // QoL (pr_qol.ini) Sticky Bar + Tab (Graphics & Audio cleanly separated!)
    // -----------------------------------------------------------------------
    fn draw_qol_sticky_bar(&mut self, ui: &mut egui::Ui) {
        let valid_dir = self.valid_game_dir();
        full_width_card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
            // Row 1: Presets + Save / Reload
            ui.horizontal(|ui| {
                ui.label(
                    RichText::new("Presets")
                        .size(12.5)
                        .family(semibold_family())
                        .color(TEXT_SECONDARY),
                );
                if ui.button("Recommended").clicked() {
                    self.qol_cfg.apply_preset(QolPreset::Recommended);
                    self.qol_dirty = true;
                }
                if ui.button("Bugfixes Only").clicked() {
                    self.qol_cfg.apply_preset(QolPreset::BugfixesOnly);
                    self.qol_dirty = true;
                }
                if ui.button("Disable All").clicked() {
                    self.qol_cfg.apply_preset(QolPreset::Disabled);
                    self.qol_dirty = true;
                }

                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    let save_btn = egui::Button::new(
                        RichText::new("Save pr_qol.ini")
                            .family(semibold_family())
                            .color(Color32::WHITE),
                    )
                    .fill(if self.qol_dirty {
                        ACCENT_BLUE
                    } else {
                        Color32::from_rgb(44, 88, 146)
                    })
                    .min_size(Vec2::new(118.0, 26.0));
                    if ui.add_enabled(valid_dir, save_btn).clicked() {
                        self.save_qol_ini();
                    }
                    if ui
                        .add_enabled(
                            valid_dir,
                            egui::Button::new("Reload").min_size(Vec2::new(62.0, 26.0)),
                        )
                        .clicked()
                    {
                        self.qol_dirty = false;
                        let dir = self.game_dir_path();
                        self.reload_qol_if_needed(&dir);
                    }
                    if self.qol_dirty {
                        status_pill(
                            ui,
                            "Unsaved",
                            Color32::from_rgb(82, 58, 22),
                            Color32::from_rgb(246, 196, 94),
                        );
                    }
                });
            });

            ui.add_space(8.0);
            subtle_divider(ui);
            ui.add_space(7.0);

            // Row 2: Section filter pills (Graphics & Audio clearly separated!)
            ui.horizontal_wrapped(|ui| {
                ui.spacing_mut().item_spacing.x = 6.0;
                ui.label(
                    RichText::new("Section")
                        .size(12.0)
                        .family(semibold_family())
                        .color(TEXT_MUTED),
                );
                for cat in QolCategory::ALL {
                    let selected = self.qol_cat == cat;
                    let fill = if selected {
                        cat.accent()
                    } else {
                        BG_SUBCARD
                    };
                    let text_col = if selected {
                        Color32::WHITE
                    } else {
                        TEXT_SECONDARY
                    };
                    let stroke = if selected {
                        Stroke::new(1.0_f32, cat.accent())
                    } else {
                        Stroke::new(1.0_f32, BORDER_SUBTLE)
                    };
                    let btn = egui::Button::new(
                        RichText::new(cat.label())
                            .size(12.0)
                            .family(semibold_family())
                            .color(text_col),
                    )
                    .fill(fill)
                    .stroke(stroke)
                    .rounding(Rounding::same(12.0))
                    .min_size(Vec2::new(0.0, 24.0));
                    if ui.add(btn).clicked() {
                        self.qol_cat = cat;
                    }
                }
            });
        });
    }

    fn draw_qol_tab(&mut self, ui: &mut egui::Ui) {
        let mut changed = false;
        let show_all = self.qol_cat == QolCategory::All;

        // General card shown in All view
        if show_all {
            section_card(
                ui,
                ACCENT_BLUE,
                "General",
                Some("Master controls for pr_qol.dll. Changes take effect on next game launch."),
                |ui| {
                    changed |= setting_toggle(
                        ui,
                        &mut self.qol_cfg.enabled,
                        "Enable PR QoL hooks",
                        "Master switch for all Graphics, Audio, Input, Network, and Bugfix hooks.",
                        "enabled",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.qol_cfg.log,
                        "Write hook status & telemetry to pr_qol.log",
                        "Records detected modules, OpenAL parity stats, and active fixes (rotates per session).",
                        "log",
                    );
                    row_spacer(ui);
                    changed |= setting_toggle(
                        ui,
                        &mut self.qol_cfg.crash_dumps,
                        "Write crash report & minidump on unexpected crash",
                        "Captures pr_opti_crash.log + compact pr_opti_crash.dmp on CTD for troubleshooting.",
                        "crash_dumps",
                    );
                },
            );
            ui.add_space(10.0);
        }

        let master_enabled = self.qol_cfg.enabled;
        if !master_enabled {
            callout_banner(
                ui,
                Color32::from_rgb(56, 44, 24),
                Color32::from_rgb(130, 100, 44),
                Color32::from_rgb(240, 200, 118),
                "PR QoL master switch is disabled — enable it in All -> General for changes to take effect.",
            );
            ui.add_space(10.0);
        }

        let mut switch_to_install = false;

        ui.add_enabled_ui(master_enabled, |ui| {
            // 1. GRAPHICS & DISPLAY (cleanly separated from Audio)
            if show_all || self.qol_cat == QolCategory::Graphics {
                section_card(
                    ui,
                    ACCENT_CYAN,
                    "Graphics & Visual Fidelity",
                    Some("World texture filtering, MSAA alpha-to-coverage, sun shadow quality, and ultrawide projection."),
                    |ui| {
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

                        if self.qol_cfg.anisotropy >= 2 {
                            row_spacer(ui);
                            changed |= setting_slider_f32(
                                ui,
                                &mut self.qol_cfg.aniso_lod_bias,
                                -1.0..=0.0,
                                "Texture mipmap LOD bias",
                                "0.00 = stock mip selection; -0.25 to -0.50 yields crisper ground & road detail.",
                                "aniso_lod_bias",
                            );
                        }

                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.msaa_atoc,
                            "MSAA Alpha-to-Coverage & AMD/Intel vendor fix",
                            "Smooths chain-link fences, wires, and foliage cutouts under MSAA on all GPUs.",
                            "msaa_atoc",
                        );

                        row_spacer(ui);
                        let sm_label = match self.qol_cfg.shadow_map_size {
                            0 => "Stock (1024px)".to_string(),
                            1024 => "1024px".to_string(),
                            2048 => "2048px (Recommended)".to_string(),
                            4096 => "4096px (Ultra)".to_string(),
                            n => format!("{}px", n),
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

                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.shadow_stabilize,
                            "World-space texel-snapped sun shadows",
                            "Eliminates shimmering and edge-crawling on dynamic sun shadows while moving.",
                            "shadow_stabilize",
                        );

                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.ultrawide_fov,
                            "Ultrawide Hor+ FOV beyond 16:9",
                            "Expands horizontal FOV cleanly on 21:9 and 32:9 monitors without vertical crop.",
                            "ultrawide_fov",
                        );
                    },
                );

                ui.add_space(10.0);

                section_card(
                    ui,
                    ACCENT_CYAN,
                    "Display Latency & Frame Pacing",
                    Some("Precision frame-time pacing, FPS limits, and GPU render-ahead queue control."),
                    |ui| {
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.frame_pacer,
                            "Hybrid WaitableTimer + QPC frame pacer",
                            "Replaces coarse engine sleep with low-jitter pacing and polite GPU fence waits.",
                            "frame_pacer",
                        );
                        row_spacer(ui);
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
                                        changed |= ui
                                            .selectable_value(
                                                &mut self.qol_cfg.pacer_mode,
                                                0,
                                                "Fixed (Default)",
                                            )
                                            .changed();
                                        changed |= ui
                                            .selectable_value(
                                                &mut self.qol_cfg.pacer_mode,
                                                1,
                                                "Reflex (GPU Anti-Bloat)",
                                            )
                                            .changed();
                                        changed |= ui
                                            .selectable_value(
                                                &mut self.qol_cfg.pacer_mode,
                                                2,
                                                "Latent VSync (DWM VBlank)",
                                            )
                                            .changed();
                                    });
                            },
                        );
                        row_spacer(ui);
                        changed |= setting_slider_i32(
                            ui,
                            &mut self.qol_cfg.fps_cap_game,
                            0..=300,
                            "In-game FPS cap",
                            "0 = use engine lockFPS; set to monitor refresh or preferred cap.",
                            "fps_cap_game",
                            " FPS",
                        );
                        row_spacer(ui);
                        changed |= setting_slider_i32(
                            ui,
                            &mut self.qol_cfg.fps_cap_menu,
                            0..=240,
                            "Menu FPS cap",
                            "0 = uncapped; limits GPU power and coil whine in main/spawn menus.",
                            "fps_cap_menu",
                            " FPS",
                        );
                        row_spacer(ui);
                        changed |= setting_slider_i32(
                            ui,
                            &mut self.qol_cfg.fps_cap_unfocused,
                            0..=120,
                            "Unfocused / Alt-Tab FPS cap",
                            "0 = default behavior; throttles framerate while game window is in background.",
                            "fps_cap_unfocused",
                            " FPS",
                        );
                        row_spacer(ui);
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
                                        changed |= ui
                                            .selectable_value(
                                                &mut self.qol_cfg.render_ahead_limit,
                                                0,
                                                "Default (2, Best FPS)",
                                            )
                                            .changed();
                                        changed |= ui
                                            .selectable_value(
                                                &mut self.qol_cfg.render_ahead_limit,
                                                1,
                                                "Strict 0-Queue (Lowest Latency)",
                                            )
                                            .changed();
                                    });
                            },
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_interp_time_precision,
                            "Double-precision frame-interpolation clock",
                            "Prevents float32 clock precision stutter after 2+ hours of continuous play.",
                            "fix_interp_time_precision",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_frame_interp_guards,
                            "3D frame-interp teleport guard & seated-soldier snapshot fix",
                            "Keeps fast climbing/diving jets smooth, blocks horizontal teleport smears, and anchors seated soldiers.",
                            "fix_frame_interp_guards",
                        );
                    },
                );

                if show_all {
                    ui.add_space(10.0);
                }
            }

            // 2. AUDIO & OPENAL SOFT (completely separated from Graphics!)
            if show_all || self.qol_cat == QolCategory::Audio {
                section_card(
                    ui,
                    ACCENT_PURPLE,
                    "Audio & OpenAL Soft 3D Engine",
                    Some("Binaural HRTF, expanded voice count, smooth listener tracking, hot-plug recovery, and clipping protection."),
                    |ui| {
                        // OpenAL Soft live detection status banner
                        if let Some(rep) = &self.report {
                            if rep.check.valid_dir {
                                if rep.check.bf2openal_is_openal_soft {
                                    callout_banner(
                                        ui,
                                        Color32::from_rgb(24, 52, 42),
                                        Color32::from_rgb(52, 128, 88),
                                        Color32::from_rgb(122, 224, 162),
                                        "OpenAL Soft BF2OpenAL.dll detected — HRTF, EAX 3.0/5.0, peak limiter & live hot-plug are active.",
                                    );
                                } else {
                                    egui::Frame::none()
                                        .fill(Color32::from_rgb(44, 34, 62))
                                        .rounding(Rounding::same(5.0))
                                        .stroke(Stroke::new(1.0_f32, Color32::from_rgb(98, 76, 146)))
                                        .inner_margin(egui::Margin::symmetric(12.0, 9.0))
                                        .show(ui, |ui| {
                                            ui.set_width(ui.available_width());
                                            two_column_row(
                                                ui,
                                                96.0,
                                                12.0,
                                                |ui| {
                                                    ui.add_space(4.0);
                                                    ui.add(
                                                        egui::Label::new(
                                                            RichText::new("Stock Creative 2005 BF2OpenAL.dll detected — install OpenAL Soft on the Install tab to reduce audio frametime spikes and enable HRTF & peak limiter.")
                                                                .size(11.5)
                                                                .color(Color32::from_rgb(214, 198, 248)),
                                                        )
                                                        .wrap(),
                                                    );
                                                },
                                                |ui| {
                                                    if ui
                                                        .add(
                                                            egui::Button::new(
                                                                RichText::new("Open Install")
                                                                    .size(11.5)
                                                                    .family(semibold_family())
                                                                    .color(Color32::WHITE),
                                                            )
                                                            .fill(ACCENT_PURPLE)
                                                            .min_size(Vec2::new(96.0, 26.0)),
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

                        if self.qol_cfg.audio_hrtf != 2 {
                            row_spacer(ui);
                            changed |= setting_slider_i32(
                                ui,
                                &mut self.qol_cfg.audio_hrtf_id,
                                -1..=64,
                                "HRTF profile ID",
                                "-1 = default / alsoft.ini; 0–64 = specific OpenAL Soft ALC_HRTF_ID_SOFT index.",
                                "audio_hrtf_id",
                                "",
                            );
                        }

                        row_spacer(ui);
                        let mv_label = match self.qol_cfg.audio_max_voices {
                            0 => "Stock (16/32/32/128)".to_string(),
                            64 => "64 voices".to_string(),
                            128 => "128 voices (Recommended)".to_string(),
                            n => format!("{} voices", n),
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

                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.audio_render_listener,
                            "Render-rate 3D listener orientation",
                            "Updates listener head rotation every render frame, eliminating 33ms HRTF stepping on 120-240Hz displays.",
                            "audio_render_listener",
                        );

                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.audio_limiter,
                            "OpenAL Soft output peak limiter",
                            "Prevents harsh digital clipping during dense artillery barrages and vehicle explosions.",
                            "audio_limiter",
                        );

                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.audio_hotplug,
                            "Audio output hot-plug monitor & auto-reopen",
                            "Automatically switches OpenAL Soft to newly connected USB/Bluetooth headsets without restarting.",
                            "audio_hotplug",
                        );

                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_audio_doppler,
                            "Doppler teleport & supersonic velocity clamp",
                            "Fixes ear-piercing pitch spikes on spawn, vehicle exit, or fast camera cuts.",
                            "fix_audio_doppler",
                        );

                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_audio_ram,
                            "4 GB+ RAM audio detection wrap fix",
                            "Fixes 32-bit RAM overflow that forced modern systems onto Low audio buffer settings.",
                            "fix_audio_ram",
                        );
                    },
                );

                ui.add_space(10.0);

                section_card(
                    ui,
                    ACCENT_PURPLE,
                    "Volume Ergonomics & Earplugs",
                    Some("Game-only WASAPI attenuation — PRMumble and voice comms remain completely untouched."),
                    |ui| {
                        changed |= setting_slider_f32(
                            ui,
                            &mut self.qol_cfg.unfocused_volume,
                            0.0..=1.0,
                            "Unfocused / Alt-Tab game volume",
                            "1.00 = disabled; smoothly fades game audio while tabbed out.",
                            "unfocused_volume",
                        );
                        row_spacer(ui);
                        changed |= setting_slider_f32(
                            ui,
                            &mut self.qol_cfg.loading_volume,
                            0.0..=1.0,
                            "Menu / loading-screen volume",
                            "1.00 = disabled; lowers loud menu/loading audio while waiting for maps.",
                            "loading_volume",
                        );
                        row_spacer(ui);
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
                        if self.qol_cfg.earplugs_key != 0 {
                            row_spacer(ui);
                            changed |= setting_slider_f32(
                                ui,
                                &mut self.qol_cfg.earplugs_volume,
                                0.0..=1.0,
                                "Earplugs volume level",
                                "Attenuated game volume while earplugs are toggled on (0.25 = 25%).",
                                "earplugs_volume",
                            );
                        }
                    },
                );

                if show_all {
                    ui.add_space(10.0);
                }
            }

            // 3. INPUT & AIMING
            if show_all || self.qol_cat == QolCategory::Input {
                section_card(
                    ui,
                    ACCENT_TEAL,
                    "Input Modernization",
                    Some("Eliminates high-polling DirectInput drops, deadzone snap-back, and 30 Hz sim-tick quantization."),
                    |ui| {
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.raw_input,
                            "Raw Input (WM_INPUT) mouse aiming",
                            "Eliminates 1k-8kHz DirectInput buffer overflow and 15.6ms polling jitter.",
                            "raw_input",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.kbd_overflow_fix,
                            "Keyboard DirectInput overflow fix",
                            "Expands keyboard queue to 1024 events with non-destructive buffer draining.",
                            "kbd_overflow_fix",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_look_deadzone,
                            "Remove 0.001 sim-tick look deadzone",
                            "Fixes micro-aim snap-back on high-DPI mice and precision sniping.",
                            "fix_look_deadzone",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_axis_quantization,
                            "Carry 1/2048 look quantization residual",
                            "Preserves sub-quantum mouse movement across 30 Hz simulation ticks.",
                            "fix_axis_quantization",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_dropped_taps,
                            "Preserve sub-33ms clicks & key taps",
                            "Ensures rapid single-frame mouse clicks and key taps register at 30 Hz sim.",
                            "fix_dropped_taps",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_joystick_freeze,
                            "Fix joystick / HOTAS disconnect freeze",
                            "Prevents infinite DirectInput Acquire() loops when peripherals disconnect.",
                            "fix_joystick_freeze",
                        );
                    },
                );

                ui.add_space(10.0);

                section_card(
                    ui,
                    ACCENT_TEAL,
                    "Aiming & Optic Scaling (Opt-In)",
                    Some("Strictly clamped <= retail turn-rate caps for 100% fair competitive play."),
                    |ui| {
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.zoom_sens_scale,
                            "Uniform Soldier Aiming / focal-length optic scaling",
                            "Matches mouse feel across magnification levels (clamped <= retail cap).",
                            "zoom_sens_scale",
                        );
                        if self.qol_cfg.zoom_sens_scale {
                            row_spacer(ui);
                            changed |= setting_slider_f32(
                                ui,
                                &mut self.qol_cfg.zoom_sens_coeff,
                                0.0..=2.0,
                                "USA monitor distance coefficient",
                                "0.00 = focal-length (0% MD), 1.00 = linear FOV, 1.33 = BF4 USA default.",
                                "zoom_sens_coeff",
                            );
                        }
                        row_spacer(ui);
                        changed |= setting_slider_f32(
                            ui,
                            &mut self.qol_cfg.ads_sens_scale,
                            0.1..=1.0,
                            "ADS sensitivity multiplier",
                            "1.00 = retail; scales iron-sight, RDS, and optic sensitivity (<= retail cap).",
                            "ads_sens_scale",
                        );
                    },
                );

                if show_all {
                    ui.add_space(10.0);
                }
            }

            // 4. NETWORK & INTERPOLATION
            if show_all || self.qol_cat == QolCategory::Network {
                section_card(
                    ui,
                    ACCENT_AMBER,
                    "Network Compensation, Socket & Remote Interpolation",
                    Some("Remote soldier smoothing & floor-sink fix is on by default; remaining options are opt-in pending live multiplayer testing."),
                    |ui| {
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.net_interp_fix,
                            "Protect GSInterpolationTime from setConnectionType",
                            "Prevents server join scripts from clobbering your interpolation settings.",
                            "net_interp_fix",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.force_lan_rate,
                            "Promote connection tier to Tier 5 / LAN rates",
                            "Uses highest client network update tier regardless of legacy connection preset.",
                            "force_lan_rate",
                        );
                        row_spacer(ui);
                        changed |= setting_slider_i32(
                            ui,
                            &mut self.qol_cfg.interp_ms,
                            50..=200,
                            "Interpolation time",
                            "Client snapshot interpolation window (50-200 ms, default 100 ms).",
                            "interp_ms",
                            " ms",
                        );
                        row_spacer(ui);
                        changed |= setting_slider_i32(
                            ui,
                            &mut self.qol_cfg.extrap_ms,
                            0..=1200,
                            "Extrapolation time",
                            "Maximum dead-reckoning window on packet delay (0 = preserve retail, or 50-1200 ms, default 200 ms).",
                            "extrap_ms",
                            " ms",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.net_socket_tuning,
                            "Raise UDP socket buffers & disable SIO_UDP_CONNRESET",
                            "Increases recv/send buffers to 512 KB / 256 KB to prevent burst packet drops.",
                            "net_socket_tuning",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.net_qos_priority,
                            "Windows qWave QoS / WMM AudioVideo priority (opt-in)",
                            "Tags game UDP traffic for router/Wi-Fi low-latency prioritization.",
                            "net_qos_priority",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_remote_soldier_interp,
                            "Smooth remote soldier yaw, floor-sink & warp-snap fix",
                            "Fixes remote infantry turning seams, stationary floor-sinking, and ring-underflow warp snaps.",
                            "fix_remote_soldier_interp",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_remote_turret_interp,
                            "Fix remote turret extrapolation ring-index & wrap",
                            "Fixes remote vehicle turret snapping across the 360-degree seam.",
                            "fix_remote_turret_interp",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_remote_vehicle_interp,
                            "Smooth remote vehicle extrapolation & warp-snap fix",
                            "Fixes vehicle ring-underflow forward warps, rotational extrapolation, velocity spikes, and overshoot settle.",
                            "fix_remote_vehicle_interp",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_remote_projectile_interp,
                            "Fix remote projectile warp snaps & bracket rejection",
                            "Clamps projectile ring underflow, fixes lag-spike bracket rejection, and guards bunched-packet spikes.",
                            "fix_remote_projectile_interp",
                        );
                    },
                );

                if show_all {
                    ui.add_space(10.0);
                }
            }

            // 5. RETAIL PR BUGFIXES & WINDOW
            if show_all || self.qol_cat == QolCategory::Bugfixes {
                section_card(
                    ui,
                    ACCENT_SLATE,
                    "Verified Retail PR Bugfixes & Window",
                    Some("Targeted surgical fixes for confirmed retail PR:BF2 engine defects."),
                    |ui| {
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_large_map_jitter,
                            "8km map border visual wobble fix",
                            "Uses double-precision camera-relative WVP transforms to stop distant vertex jitter.",
                            "fix_large_map_jitter",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_minimap_laa,
                            "Minimap LAA (>2 GB) icon fix",
                            "Fixes signed pointer comparisons that broke minimap icons above 2 GB address space.",
                            "fix_minimap_laa",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_water_snap,
                            "3D water 25-30s animation snap fix",
                            "Prevents periodic 3D water mesh phase jump every ~25-30 seconds.",
                            "fix_water_snap",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_global_time_precision,
                            "Double-precision shader GlobalTime & per-map reset",
                            "Prevents foliage, cloud, and water shader stutter in long sessions.",
                            "fix_global_time_precision",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_water_ring_guard,
                            "256-cell water ring buffer overflow guard",
                            "Guards against crashes on large naval maps with >256 active water cells.",
                            "fix_water_ring_guard",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_ground_fx_mat,
                            "GroundEffectBundle raycast hit-material fix",
                            "Restores accurate surface material lookup for tire dust and rotor wash FX.",
                            "fix_ground_fx_mat",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_logo_url,
                            "ServerLogoManager URL path-traversal filter",
                            "Blocks unsafe relative path characters in server-supplied logo URLs.",
                            "fix_logo_url",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_first_spawn_kit,
                            "First-spawn kit selection desync fix",
                            "Fixes first-spawn UI desync where the wrong kit could appear selected.",
                            "fix_first_spawn_kit",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.fix_video_fallback,
                            "Video mode fallback guard",
                            "Prevents startup display-mode fallback failures on modern refresh rates.",
                            "fix_video_fallback",
                        );
                        row_spacer(ui);
                        changed |= setting_toggle(
                            ui,
                            &mut self.qol_cfg.flash_on_load,
                            "Flash taskbar icon when map load completes",
                            "Alerts you when a map finishes loading while tabbed out.",
                            "flash_on_load",
                        );
                    },
                );
            }
        });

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
        // One-click Support Bundle card
        let valid_dir = self.valid_game_dir();
        let mut do_export_bundle = false;
        let mut do_clear_crash = false;
        section_card_with_header_action(
            ui,
            ACCENT_TEAL,
            "Issue Reporting & Support Bundle",
            Some("Bundles all runtime logs (current & previous session), loader log, crash reports/minidumps, .ini configs, and SHA-256 verification into one ZIP file to attach to bug reports."),
            |ui| {
                let btn = egui::Button::new(
                    RichText::new("Export Support Bundle (.zip)")
                        .family(semibold_family())
                        .color(Color32::WHITE),
                )
                .fill(ACCENT_TEAL)
                .min_size(Vec2::new(190.0, 26.0));
                if ui.add_enabled(valid_dir, btn).clicked() {
                    do_export_bundle = true;
                }
            },
            |ui| {
                if self.crash_log_present {
                    callout_banner(
                        ui,
                        Color32::from_rgb(58, 28, 30),
                        Color32::from_rgb(136, 56, 60),
                        Color32::from_rgb(245, 148, 142),
                        "Crash report detected (pr_opti_crash.log). Export a Support Bundle above and attach it when reporting the issue.",
                    );
                    ui.add_space(4.0);
                    ui.horizontal(|ui| {
                        ui.label(
                            RichText::new("Crash reports rotate automatically after one clean launch.")
                                .size(11.0)
                                .color(TEXT_DIM),
                        );
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            if ui.small_button("Dismiss / Clear Crash Report").clicked() {
                                do_clear_crash = true;
                            }
                        });
                    });
                } else {
                    ui.label(
                        RichText::new("Logs rotate cleanly each launch (current + .prev.log) and fall back to %LOCALAPPDATA%\\PROpti\\logs if PR:BF2 is inside Program Files.")
                            .size(11.5)
                            .color(TEXT_MUTED),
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
        section_card_with_header_action(
            ui,
            ACCENT_BLUE,
            "File Verification (SHA-256)",
            Some("Hover any hash to inspect the full SHA-256 digest."),
            |ui| {
                if ui.small_button("Open Game Folder").clicked() {
                    open_game_folder = true;
                }
            },
            |ui| {
                if let Some(rep) = &self.report {
                    egui::Grid::new("hash_grid")
                        .num_columns(3)
                        .spacing([18.0, 6.0])
                        .show(ui, |ui| {
                            let rows: [(&str, Option<&str>); 7] = [
                                ("PRBF2.exe", rep.check.prbf2_exe_sha256.as_deref()),
                                ("RendDX9.dll", rep.check.renddx9_sha256.as_deref()),
                                (DLL_MEMORY, rep.check.memory_dll_sha256.as_deref()),
                                (DLL_BF2_OPENAL, rep.check.bf2openal_dll_sha256.as_deref()),
                                (DLL_PR_OPTI, rep.check.pr_opti_dll_sha256.as_deref()),
                                (DLL_PR_QOL, rep.check.pr_qol_dll_sha256.as_deref()),
                                (DLL_D3D9, rep.check.d3d9_dll_sha256.as_deref()),
                            ];
                            for (name, h) in rows {
                                ui.label(
                                    RichText::new(name)
                                        .monospace()
                                        .family(mono_semibold_family())
                                        .color(TEXT_PRIMARY),
                                );
                                match h {
                                    Some(hash) => {
                                        ui.label(
                                            RichText::new(short_hash(hash))
                                                .monospace()
                                                .color(Color32::from_rgb(162, 192, 224)),
                                        )
                                        .on_hover_text(hash);

                                        if name == DLL_MEMORY && rep.check.is_stock_memory_dll {
                                            pill_tag(
                                                ui,
                                                "stock retail",
                                                BG_SUBCARD,
                                                TEXT_MUTED,
                                            );
                                        } else if name == DLL_BF2_OPENAL
                                            && rep.check.is_stock_bf2openal_dll
                                        {
                                            pill_tag(
                                                ui,
                                                "stock Creative 2005",
                                                BG_SUBCARD,
                                                TEXT_MUTED,
                                            );
                                        } else if name == DLL_BF2_OPENAL
                                            && rep.check.bf2openal_is_openal_soft
                                        {
                                            pill_tag(
                                                ui,
                                                "OpenAL Soft",
                                                Color32::from_rgb(44, 34, 68),
                                                Color32::from_rgb(196, 166, 255),
                                            );
                                        } else if name == DLL_D3D9 && rep.check.d3d9_is_propti_loader
                                        {
                                            pill_tag(
                                                ui,
                                                "PR Opti loader",
                                                Color32::from_rgb(26, 54, 82),
                                                Color32::from_rgb(138, 198, 255),
                                            );
                                        } else {
                                            ui.label("");
                                        }
                                    }
                                    None => {
                                        ui.label(
                                            RichText::new("(not present)")
                                                .size(12.0)
                                                .color(TEXT_DIM),
                                        );
                                        ui.label("");
                                    }
                                }
                                ui.end_row();
                            }
                            if rep.check.d3d9_chain_present {
                                ui.label(
                                    RichText::new(DLL_D3D9_CHAIN)
                                        .monospace()
                                        .family(mono_semibold_family())
                                        .color(TEXT_PRIMARY),
                                );
                                ui.label(
                                    RichText::new("present")
                                        .monospace()
                                        .color(Color32::from_rgb(138, 198, 255)),
                                );
                                pill_tag(
                                    ui,
                                    "chained",
                                    Color32::from_rgb(26, 54, 82),
                                    Color32::from_rgb(138, 198, 255),
                                );
                                ui.end_row();
                            }
                        });
                } else {
                    ui.label(RichText::new("No game folder selected.").color(TEXT_MUTED));
                }

                ui.add_space(10.0);
                subtle_divider(ui);
                ui.add_space(8.0);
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

        // Log preview card
        section_card(
            ui,
            ACCENT_SLATE,
            "Runtime Log Preview",
            None,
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
                        if ui.small_button("Copy Full Log").clicked() {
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
                        if ui.small_button("Refresh").clicked() {
                            let dir = self.game_dir_path();
                            self.refresh_log_preview(&dir);
                        }
                    });
                });
                if !self.log_source_note.is_empty() {
                    ui.add_space(3.0);
                    ui.label(
                        RichText::new(&self.log_source_note)
                            .size(11.0)
                            .color(TEXT_DIM),
                    );
                }
                ui.add_space(6.0);
                egui::Frame::none()
                    .fill(BG_CODE)
                    .rounding(Rounding::same(5.0))
                    .stroke(Stroke::new(1.0_f32, Color32::from_rgb(36, 43, 54)))
                    .inner_margin(egui::Margin::same(8.0))
                    .show(ui, |ui| {
                        ui.set_width(ui.available_width());
                        egui::ScrollArea::vertical()
                            .id_salt("log_scroll")
                            .max_height(200.0)
                            .show(ui, |ui| {
                                ui.add(
                                    egui::TextEdit::multiline(&mut self.log_preview.as_str())
                                        .font(egui::TextStyle::Monospace)
                                        .frame(false)
                                        .desired_width(f32::INFINITY),
                                );
                            });
                    });
            },
        );
    }

    fn draw_wine_helper_card(&mut self, ui: &mut egui::Ui) {
        section_card(
            ui,
            ACCENT_AMBER,
            "Linux / Wine / Proton DLL Override Helper",
            Some("Wine/Proton defaults d3d9 to builtin (DXVK), ignoring local d3d9.dll unless overridden. Set this launch option or patch user.reg below."),
            |ui| {
                egui::Frame::none()
                    .fill(BG_CODE)
                    .rounding(Rounding::same(5.0))
                    .stroke(Stroke::new(1.0_f32, Color32::from_rgb(38, 46, 58)))
                    .inner_margin(egui::Margin::symmetric(10.0, 6.0))
                    .show(ui, |ui| {
                        ui.set_width(ui.available_width());
                        ui.horizontal(|ui| {
                            let snippet = "WINEDLLOVERRIDES=\"d3d9=n,b\" %command%";
                            ui.label(
                                RichText::new(snippet)
                                    .monospace()
                                    .size(12.5)
                                    .color(Color32::from_rgb(168, 212, 255)),
                            );
                            ui.with_layout(
                                egui::Layout::right_to_left(egui::Align::Center),
                                |ui| {
                                    if ui.small_button("Copy").clicked() {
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

                ui.add_space(10.0);
                ui.horizontal(|ui| {
                    ui.label(RichText::new("Prefix (pfx):").color(TEXT_SECONDARY));
                    let reserve = if self.discovered_prefixes.is_empty() {
                        94.0
                    } else {
                        188.0
                    };
                    let w = (ui.available_width() - reserve).max(160.0);
                    if ui
                        .add(
                            egui::TextEdit::singleline(&mut self.prefs.wine_prefix)
                                .desired_width(w)
                                .hint_text("Folder containing user.reg"),
                        )
                        .changed()
                    {
                        self.prefs.save();
                    }
                    if ui
                        .add(egui::Button::new("Browse...").min_size(Vec2::new(78.0, 24.0)))
                        .clicked()
                    {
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
                            .width(86.0)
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
                            status_pill(
                                ui,
                                "user.reg: d3d9=native,builtin OK",
                                Color32::from_rgb(28, 78, 52),
                                ACCENT_GREEN,
                            );
                        }
                        WineOverrideStatus::Missing => {
                            status_pill(
                                ui,
                                "user.reg: d3d9 override missing",
                                Color32::from_rgb(84, 58, 22),
                                Color32::from_rgb(246, 196, 94),
                            );
                            if ui.button("Add d3d9=native,builtin to user.reg").clicked() {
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
                            status_pill(
                                ui,
                                &format!("user.reg: d3d9=\"{}\"", val),
                                Color32::from_rgb(84, 58, 22),
                                Color32::from_rgb(246, 196, 94),
                            );
                            if ui.button("Set to native,builtin").clicked() {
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
                            ui.label(
                                RichText::new("user.reg not found in selected prefix.")
                                    .size(12.0)
                                    .color(ACCENT_RED),
                            );
                        }
                    });
                }
            },
        );
    }
}

// ===========================================================================
// Reusable UI Components & Visual Helpers
// ===========================================================================

fn configure_visuals(ctx: &egui::Context) {
    configure_fonts(ctx);

    let mut style = (*ctx.style()).clone();
    style.spacing.item_spacing = Vec2::new(8.0, 5.0);
    style.spacing.button_padding = Vec2::new(10.0, 5.0);
    style.spacing.interact_size.y = 24.0;

    let mut visuals = egui::Visuals::dark();
    visuals.window_rounding = Rounding::same(8.0);
    visuals.widgets.noninteractive.rounding = Rounding::same(5.0);
    visuals.widgets.inactive.rounding = Rounding::same(5.0);
    visuals.widgets.hovered.rounding = Rounding::same(5.0);
    visuals.widgets.active.rounding = Rounding::same(5.0);

    visuals.widgets.inactive.bg_fill = Color32::from_rgb(38, 46, 58);
    visuals.widgets.inactive.weak_bg_fill = Color32::from_rgb(35, 42, 54);
    visuals.widgets.inactive.bg_stroke = Stroke::new(1.0_f32, BORDER_SUBTLE);
    visuals.widgets.hovered.bg_fill = Color32::from_rgb(48, 58, 74);
    visuals.widgets.hovered.bg_stroke = Stroke::new(1.0_f32, BORDER_STRONG);
    visuals.widgets.active.bg_fill = Color32::from_rgb(54, 68, 88);

    visuals.extreme_bg_color = BG_CODE;
    visuals.faint_bg_color = BG_SUBCARD;
    visuals.selection.bg_fill = ACCENT_BLUE;
    visuals.selection.stroke = Stroke::new(1.0_f32, Color32::from_rgb(126, 184, 255));

    style.visuals = visuals;
    ctx.set_style(style);
}

fn nav_tab_button(
    ui: &mut egui::Ui,
    current: &mut Tab,
    target: Tab,
    label: &str,
    badge_color: Option<Color32>,
) {
    let selected = *current == target;
    let text = if badge_color.is_some() {
        format!("{} •", label)
    } else {
        label.to_string()
    };
    let fill = if selected {
        ACCENT_BLUE
    } else {
        Color32::from_rgb(25, 31, 40)
    };
    let stroke = if selected {
        Stroke::new(1.0_f32, Color32::from_rgb(82, 152, 236))
    } else {
        Stroke::new(1.0_f32, Color32::from_rgb(38, 46, 58))
    };
    let text_color = if selected {
        Color32::WHITE
    } else if let Some(c) = badge_color {
        c
    } else {
        TEXT_SECONDARY
    };
    let btn = egui::Button::new(
        RichText::new(text)
            .size(12.5)
            .family(semibold_family())
            .color(text_color),
    )
        .fill(fill)
        .stroke(stroke)
        .rounding(Rounding::same(6.0))
        .min_size(Vec2::new(0.0, 28.0));
    if ui.add(btn).clicked() {
        *current = target;
    }
}

fn full_width_card(
    ui: &mut egui::Ui,
    bg: Color32,
    border: Color32,
    add_body: impl FnOnce(&mut egui::Ui),
) {
    egui::Frame::none()
        .fill(bg)
        .rounding(Rounding::same(8.0))
        .stroke(Stroke::new(1.0_f32, border))
        .inner_margin(egui::Margin::symmetric(14.0, 12.0))
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            add_body(ui);
        });
}

fn section_card(
    ui: &mut egui::Ui,
    accent: Color32,
    title: &str,
    subtitle: Option<&str>,
    add_body: impl FnOnce(&mut egui::Ui),
) {
    section_card_with_header_action(ui, accent, title, subtitle, |_| {}, add_body);
}

fn section_card_with_header_action(
    ui: &mut egui::Ui,
    accent: Color32,
    title: &str,
    subtitle: Option<&str>,
    add_header_action: impl FnOnce(&mut egui::Ui),
    add_body: impl FnOnce(&mut egui::Ui),
) {
    full_width_card(ui, BG_CARD, BORDER_SUBTLE, |ui| {
        ui.horizontal(|ui| {
            let (rect, _) = ui.allocate_exact_size(Vec2::new(4.0, 16.0), egui::Sense::hover());
            ui.painter().rect_filled(rect, Rounding::same(2.0), accent);
            ui.label(
                RichText::new(title)
                    .size(14.5)
                    .family(semibold_family())
                    .color(TEXT_PRIMARY),
            );
            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                add_header_action(ui);
            });
        });
        if let Some(sub) = subtitle {
            ui.add_space(1.0);
            ui.add(
                egui::Label::new(RichText::new(sub).size(11.5).color(TEXT_MUTED)).wrap(),
            );
        }
        ui.add_space(6.0);
        subtle_divider(ui);
        ui.add_space(6.0);
        add_body(ui);
    });
}

fn subtle_divider(ui: &mut egui::Ui) {
    let rect = ui.available_rect_before_wrap();
    let y = rect.top();
    ui.painter().line_segment(
        [egui::pos2(rect.left(), y), egui::pos2(rect.right(), y)],
        Stroke::new(1.0_f32, Color32::from_rgb(40, 48, 62)),
    );
    ui.allocate_space(Vec2::new(ui.available_width(), 1.0));
}

fn row_spacer(ui: &mut egui::Ui) {
    ui.add_space(6.0);
    let rect = ui.available_rect_before_wrap();
    let y = rect.top();
    ui.painter().line_segment(
        [egui::pos2(rect.left(), y), egui::pos2(rect.right(), y)],
        Stroke::new(1.0_f32, Color32::from_rgb(35, 42, 54)),
    );
    ui.allocate_space(Vec2::new(ui.available_width(), 1.0));
    ui.add_space(6.0);
}

fn pill_tag(ui: &mut egui::Ui, text: &str, bg: Color32, fg: Color32) {
    let font_id = egui::FontId::proportional(11.0);
    let galley = ui
        .ctx()
        .fonts(|f| f.layout_no_wrap(text.to_string(), font_id, fg));
    let desired = galley.size() + Vec2::new(12.0, 4.0);
    let (rect, _) = ui.allocate_exact_size(desired, egui::Sense::hover());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        p.rect_filled(rect, Rounding::same(4.0), bg);
        let text_pos = egui::pos2(
            rect.left() + 6.0,
            rect.center().y - galley.size().y * 0.5,
        );
        p.galley(text_pos, galley, fg);
    }
}

fn status_pill(ui: &mut egui::Ui, text: &str, bg: Color32, fg: Color32) {
    let font_id = egui::FontId::proportional(11.0);
    let galley = ui
        .ctx()
        .fonts(|f| f.layout_no_wrap(text.to_string(), font_id, fg));
    let desired = galley.size() + Vec2::new(16.0, 5.0);
    let (rect, _) = ui.allocate_exact_size(desired, egui::Sense::hover());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        p.rect_filled(rect, Rounding::same(desired.y * 0.5), bg);
        let text_pos = egui::pos2(
            rect.left() + 8.0,
            rect.center().y - galley.size().y * 0.5,
        );
        p.galley(text_pos, galley, fg);
    }
}

fn ini_key_chip(ui: &mut egui::Ui, key: &str) {
    let font_id = egui::FontId::monospace(10.5);
    let galley = ui
        .ctx()
        .fonts(|f| f.layout_no_wrap(key.to_string(), font_id, TEXT_DIM));
    let desired = galley.size() + Vec2::new(10.0, 4.0);
    let (rect, _) = ui.allocate_exact_size(desired, egui::Sense::hover());
    if ui.is_rect_visible(rect) {
        let p = ui.painter();
        p.rect(
            rect,
            Rounding::same(4.0),
            BG_SUBCARD,
            Stroke::new(1.0_f32, Color32::from_rgb(42, 51, 66)),
        );
        let text_pos = egui::pos2(
            rect.left() + 5.0,
            rect.center().y - galley.size().y * 0.5,
        );
        p.galley(text_pos, galley, TEXT_DIM);
    }
}

fn callout_banner(ui: &mut egui::Ui, bg: Color32, border: Color32, fg: Color32, text: &str) {
    egui::Frame::none()
        .fill(bg)
        .rounding(Rounding::same(5.0))
        .stroke(Stroke::new(1.0_f32, border))
        .inner_margin(egui::Margin::symmetric(10.0, 7.0))
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.add(egui::Label::new(RichText::new(text).size(11.5).color(fg)).wrap());
        });
}

fn format_comp_status(
    h: &ComponentHealth,
) -> (String, Color32, Color32, &'static str, bool, bool) {
    match h {
        ComponentHealth::NotInstalled => (
            "Not installed".to_string(),
            Color32::from_rgb(34, 41, 52),
            TEXT_MUTED,
            "Install",
            false,
            true,
        ),
        ComponentHealth::UpToDate { version } => (
            format!("v{} Up to date", version),
            Color32::from_rgb(24, 64, 44),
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
                format!("v{} (newer build)", installed)
            } else {
                format!("v{} -> v{}", installed, available)
            };
            (
                text,
                Color32::from_rgb(24, 52, 82),
                Color32::from_rgb(138, 202, 255),
                "Update",
                true,
                true,
            )
        }
        ComponentHealth::ModifiedExternally { version, details } => (
            format!("v{} modified ({})", version, details),
            Color32::from_rgb(76, 54, 20),
            Color32::from_rgb(246, 196, 94),
            "Repair",
            true,
            true,
        ),
        ComponentHealth::Unmanaged { details } => (
            details.clone(),
            Color32::from_rgb(76, 54, 20),
            Color32::from_rgb(246, 196, 94),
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

    // 1. Left column placed directly at start_pos (zero phantom vertical padding)
    let left_resp = ui.allocate_new_ui(
        egui::UiBuilder::new()
            .max_rect(egui::Rect::from_min_max(
                start_pos,
                egui::pos2(start_pos.x + left_w, ui.max_rect().bottom().max(start_pos.y + 2000.0)),
            ))
            .layout(egui::Layout::top_down(egui::Align::LEFT)),
        |ui| {
            ui.set_width(left_w);
            add_left(ui);
        },
    );
    let left_h = left_resp.response.rect.height();

    // 2. Right column vertically centered against the rendered left column
    let row_h = left_h.max(26.0);
    let right_rect = egui::Rect::from_min_size(
        egui::pos2(start_pos.x + left_w + gap, start_pos.y),
        Vec2::new(right_w, row_h),
    );
    let right_resp = ui.allocate_new_ui(
        egui::UiBuilder::new()
            .max_rect(right_rect)
            .layout(egui::Layout::right_to_left(egui::Align::Center)),
        |ui| {
            add_right(ui);
        },
    );
    let final_h = left_h.max(right_resp.response.rect.height());
    ui.advance_cursor_after_rect(egui::Rect::from_min_size(
        start_pos,
        Vec2::new(avail_w, final_h),
    ));
}

#[allow(clippy::too_many_arguments)]
fn component_row(
    ui: &mut egui::Ui,
    accent: Color32,
    title: &str,
    desc: &str,
    status_text: &str,
    status_bg: Color32,
    status_fg: Color32,
    primary_label: &str,
    primary_fill: Color32,
    primary_emphasized: bool,
    primary_enabled: bool,
    secondary_label: &str,
    secondary_enabled: bool,
    out_primary: &mut bool,
    out_secondary: &mut bool,
) {
    egui::Frame::none()
        .fill(BG_SUBCARD)
        .rounding(Rounding::same(6.0))
        .stroke(Stroke::new(1.0_f32, Color32::from_rgb(42, 50, 64)))
        .inner_margin(egui::Margin::symmetric(14.0, 12.0))
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            let buttons_w = 192.0;

            two_column_row(
                ui,
                buttons_w,
                16.0,
                |ui| {
                    ui.scope(|ui| {
                        ui.spacing_mut().interact_size.y = 0.0;
                        ui.horizontal(|ui| {
                            let (dot, _) =
                                ui.allocate_exact_size(Vec2::new(8.0, 16.0), egui::Sense::hover());
                            ui.painter().circle_filled(dot.center(), 3.5, accent);
                            ui.label(
                                RichText::new(title)
                                    .size(13.5)
                                    .family(semibold_family())
                                    .color(TEXT_PRIMARY),
                            );
                            status_pill(ui, status_text, status_bg, status_fg);
                        });
                    });
                    ui.add_space(4.0);
                    ui.add(
                        egui::Label::new(RichText::new(desc).size(11.5).color(TEXT_MUTED)).wrap(),
                    );
                },
                |ui| {
                    let sec_btn =
                        egui::Button::new(secondary_label).min_size(Vec2::new(96.0, 28.0));
                    if ui.add_enabled(secondary_enabled, sec_btn).clicked() {
                        *out_secondary = true;
                    }
                    let pri_btn = if primary_emphasized && primary_enabled {
                        egui::Button::new(
                            RichText::new(primary_label)
                                .family(semibold_family())
                                .color(Color32::WHITE),
                        )
                        .fill(primary_fill)
                        .min_size(Vec2::new(88.0, 28.0))
                    } else {
                        egui::Button::new(
                            RichText::new(primary_label).color(if primary_enabled {
                                TEXT_SECONDARY
                            } else {
                                TEXT_DIM
                            }),
                        )
                        .min_size(Vec2::new(88.0, 28.0))
                    };
                    if ui.add_enabled(primary_enabled, pri_btn).clicked() {
                        *out_primary = true;
                    }
                },
            );
        });
}

fn toggle_switch(ui: &mut egui::Ui, on: &mut bool) -> egui::Response {
    let desired_size = Vec2::new(38.0, 20.0);
    let (rect, mut response) = ui.allocate_exact_size(desired_size, egui::Sense::click());
    if response.clicked() {
        *on = !*on;
        response.mark_changed();
    }
    response.widget_info(|| {
        egui::WidgetInfo::selected(egui::WidgetType::Checkbox, ui.is_enabled(), *on, "")
    });
    if ui.is_rect_visible(rect) {
        let how_on = ui.ctx().animate_bool_responsive(response.id, *on);
        let radius = rect.height() * 0.5;
        let bg = if !ui.is_enabled() {
            Color32::from_rgb(34, 40, 50)
        } else if *on {
            if response.hovered() {
                Color32::from_rgb(66, 142, 232)
            } else {
                ACCENT_BLUE
            }
        } else if response.hovered() {
            Color32::from_rgb(60, 72, 90)
        } else {
            Color32::from_rgb(44, 53, 68)
        };
        let border = if *on && ui.is_enabled() {
            Color32::from_rgb(86, 158, 240)
        } else {
            BORDER_STRONG
        };
        let p = ui.painter();
        p.rect(
            rect,
            Rounding::same(radius),
            bg,
            Stroke::new(1.0_f32, border),
        );
        let knob_x = egui::lerp((rect.left() + radius)..=(rect.right() - radius), how_on);
        let knob_center = egui::pos2(knob_x, rect.center().y);
        let knob_col = if ui.is_enabled() {
            Color32::from_rgb(244, 247, 252)
        } else {
            Color32::from_rgb(130, 140, 155)
        };
        p.circle_filled(knob_center, radius - 3.0, knob_col);
    }
    response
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
        16.0,
        |ui| {
            ui.scope(|ui| {
                ui.spacing_mut().interact_size.y = 0.0;
                ui.horizontal_wrapped(|ui| {
                    ui.label(RichText::new(title).size(13.0).color(TEXT_PRIMARY));
                    ini_key_chip(ui, ini_key);
                });
            });
            if !desc.is_empty() {
                ui.add_space(2.0);
                ui.add(
                    egui::Label::new(RichText::new(desc).size(11.5).color(TEXT_MUTED)).wrap(),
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
        let val_w = 60.0;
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
        let val_w = 60.0;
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
