use eframe::egui::{self, Color32, RichText, Rounding, Stroke, Vec2};
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::mpsc::{self, Receiver, Sender};

use crate::config_ini::{ConfigPreset, PrOptiConfig};
use crate::constants::{
    github_releases_page_url, APP_NAME, APP_VERSION, DLL_BF2_OPENAL, DLL_D3D9, DLL_D3D9_CHAIN,
    DLL_MEMORY, DLL_PR_OPTI, DLL_PR_QOL, INI_FILE_NAME, LOG_FILE_NAME, QOL_INI_FILE_NAME,
    QOL_LOG_FILE_NAME,
};
use crate::qol_ini::{PrQolConfig, QolPreset};
use crate::detect::discover_pr_installs;
use crate::hash::short_hash;
use crate::installer::{
    inspect_install, install_components, uninstall_components, ComponentHealth, InstallComponents,
    InstallReport,
};
use crate::manifest::{compare_versions, ManagerBinaryInfo, ReleaseManifest, UpdateSource};
use crate::settings::{AppPreferences, SourceKind};
use crate::updater::{fetch_manifest, relaunch_manager, self_update_manager, stage_payload};
use crate::wine::{
    apply_d3d9_override, check_d3d9_override, discover_wine_prefixes, WineOverrideStatus,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Tab {
    Install,
    Settings,
    Qol,
    Diagnostics,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum LogView {
    Opti,
    Qol,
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
    activity_log: Vec<String>,
    status_banner: Option<(Color32, String)>,

    purge_config_on_uninstall: bool,
    busy: Option<String>,

    tx: Sender<WorkerMsg>,
    rx: Receiver<WorkerMsg>,
}

impl ManagerApp {
    pub fn new(cc: &eframe::CreationContext<'_>) -> Self {
        configure_visuals(&cc.egui_ctx);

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

        let (tx, rx) = mpsc::channel();
        let mut app = Self {
            prefs,
            tab: Tab::Install,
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
            activity_log: Vec::new(),
            status_banner: None,
            purge_config_on_uninstall: false,
            busy: None,
            tx,
            rx,
        };

        app.refresh_local_state();
        if app.prefs.source_kind == SourceKind::LocalDir
            && !app.prefs.local_dir.trim().is_empty()
        {
            app.trigger_check_updates();
        } else if app.prefs.auto_check_on_startup {
            app.trigger_check_updates();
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

    fn refresh_log_preview(&mut self, dir: &Path) {
        let fname = match self.log_view {
            LogView::Opti => LOG_FILE_NAME,
            LogView::Qol => QOL_LOG_FILE_NAME,
        };
        let log_path = dir.join(fname);
        if let Ok(text) = fs::read_to_string(&log_path) {
            // Keep last ~120 lines so the UI stays crisp and lightweight.
            let lines: Vec<&str> = text.lines().collect();
            let start = lines.len().saturating_sub(120);
            self.log_preview = lines[start..].join("\n");
        } else {
            self.log_preview = format!("No {} found in game directory yet.", fname);
        }
    }

    fn push_log(&mut self, msg: impl Into<String>) {
        self.activity_log.push(msg.into());
        if self.activity_log.len() > 80 {
            let drain = self.activity_log.len() - 80;
            self.activity_log.drain(0..drain);
        }
    }

    fn trigger_check_updates(&mut self) {
        if self.busy.is_some() {
            return;
        }
        let source = match self.current_source() {
            Ok(s) => s,
            Err(e) => {
                self.manifest_error = Some(e.clone());
                self.status_banner = Some((Color32::from_rgb(220, 95, 95), e));
                return;
            }
        };

        self.busy = Some("Checking release manifest...".to_string());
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
                self.status_banner = Some((Color32::from_rgb(220, 95, 95), e));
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
                install_components(
                    &game_dir,
                    &payload,
                    components,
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
            (true, false, false) => "Uninstalling PR Opti & restoring stock Memory.dll...",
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
                    self.push_log(format!("Loaded release manifest v{} ({})", m.version, m.released_at));
                    self.manifest = Some(m);
                    self.manifest_error = None;
                    self.status_banner = Some((
                        Color32::from_rgb(90, 195, 130),
                        "Release manifest loaded.".to_string(),
                    ));
                    self.refresh_local_state();
                }
                WorkerMsg::ManifestFetched(Err(e)) => {
                    self.push_log(format!("Check failed: {}", e));
                    self.manifest_error = Some(e.clone());
                    self.status_banner = Some((Color32::from_rgb(225, 100, 100), e));
                }
                WorkerMsg::InstallFinished(Ok(lines)) => {
                    for l in lines {
                        self.push_log(l);
                    }
                    self.status_banner = Some((
                        Color32::from_rgb(90, 195, 130),
                        "Runtime DLLs installed successfully.".to_string(),
                    ));
                    self.ini_dirty = false;
                    self.qol_dirty = false;
                    self.refresh_local_state();
                }
                WorkerMsg::InstallFinished(Err(e)) => {
                    self.push_log(format!("Install error: {}", e));
                    self.status_banner = Some((Color32::from_rgb(225, 100, 100), e));
                    self.refresh_local_state();
                }
                WorkerMsg::UninstallFinished(Ok(lines)) => {
                    for l in lines {
                        self.push_log(l);
                    }
                    self.status_banner = Some((
                        Color32::from_rgb(90, 195, 130),
                        "Uninstalled and restored vanilla files.".to_string(),
                    ));
                    self.refresh_local_state();
                }
                WorkerMsg::UninstallFinished(Err(e)) => {
                    self.push_log(format!("Uninstall error: {}", e));
                    self.status_banner = Some((Color32::from_rgb(225, 100, 100), e));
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
                            self.status_banner = Some((Color32::from_rgb(90, 195, 130), msg));
                        }
                    }
                }
                WorkerMsg::SelfUpdateFinished(Err(e)) => {
                    self.push_log(format!("Self-update error: {}", e));
                    self.status_banner = Some((Color32::from_rgb(225, 100, 100), e));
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
}

impl eframe::App for ManagerApp {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        self.poll_worker(ctx);
        if self.busy.is_some() {
            ctx.request_repaint();
        }

        // Top header bar
        egui::TopBottomPanel::top("header_panel")
            .frame(
                egui::Frame::none()
                    .fill(Color32::from_rgb(20, 23, 28))
                    .inner_margin(egui::Margin::symmetric(14.0, 10.0)),
            )
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    ui.label(
                        RichText::new(APP_NAME)
                            .size(18.0)
                            .strong()
                            .color(Color32::from_rgb(235, 240, 248)),
                    );
                    ui.label(
                        RichText::new(format!("v{}", APP_VERSION))
                            .size(12.0)
                            .color(Color32::from_rgb(135, 148, 168)),
                    );

                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        let checking = self.busy.is_some();
                        if ui
                            .add_enabled(!checking, egui::Button::new("Check Updates"))
                            .clicked()
                        {
                            self.trigger_check_updates();
                        }
                        if ui
                            .add_enabled(!checking, egui::Button::new("Rescan"))
                            .clicked()
                        {
                            self.discovered_dirs = discover_pr_installs();
                            self.discovered_prefixes = discover_wine_prefixes();
                            self.refresh_local_state();
                        }
                    });
                });

                ui.add_space(6.0);
                // Game directory picker bar
                ui.horizontal(|ui| {
                    ui.label(RichText::new("PR:BF2 Folder:").strong());
                    let resp = ui.add(
                        egui::TextEdit::singleline(&mut self.prefs.game_dir)
                            .desired_width(ui.available_width() - 160.0)
                            .hint_text("Select folder containing PRBF2.exe"),
                    );
                    if resp.changed() {
                        self.prefs.save();
                        self.refresh_local_state();
                    }
                    if ui.button("Browse...").clicked() {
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
                            .width(85.0)
                            .show_ui(ui, |ui| {
                                for p in self.discovered_dirs.clone() {
                                    let label = p.to_string_lossy().into_owned();
                                    if ui.selectable_label(self.prefs.game_dir == label, &label).clicked() {
                                        self.prefs.game_dir = label;
                                        self.prefs.save();
                                        self.refresh_local_state();
                                    }
                                }
                            });
                    }
                });

                ui.add_space(8.0);
                // Navigation tabs
                ui.horizontal(|ui| {
                    ui.selectable_value(&mut self.tab, Tab::Install, "Install & Update");
                    let settings_label = if self.ini_dirty {
                        "Opti (pr_opti.ini) *"
                    } else {
                        "Opti (pr_opti.ini)"
                    };
                    ui.selectable_value(&mut self.tab, Tab::Settings, settings_label);
                    let qol_label = if self.qol_dirty {
                        "QoL (pr_qol.ini) *"
                    } else {
                        "QoL (pr_qol.ini)"
                    };
                    ui.selectable_value(&mut self.tab, Tab::Qol, qol_label);
                    let diag_label = if cfg!(target_os = "linux") {
                        "Diagnostics & Linux/Proton"
                    } else {
                        "Diagnostics"
                    };
                    ui.selectable_value(&mut self.tab, Tab::Diagnostics, diag_label);
                });
            });

        // Bottom status bar
        egui::TopBottomPanel::bottom("footer_panel")
            .frame(
                egui::Frame::none()
                    .fill(Color32::from_rgb(20, 23, 28))
                    .inner_margin(egui::Margin::symmetric(14.0, 6.0)),
            )
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    if let Some(busy_msg) = &self.busy {
                        ui.spinner();
                        ui.label(RichText::new(busy_msg).color(Color32::from_rgb(130, 185, 255)));
                    } else if let Some((color, msg)) = &self.status_banner {
                        ui.label(RichText::new(msg).color(*color));
                    } else {
                        ui.label(
                            RichText::new("Ready — 100% client-side runtime DLL manager")
                                .color(Color32::from_rgb(130, 140, 155)),
                        );
                    }
                });
            });

        // Main content area
        egui::CentralPanel::default()
            .frame(
                egui::Frame::none()
                    .fill(Color32::from_rgb(26, 30, 36))
                    .inner_margin(egui::Margin::same(14.0)),
            )
            .show(ctx, |ui| {
                // Optional manager self-update banner
                if let Some(mgr_update) = self.available_manager_update() {
                    card_frame(Color32::from_rgb(33, 46, 64)).show(ui, |ui| {
                        ui.horizontal(|ui| {
                            ui.label(
                                RichText::new(format!(
                                    "{} v{} is available (current: v{})",
                                    APP_NAME, mgr_update.version, APP_VERSION
                                ))
                                .strong()
                                .color(Color32::from_rgb(140, 200, 255)),
                            );
                            ui.with_layout(
                                egui::Layout::right_to_left(egui::Align::Center),
                                |ui| {
                                    if ui
                                        .add_enabled(
                                            self.busy.is_none(),
                                            egui::Button::new("Update & Restart"),
                                        )
                                        .clicked()
                                    {
                                        self.trigger_self_update(mgr_update);
                                    }
                                },
                            );
                        });
                    });
                    ui.add_space(8.0);
                }

                egui::ScrollArea::vertical().show(ui, |ui| match self.tab {
                    Tab::Install => self.draw_install_tab(ui),
                    Tab::Settings => self.draw_settings_tab(ui),
                    Tab::Qol => self.draw_qol_tab(ui),
                    Tab::Diagnostics => self.draw_diagnostics_tab(ui),
                });
            });
    }
}

impl ManagerApp {
    fn draw_install_tab(&mut self, ui: &mut egui::Ui) {
        // 1. Installation status card
        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.horizontal(|ui| {
                ui.label(RichText::new("Installation Status").size(15.0).strong());
                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    if let Some(rep) = &self.report {
                        if let Some(label) = &rep.check.matched_version_label {
                            badge(ui, label, Color32::from_rgb(40, 110, 70));
                        } else if rep.check.valid_dir {
                            badge(ui, "Unverified PR Binary", Color32::from_rgb(155, 105, 35));
                        } else {
                            badge(ui, "Invalid Folder", Color32::from_rgb(145, 50, 50));
                        }
                    }
                });
            });
            ui.add_space(6.0);

            let valid_dir = self.report.as_ref().is_some_and(|r| r.check.valid_dir);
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
                .unwrap_or(false);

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

            let format_comp = |h: &ComponentHealth| -> (String, Color32, &'static str, bool) {
                match h {
                    ComponentHealth::NotInstalled => (
                        "Not installed".to_string(),
                        Color32::from_rgb(175, 185, 200),
                        "Install",
                        false,
                    ),
                    ComponentHealth::UpToDate { version } => (
                        format!("Installed v{} (up to date)", version),
                        Color32::from_rgb(100, 210, 140),
                        "Reinstall",
                        true,
                    ),
                    ComponentHealth::UpdateAvailable { installed, available } => {
                        let text = if installed == available {
                            format!("Installed v{} (newer build available)", installed)
                        } else {
                            format!("v{} -> v{} available", installed, available)
                        };
                        (text, Color32::from_rgb(120, 195, 255), "Update", true)
                    }
                    ComponentHealth::ModifiedExternally { version, details } => (
                        format!("v{} modified ({})", version, details),
                        Color32::from_rgb(240, 180, 75),
                        "Repair",
                        true,
                    ),
                    ComponentHealth::Unmanaged { details } => (
                        details.clone(),
                        Color32::from_rgb(240, 180, 75),
                        "Adopt",
                        true,
                    ),
                }
            };

            if !valid_dir {
                ui.label(
                    RichText::new(
                        "Select a valid Project Reality: BF2 directory containing PRBF2.exe and RendDX9.dll.",
                    )
                    .color(Color32::from_rgb(225, 140, 110)),
                );
            } else {
                // Component 1: PR Opti
                let (opti_txt, opti_col, opti_btn, opti_installed) = format_comp(&opti_health);
                card_frame(Color32::from_rgb(27, 32, 39)).show(ui, |ui| {
                    ui.horizontal(|ui| {
                        ui.vertical(|ui| {
                            ui.label(
                                RichText::new("PR Opti (Performance)")
                                    .size(13.5)
                                    .strong()
                                    .color(Color32::from_rgb(230, 236, 245)),
                            );
                            ui.label(
                                RichText::new("pr_opti.dll + thread-safe Memory.dll — CPU/render & load-time optimizations")
                                    .size(11.5)
                                    .color(Color32::from_rgb(145, 156, 172)),
                            );
                            ui.label(RichText::new(opti_txt).size(12.0).color(opti_col));
                        });
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            if ui
                                .add_enabled(can_act && opti_installed, egui::Button::new("Uninstall"))
                                .clicked()
                            {
                                self.trigger_uninstall(InstallComponents::OPTI_ONLY);
                            }
                            let btn = egui::Button::new(
                                RichText::new(opti_btn).strong().color(Color32::WHITE),
                            )
                            .fill(Color32::from_rgb(46, 118, 200));
                            if ui.add_enabled(can_act, btn).clicked() {
                                self.trigger_install(InstallComponents::OPTI_ONLY);
                            }
                        });
                    });
                });

                ui.add_space(6.0);

                // Component 2: PR QoL
                let (qol_txt, qol_col, qol_btn, qol_installed) = format_comp(&qol_health);
                card_frame(Color32::from_rgb(27, 32, 39)).show(ui, |ui| {
                    ui.horizontal(|ui| {
                        ui.vertical(|ui| {
                            ui.label(
                                RichText::new("PR QoL (Quality of Life & Retail Bugfixes)")
                                    .size(13.5)
                                    .strong()
                                    .color(Color32::from_rgb(230, 236, 245)),
                            );
                            ui.label(
                                RichText::new("pr_qol.dll — Raw Input, net interp fix, frame pacer, 8km wobble & retail fixes (leaves Memory.dll untouched)")
                                    .size(11.5)
                                    .color(Color32::from_rgb(145, 156, 172)),
                            );
                            ui.label(RichText::new(qol_txt).size(12.0).color(qol_col));
                        });
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            if ui
                                .add_enabled(can_act && qol_installed, egui::Button::new("Uninstall"))
                                .clicked()
                            {
                                self.trigger_uninstall(InstallComponents::QOL_ONLY);
                            }
                            let btn = egui::Button::new(
                                RichText::new(qol_btn).strong().color(Color32::WHITE),
                            )
                            .fill(Color32::from_rgb(56, 138, 112));
                            if ui.add_enabled(can_act && qol_available, btn).clicked() {
                                self.trigger_install(InstallComponents::QOL_ONLY);
                            }
                        });
                    });
                });

                ui.add_space(6.0);

                // Component 3: OpenAL Soft 3D Audio + HRTF (BF2OpenAL.dll)
                let (oal_txt, oal_col, oal_btn, oal_installed) = format_comp(&openal_health);
                card_frame(Color32::from_rgb(27, 32, 39)).show(ui, |ui| {
                    ui.horizontal(|ui| {
                        ui.vertical(|ui| {
                            ui.label(
                                RichText::new("OpenAL Soft 3D Audio + HRTF (Optional)")
                                    .size(13.5)
                                    .strong()
                                    .color(Color32::from_rgb(230, 236, 245)),
                            );
                            ui.label(
                                RichText::new("BF2OpenAL.dll (OpenAL Soft 1.25.2 + EAX 3.0/5.0 + HRTF + Hot-Plug; backs up stock Creative DLL)")
                                    .size(11.5)
                                    .color(Color32::from_rgb(145, 156, 172)),
                            );
                            let status_line = if !oal_installed && !openal_available {
                                "Not in current release source (build runtime/openal/build_openal.sh for local install)".to_string()
                            } else {
                                oal_txt
                            };
                            ui.label(RichText::new(status_line).size(12.0).color(oal_col));
                        });
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            if ui
                                .add_enabled(can_act && oal_installed, egui::Button::new("Restore Stock"))
                                .clicked()
                            {
                                self.trigger_uninstall(InstallComponents::OPENAL_ONLY);
                            }
                            let btn = egui::Button::new(
                                RichText::new(oal_btn).strong().color(Color32::WHITE),
                            )
                            .fill(Color32::from_rgb(122, 92, 180));
                            if ui.add_enabled(can_act && openal_available, btn).clicked() {
                                self.trigger_install(InstallComponents::OPENAL_ONLY);
                            }
                        });
                    });
                });

                if let Some(rep) = &self.report {
                    if rep.check.d3d9_chain_present {
                        ui.add_space(4.0);
                        ui.label(
                            RichText::new("Chaining active: existing third-party d3d9.dll -> d3d9_chain.dll")
                                .size(12.0)
                                .color(Color32::from_rgb(145, 185, 230)),
                        );
                    } else if rep.state.is_none()
                        && rep.check.d3d9_dll_sha256.is_some()
                        && !rep.check.d3d9_is_propti_loader
                    {
                        ui.add_space(4.0);
                        ui.label(
                            RichText::new("Detected an existing third-party d3d9.dll (e.g. DXVK/ReShade). On install, it will be preserved as d3d9_chain.dll and chained automatically.")
                                .size(12.0)
                                .color(Color32::from_rgb(235, 195, 110)),
                        );
                    }
                }

                ui.add_space(8.0);
                let any_installed = opti_installed || qol_installed || oal_installed;
                ui.horizontal(|ui| {
                    let all_label = if openal_available {
                        "Install / Update All"
                    } else {
                        "Install / Update Both"
                    };
                    let all_btn = egui::Button::new(
                        RichText::new(all_label)
                            .strong()
                            .color(Color32::WHITE),
                    )
                    .fill(Color32::from_rgb(46, 118, 200))
                    .min_size(Vec2::new(155.0, 30.0));
                    if ui
                        .add_enabled(can_act && qol_available, all_btn)
                        .clicked()
                    {
                        self.trigger_install(if openal_available {
                            InstallComponents::ALL
                        } else {
                            InstallComponents::BOTH
                        });
                    }

                    ui.add_space(6.0);
                    let uninstall_all_btn = egui::Button::new("Uninstall All / Restore Stock")
                        .min_size(Vec2::new(175.0, 30.0));
                    if ui
                        .add_enabled(can_act && any_installed, uninstall_all_btn)
                        .clicked()
                    {
                        self.trigger_uninstall(InstallComponents::ALL);
                    }
                });

                ui.add_space(6.0);
                ui.checkbox(
                    &mut self.purge_config_on_uninstall,
                    "Also delete .ini and .log files for uninstalled component(s)",
                );
            }
        });

        ui.add_space(10.0);

        // 2. Release Source card
        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.label(RichText::new("Update Source").size(15.0).strong());
            ui.add_space(6.0);

            let mut source_changed = false;
            ui.horizontal(|ui| {
                source_changed |= ui
                    .radio_value(&mut self.prefs.source_kind, SourceKind::GitHub, "GitHub Releases")
                    .changed();
                source_changed |= ui
                    .radio_value(&mut self.prefs.source_kind, SourceKind::LocalDir, "Local DLL Folder")
                    .changed();
                source_changed |= ui
                    .radio_value(&mut self.prefs.source_kind, SourceKind::LocalZip, "Local ZIP Bundle")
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

            ui.add_space(6.0);
            match self.prefs.source_kind {
                SourceKind::GitHub => {
                    ui.horizontal(|ui| {
                        ui.label("Repository:");
                        if ui
                            .add(
                                egui::TextEdit::singleline(&mut self.prefs.github_repo)
                                    .desired_width(280.0)
                                    .hint_text("owner/prbf2-opti"),
                            )
                            .changed()
                        {
                            self.prefs.save();
                        }
                        if ui.button("Open Releases").clicked() {
                            let _ = open::that(github_releases_page_url(&self.prefs.github_repo));
                        }
                    });
                    if ui
                        .checkbox(
                            &mut self.prefs.auto_check_on_startup,
                            "Check GitHub for updates automatically on startup",
                        )
                        .changed()
                    {
                        self.prefs.save();
                    }
                }
                SourceKind::LocalDir => {
                    ui.horizontal(|ui| {
                        ui.label("DLL Folder:");
                        if ui
                            .add(
                                egui::TextEdit::singleline(&mut self.prefs.local_dir)
                                    .desired_width(ui.available_width() - 90.0)
                                    .hint_text("Path to runtime/build containing the 3 DLLs"),
                            )
                            .changed()
                        {
                            self.prefs.save();
                        }
                        if ui.button("Browse...").clicked() {
                            if let Some(dir) = rfd::FileDialog::new()
                                .set_title("Select folder containing pr_opti.dll, Memory.dll, d3d9.dll")
                                .pick_folder()
                            {
                                self.prefs.local_dir = dir.to_string_lossy().into_owned();
                                self.prefs.save();
                                self.trigger_check_updates();
                            }
                        }
                    });
                }
                SourceKind::LocalZip => {
                    ui.horizontal(|ui| {
                        ui.label("ZIP Bundle:");
                        if ui
                            .add(
                                egui::TextEdit::singleline(&mut self.prefs.local_zip)
                                    .desired_width(ui.available_width() - 90.0)
                                    .hint_text("Path to pr-opti-runtime-vX.Y.Z.zip"),
                            )
                            .changed()
                        {
                            self.prefs.save();
                        }
                        if ui.button("Browse...").clicked() {
                            if let Some(file) = rfd::FileDialog::new()
                                .add_filter("ZIP bundle", &["zip"])
                                .pick_file()
                            {
                                self.prefs.local_zip = file.to_string_lossy().into_owned();
                                self.prefs.save();
                                self.trigger_check_updates();
                            }
                        }
                    });
                }
                SourceKind::CustomManifestUrl => {
                    ui.horizontal(|ui| {
                        ui.label("Manifest URL:");
                        if ui
                            .add(
                                egui::TextEdit::singleline(&mut self.prefs.custom_manifest_url)
                                    .desired_width(ui.available_width() - 20.0)
                                    .hint_text("https://.../manifest.json or file:///.../manifest.json"),
                            )
                            .changed()
                        {
                            self.prefs.save();
                        }
                    });
                }
            }

            if let Some(m) = &self.manifest {
                ui.add_space(6.0);
                ui.separator();
                ui.horizontal(|ui| {
                    let mut parts = vec![format!("PR Opti v{}", m.version)];
                    if let Some(qv) = m.effective_qol_version() {
                        parts.push(format!("PR QoL v{}", qv));
                    }
                    if m.runtime.files.contains_key(DLL_BF2_OPENAL) {
                        parts.push("OpenAL Soft v1.25.2".to_string());
                    }
                    let avail_text = format!("Available: {}", parts.join("  |  "));
                    ui.label(
                        RichText::new(avail_text)
                            .strong()
                            .color(Color32::from_rgb(130, 210, 150)),
                    );
                    if !m.released_at.is_empty() {
                        ui.label(
                            RichText::new(format!("({})", m.released_at))
                                .color(Color32::from_rgb(150, 160, 175)),
                        );
                    }
                });
                if !m.notes.is_empty() {
                    ui.label(RichText::new(&m.notes).size(12.0));
                }
            } else if let Some(err) = &self.manifest_error {
                ui.add_space(6.0);
                ui.label(
                    RichText::new(err)
                        .size(12.0)
                        .color(Color32::from_rgb(230, 125, 115)),
                );
            }
        });

        // 3. Activity log
        if !self.activity_log.is_empty() {
            ui.add_space(10.0);
            card_frame(Color32::from_rgb(28, 32, 39)).show(ui, |ui| {
                ui.horizontal(|ui| {
                    ui.label(RichText::new("Activity Log").size(13.0).strong());
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        if ui.small_button("Clear").clicked() {
                            self.activity_log.clear();
                        }
                    });
                });
                ui.add_space(4.0);
                for line in self.activity_log.iter().rev().take(8).rev() {
                    ui.label(
                        RichText::new(line)
                            .monospace()
                            .size(11.5)
                            .color(Color32::from_rgb(185, 195, 210)),
                    );
                }
            });
        }
    }

    fn draw_settings_tab(&mut self, ui: &mut egui::Ui) {
        let valid_dir = self.report.as_ref().is_some_and(|r| r.check.valid_dir);
        let ini_path = self.game_dir_path().join(INI_FILE_NAME);

        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.horizontal(|ui| {
                ui.label(RichText::new("Presets:").strong());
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
            });

            ui.add_space(8.0);
            ui.horizontal(|ui| {
                let save_btn = egui::Button::new(
                    RichText::new("Save pr_opti.ini").strong().color(Color32::WHITE),
                )
                .fill(Color32::from_rgb(46, 118, 200));
                if ui.add_enabled(valid_dir, save_btn).clicked() {
                    match self.ini_cfg.save_to_file(&ini_path) {
                        Ok(()) => {
                            self.ini_dirty = false;
                            let msg = format!("Saved {}", ini_path.display());
                            self.push_log(msg.clone());
                            self.status_banner = Some((Color32::from_rgb(90, 195, 130), msg));
                        }
                        Err(e) => {
                            self.status_banner = Some((Color32::from_rgb(225, 100, 100), e));
                        }
                    }
                }
                if ui.add_enabled(valid_dir, egui::Button::new("Reload")).clicked() {
                    self.ini_dirty = false;
                    let dir = self.game_dir_path();
                    self.reload_ini_if_needed(&dir);
                }
                if self.ini_dirty {
                    ui.label(
                        RichText::new("Unsaved changes")
                            .color(Color32::from_rgb(240, 190, 90)),
                    );
                }
            });
        });

        ui.add_space(8.0);

        let mut changed = false;

        // Master switches
        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.label(RichText::new("General").size(14.0).strong());
            changed |= ui
                .checkbox(&mut self.ini_cfg.enabled, "Enable PR Opti runtime hooks (enabled)")
                .changed();
            changed |= ui
                .checkbox(&mut self.ini_cfg.log, "Write startup & shutdown stats to pr_opti.log (log)")
                .changed();
        });

        ui.add_space(8.0);

        // Tier 1
        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.label(
                RichText::new("Tier 1 — Single-Threaded CPU Optimizations")
                    .size(14.0)
                    .strong(),
            );
            changed |= ui
                .checkbox(&mut self.ini_cfg.cull, "Occluder culling prep & flat plane arena (cull)")
                .changed();
            changed |= ui
                .checkbox(&mut self.ini_cfg.sim, "Flat ObjectMgr / PhysicsNode / FrameInterp updates (sim)")
                .changed();
            changed |= ui
                .checkbox(&mut self.ini_cfg.light_fast, "Fast-skip empty visible light gather (light_fast)")
                .changed();
            changed |= ui
                .checkbox(&mut self.ini_cfg.rashader, "Direct D3D9 shader constant binding (rashader)")
                .changed();
        });

        ui.add_space(8.0);

        // Tier 2 MT
        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.label(
                RichText::new("Tier 2 — Worker-Thread Parallelization (uses thread-safe Memory.dll)")
                    .size(14.0)
                    .strong(),
            );
            changed |= ui
                .checkbox(&mut self.ini_cfg.mt_cull, "Parallel occluder culling (mt_cull)")
                .changed();
            changed |= ui
                .checkbox(&mut self.ini_cfg.mt_enqueue, "Parallel ObjectDrawer enqueue & queue merge (mt_enqueue)")
                .changed();
            changed |= ui
                .checkbox(&mut self.ini_cfg.mt_overlap, "Async ParticleMgr / BfSound overlap (mt_overlap)")
                .changed();
            changed |= ui
                .checkbox(&mut self.ini_cfg.mt_overgrowth, "Parallel OverGrowth culling & StaticMesh enqueue (mt_overgrowth)")
                .changed();
            ui.horizontal(|ui| {
                ui.label("Worker threads (0 = auto, recommended 4):");
                changed |= ui
                    .add(egui::Slider::new(&mut self.ini_cfg.threads, 0..=16))
                    .changed();
            });
        });

        ui.add_space(8.0);

        // Load-time L1-L8
        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.label(
                RichText::new("Load-Time Optimizations (100% Client-Side)")
                    .size(14.0)
                    .strong(),
            );
            changed |= ui
                .checkbox(&mut self.ini_cfg.fast_gamespy_check, "Bypass dead GameSpy availability timeout (fast_gamespy_check)")
                .changed();
            changed |= ui
                .checkbox(&mut self.ini_cfg.skip_first_shader_reload, "Skip redundant first-load shader reload (skip_first_shader_reload)")
                .changed();
            changed |= ui
                .checkbox(&mut self.ini_cfg.single_read_cfx, "Fix double-read .cfx shader cache bug (single_read_cfx)")
                .changed();
            changed |= ui
                .checkbox(&mut self.ini_cfg.fast_archive_index, "Unified O(1) archive hash index (fast_archive_index)")
                .changed();
            changed |= ui
                .checkbox(&mut self.ini_cfg.fast_console, "Zero-alloc console parser & O(1) lookup (fast_console)")
                .changed();
            changed |= ui
                .checkbox(&mut self.ini_cfg.tex_prefetch, "Parallel ZIP DDS inflate prefetch during load (tex_prefetch)")
                .changed();
            changed |= ui
                .checkbox(&mut self.ini_cfg.fast_hud_init, "O(1) HUD texture & NameTree cache (fast_hud_init)")
                .changed();
            changed |= ui
                .checkbox(
                    &mut self.ini_cfg.deferred_shaders,
                    "Lazy deferred shader compile — off by default to avoid mid-match hitches (deferred_shaders)",
                )
                .changed();
        });

        if changed {
            self.ini_dirty = true;
        }
    }

    fn draw_qol_tab(&mut self, ui: &mut egui::Ui) {
        let valid_dir = self.report.as_ref().is_some_and(|r| r.check.valid_dir);
        let qol_path = self.game_dir_path().join(QOL_INI_FILE_NAME);

        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.horizontal(|ui| {
                ui.label(RichText::new("Presets:").strong());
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
            });

            ui.add_space(8.0);
            ui.horizontal(|ui| {
                let save_btn = egui::Button::new(
                    RichText::new("Save pr_qol.ini").strong().color(Color32::WHITE),
                )
                .fill(Color32::from_rgb(46, 118, 200));
                if ui.add_enabled(valid_dir, save_btn).clicked() {
                    match self.qol_cfg.save_to_file(&qol_path) {
                        Ok(()) => {
                            self.qol_dirty = false;
                            let msg = format!("Saved {}", qol_path.display());
                            self.push_log(msg.clone());
                            self.status_banner = Some((Color32::from_rgb(90, 195, 130), msg));
                        }
                        Err(e) => {
                            self.status_banner = Some((Color32::from_rgb(225, 100, 100), e));
                        }
                    }
                }
                if ui.add_enabled(valid_dir, egui::Button::new("Reload")).clicked() {
                    self.qol_dirty = false;
                    let dir = self.game_dir_path();
                    self.reload_qol_if_needed(&dir);
                }
                if self.qol_dirty {
                    ui.label(
                        RichText::new("Unsaved changes")
                            .color(Color32::from_rgb(240, 190, 90)),
                    );
                }
            });
        });

        ui.add_space(8.0);
        let mut changed = false;

        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.label(RichText::new("General").size(14.0).strong());
            changed |= ui
                .checkbox(&mut self.qol_cfg.enabled, "Enable PR QoL hooks (enabled)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.log, "Write hook status & stats to pr_qol.log (log)")
                .changed();
        });

        ui.add_space(8.0);
        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.label(RichText::new("Input Modernization").size(14.0).strong());
            changed |= ui
                .checkbox(&mut self.qol_cfg.raw_input, "Raw Input (WM_INPUT) mouse aiming — eliminates 1k-8kHz DI overflow & 15.6ms jitter (raw_input)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.kbd_overflow_fix, "Keyboard DirectInput overflow fix — 1024-event buffer & non-destructive drain (kbd_overflow_fix)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_look_deadzone, "Remove 0.001 sim-tick look deadzone — fixes high-DPI micro-aim snap-back (fix_look_deadzone)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_axis_quantization, "Carry 1/2048 mouse-look quantization residual across 30 Hz ticks (fix_axis_quantization)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_dropped_taps, "Preserve sub-33ms mouse clicks & key taps at 30 Hz sim ticks (fix_dropped_taps)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_joystick_freeze, "Fix joystick / HOTAS disconnect infinite Acquire() freeze (fix_joystick_freeze)")
                .changed();
        });

        ui.add_space(8.0);
        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.label(RichText::new("Network Compensation, Socket & Remote Interpolation").size(14.0).strong());
            changed |= ui
                .checkbox(&mut self.qol_cfg.net_interp_fix, "Prevent setConnectionType from clobbering GSInterpolationTime (net_interp_fix)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.force_lan_rate, "Promote connection tier to Tier 5 / LAN rates (force_lan_rate)")
                .changed();
            ui.horizontal(|ui| {
                ui.label("Interpolation ms (50-200, default 100):");
                changed |= ui
                    .add(egui::Slider::new(&mut self.qol_cfg.interp_ms, 50..=200))
                    .changed();
            });
            ui.horizontal(|ui| {
                ui.label("Extrapolation ms (50-1200, default 200):");
                changed |= ui
                    .add(egui::Slider::new(&mut self.qol_cfg.extrap_ms, 50..=1200))
                    .changed();
            });
            changed |= ui
                .checkbox(&mut self.qol_cfg.net_socket_tuning, "Raise UDP socket buffers (512KB recv / 256KB send) & disable SIO_UDP_CONNRESET (net_socket_tuning)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.net_qos_priority, "Windows qWave QoS / WMM AudioVideo prioritization on game UDP flow [opt-in] (net_qos_priority)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_remote_soldier_interp, "Smooth remote soldier yaw & look-angle interpolation + 360-deg seam fix (fix_remote_soldier_interp)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_remote_turret_interp, "Fix remote turret extrapolation ring-index bug & 360-deg seam wrap (fix_remote_turret_interp)")
                .changed();
        });

        ui.add_space(8.0);
        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.label(RichText::new("Hybrid Frame Pacer & Display Latency").size(14.0).strong());
            changed |= ui
                .checkbox(&mut self.qol_cfg.frame_pacer, "Enable hybrid WaitableTimer + QPC frame pacer & polite GPU fence wait (frame_pacer)")
                .changed();
            ui.horizontal(|ui| {
                ui.label("In-game FPS cap (0 = engine lockFPS):");
                changed |= ui
                    .add(egui::Slider::new(&mut self.qol_cfg.fps_cap_game, 0..=300))
                    .changed();
            });
            ui.horizontal(|ui| {
                ui.label("Menu FPS cap (0 = uncapped):");
                changed |= ui
                    .add(egui::Slider::new(&mut self.qol_cfg.fps_cap_menu, 0..=240))
                    .changed();
            });
            ui.horizontal(|ui| {
                ui.label("Unfocused / Alt-Tab FPS cap (0 = default):");
                changed |= ui
                    .add(egui::Slider::new(&mut self.qol_cfg.fps_cap_unfocused, 0..=120))
                    .changed();
            });
            ui.horizontal(|ui| {
                ui.label("GPU Render-Ahead Limit:");
                changed |= ui
                    .radio_value(&mut self.qol_cfg.render_ahead_limit, 0, "Default (2, best FPS)")
                    .changed();
                changed |= ui
                    .radio_value(&mut self.qol_cfg.render_ahead_limit, 1, "Strict 0-Queue Sync (1, lowest latency)")
                    .changed();
            });
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_interp_time_precision, "Double-precision frame-interpolation clock delta — prevents stutter after 2+ hrs (fix_interp_time_precision)")
                .changed();
        });

        ui.add_space(8.0);
        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.label(RichText::new("Verified Retail PR Bugfixes & Audio/Graphics Fidelity").size(14.0).strong());
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_minimap_laa, "Minimap LAA (>2 GB) icon fix (fix_minimap_laa)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_audio_ram, "4 GB+ RAM audio detection wrap fix (fix_audio_ram)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_water_snap, "3D water 25-30s animation snap fix (fix_water_snap)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_global_time_precision, "Double-precision shader GlobalTime & per-map reset (fix_global_time_precision)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_water_ring_guard, "256-cell water ring buffer overflow guard (fix_water_ring_guard)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_ground_fx_mat, "GroundEffectBundle raycast hit-material fix (fix_ground_fx_mat)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_logo_url, "ServerLogoManager URL path-traversal filter (fix_logo_url)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_first_spawn_kit, "First-spawn kit selection desync fix (fix_first_spawn_kit)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_large_map_jitter, "8km map border visual wobble fix — double-precision camera-relative WVP (fix_large_map_jitter)")
                .changed();
            ui.horizontal(|ui| {
                ui.label("World anisotropic filtering (lifts retail 2x terrain/static & 4x road/vehicle caps):");
                let cur_label = match self.qol_cfg.anisotropy {
                    0 => "Vanilla (2x/4x)".to_string(),
                    n => format!("{}x AF", n),
                };
                egui::ComboBox::from_id_salt("qol_aniso_combo")
                    .selected_text(cur_label)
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
            });
            if self.qol_cfg.anisotropy >= 2 {
                ui.horizontal(|ui| {
                    ui.label("  World texture mipmap LOD bias (aniso_lod_bias; 0.00 = stock, -0.25..-0.50 = crisper):");
                    changed |= ui
                        .add(egui::Slider::new(&mut self.qol_cfg.aniso_lod_bias, -1.0..=0.0).fixed_decimals(2))
                        .changed();
                });
            }
            changed |= ui
                .checkbox(&mut self.qol_cfg.msaa_atoc, "MSAA Alpha-to-Coverage for fences/wires/cutouts & AMD/Intel ATOC fix (msaa_atoc)")
                .changed();
            ui.horizontal(|ui| {
                ui.label("Dynamic shadow map resolution (shadow_map_size; stock PR is 1024px):");
                let sm_label = match self.qol_cfg.shadow_map_size {
                    0 => "Stock (1024px)".to_string(),
                    1024 => "1024px".to_string(),
                    2048 => "2048px (Recommended)".to_string(),
                    4096 => "4096px (Ultra)".to_string(),
                    n => format!("{}px", n),
                };
                egui::ComboBox::from_id_salt("qol_shadow_res_combo")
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
            });
            changed |= ui
                .checkbox(&mut self.qol_cfg.shadow_stabilize, "World-space texel-grid snapped sun shadows — eliminates shimmering/crawling (shadow_stabilize)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.fix_audio_doppler, "Audio Doppler teleport & supersonic velocity spike clamp (fix_audio_doppler)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.audio_hotplug, "Audio output hot-plug monitor & OpenAL Soft device reopen (audio_hotplug)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.audio_render_listener, "Render-rate 3D audio listener orientation — eliminates 33ms HRTF stepping on 120-240Hz displays (audio_render_listener)")
                .changed();
            ui.horizontal(|ui| {
                ui.label("Simultaneous 3D audio voices (audio_max_voices; retail High caps at 32):");
                let mv_label = match self.qol_cfg.audio_max_voices {
                    0 => "Stock (16/32/32/128)".to_string(),
                    64 => "64 voices".to_string(),
                    128 => "128 voices (Recommended)".to_string(),
                    n => format!("{} voices", n),
                };
                egui::ComboBox::from_id_salt("qol_audio_max_voices_combo")
                    .selected_text(mv_label)
                    .show_ui(ui, |ui| {
                        for (val, label) in [
                            (0, "Stock (16/32/32/128)"),
                            (64, "64 voices"),
                            (128, "128 voices (Recommended)"),
                        ] {
                            changed |= ui
                                .selectable_value(&mut self.qol_cfg.audio_max_voices, val, label)
                                .changed();
                        }
                    });
            });
            ui.horizontal(|ui| {
                ui.label("OpenAL Soft binaural HRTF 3D audio (audio_hrtf; requires OpenAL Soft BF2OpenAL.dll):");
                let hrtf_label = match self.qol_cfg.audio_hrtf {
                    0 => "Auto / alsoft.ini",
                    1 => "On — Headphones (Recommended)",
                    2 => "Off — Speakers",
                    _ => "Auto / alsoft.ini",
                };
                egui::ComboBox::from_id_salt("qol_audio_hrtf_combo")
                    .selected_text(hrtf_label)
                    .show_ui(ui, |ui| {
                        for (val, label) in [
                            (0, "Auto / alsoft.ini"),
                            (1, "On — Headphones (Recommended)"),
                            (2, "Off — Speakers"),
                        ] {
                            changed |= ui
                                .selectable_value(&mut self.qol_cfg.audio_hrtf, val, label)
                                .changed();
                        }
                    });
            });
            changed |= ui
                .checkbox(&mut self.qol_cfg.audio_limiter, "OpenAL Soft output peak limiter — prevents artillery/explosion clipping (audio_limiter)")
                .changed();
            if let Some(rep) = &self.report {
                if rep.check.valid_dir {
                    let (oal_msg, oal_color) = if rep.check.bf2openal_is_openal_soft {
                        (
                            "Detected OpenAL Soft BF2OpenAL.dll — HRTF, EAX 3.0/5.0, peak limiter & live hot-plug active.",
                            Color32::from_rgb(100, 210, 140),
                        )
                    } else {
                        (
                            "Detected stock Creative 2005 BF2OpenAL.dll — install OpenAL Soft on the Install tab to enable HRTF & limiter.",
                            Color32::from_rgb(185, 195, 210),
                        )
                    };
                    ui.label(RichText::new(oal_msg).size(11.5).color(oal_color));
                }
            }
        });

        ui.add_space(8.0);
        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.label(RichText::new("Alt-Tab & Opt-In Ergonomics").size(14.0).strong());
            changed |= ui
                .checkbox(&mut self.qol_cfg.flash_on_load, "Flash taskbar icon when map load completes while unfocused (flash_on_load)")
                .changed();
            ui.horizontal(|ui| {
                ui.label("Unfocused game volume (1.0 = off, smooth fade, leaves PRMumble untouched):");
                changed |= ui
                    .add(egui::Slider::new(&mut self.qol_cfg.unfocused_volume, 0.0..=1.0).fixed_decimals(2))
                    .changed();
            });
            ui.horizontal(|ui| {
                ui.label("Menu / loading-screen volume (1.0 = off, leaves PRMumble untouched):");
                changed |= ui
                    .add(egui::Slider::new(&mut self.qol_cfg.loading_volume, 0.0..=1.0).fixed_decimals(2))
                    .changed();
            });
            ui.horizontal(|ui| {
                ui.label("Earplugs toggle hotkey (game-only WASAPI attenuation, PRMumble untouched):");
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
                egui::ComboBox::from_id_salt("qol_earplugs_key_combo")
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
                                .selectable_value(&mut self.qol_cfg.earplugs_key, vk, label)
                                .changed();
                        }
                    });
            });
            if self.qol_cfg.earplugs_key != 0 {
                ui.horizontal(|ui| {
                    ui.label("  Earplugs volume level (0.25 = 25% game volume):");
                    changed |= ui
                        .add(egui::Slider::new(&mut self.qol_cfg.earplugs_volume, 0.0..=1.0).fixed_decimals(2))
                        .changed();
                });
            }
            changed |= ui
                .checkbox(&mut self.qol_cfg.ultrawide_fov, "Ultrawide Hor+ FOV beyond 16:9 (ultrawide_fov)")
                .changed();
            changed |= ui
                .checkbox(&mut self.qol_cfg.zoom_sens_scale, "Uniform Soldier Aiming / focal-length optic zoom scaling (<= retail cap) (zoom_sens_scale)")
                .changed();
            if self.qol_cfg.zoom_sens_scale {
                ui.horizontal(|ui| {
                    ui.label("  USA Monitor Distance Coeff (0.00 = focal-length, 1.00 = linear FOV, 1.33 = BF4 USA):");
                    changed |= ui
                        .add(egui::Slider::new(&mut self.qol_cfg.zoom_sens_coeff, 0.0..=2.0).fixed_decimals(2))
                        .changed();
                });
            }
            ui.horizontal(|ui| {
                ui.label("ADS sensitivity multiplier (1.00 = retail, applies to 1x irons/RDS too, <= retail cap):");
                changed |= ui
                    .add(egui::Slider::new(&mut self.qol_cfg.ads_sens_scale, 0.1..=1.0).fixed_decimals(2))
                    .changed();
            });
        });

        if changed {
            self.qol_dirty = true;
        }
    }

    fn draw_diagnostics_tab(&mut self, ui: &mut egui::Ui) {
        // Linux / Wine / Proton helper (shown prominently on Linux, collapsible elsewhere)
        if cfg!(target_os = "linux") {
            self.draw_wine_helper_card(ui);
            ui.add_space(10.0);
        }

        // Binary hashes & safety override
        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.horizontal(|ui| {
                ui.label(RichText::new("File Verification (SHA-256)").size(14.0).strong());
                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    if ui.small_button("Open Game Folder").clicked() {
                        let _ = open::that(self.game_dir_path());
                    }
                });
            });
            ui.add_space(6.0);

            if let Some(rep) = &self.report {
                egui::Grid::new("hash_grid")
                    .num_columns(2)
                    .spacing([16.0, 4.0])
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
                            ui.label(RichText::new(name).monospace());
                            match h {
                                Some(hash) => {
                                    let suffix = if name == DLL_MEMORY && rep.check.is_stock_memory_dll {
                                        " (stock retail)"
                                    } else if name == DLL_BF2_OPENAL && rep.check.is_stock_bf2openal_dll {
                                        " (stock Creative 2005)"
                                    } else if name == DLL_BF2_OPENAL && rep.check.bf2openal_is_openal_soft {
                                        " (OpenAL Soft)"
                                    } else {
                                        ""
                                    };
                                    ui.label(
                                        RichText::new(format!("{}{}", short_hash(hash), suffix))
                                            .monospace()
                                            .color(Color32::from_rgb(175, 190, 210)),
                                    )
                                    .on_hover_text(hash);
                                }
                                None => {
                                    ui.label(
                                        RichText::new("(not present)")
                                            .color(Color32::from_rgb(130, 138, 150)),
                                    );
                                }
                            }
                            ui.end_row();
                        }
                        if rep.check.d3d9_chain_present {
                            ui.label(RichText::new(DLL_D3D9_CHAIN).monospace());
                            ui.label(
                                RichText::new("present (chained)")
                                    .color(Color32::from_rgb(130, 195, 255)),
                            );
                            ui.end_row();
                        }
                    });
            } else {
                ui.label("No game folder selected.");
            }

            ui.add_space(6.0);
            if ui
                .checkbox(
                    &mut self.prefs.allow_unverified_game,
                    "Allow installing on unverified PRBF2.exe / RendDX9.dll builds (advanced)",
                )
                .changed()
            {
                self.prefs.save();
            }
        });

        ui.add_space(10.0);

        // pr_opti.log / pr_qol.log viewer
        card_frame(Color32::from_rgb(33, 38, 46)).show(ui, |ui| {
            ui.horizontal(|ui| {
                ui.label(RichText::new("Log Preview").size(14.0).strong());
                let mut switched = false;
                switched |= ui.selectable_value(&mut self.log_view, LogView::Opti, LOG_FILE_NAME).changed();
                switched |= ui.selectable_value(&mut self.log_view, LogView::Qol, QOL_LOG_FILE_NAME).changed();
                if switched {
                    let dir = self.game_dir_path();
                    self.refresh_log_preview(&dir);
                }
                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    if ui.small_button("Copy Log").clicked() {
                        ui.ctx().copy_text(self.log_preview.clone());
                        self.status_banner = Some((
                            Color32::from_rgb(90, 195, 130),
                            "Copied log preview to clipboard.".to_string(),
                        ));
                    }
                    if ui.small_button("Refresh").clicked() {
                        let dir = self.game_dir_path();
                        self.refresh_log_preview(&dir);
                    }
                });
            });
            ui.add_space(4.0);
            egui::ScrollArea::vertical()
                .id_salt("log_scroll")
                .max_height(180.0)
                .show(ui, |ui| {
                    ui.add(
                        egui::TextEdit::multiline(&mut self.log_preview.as_str())
                            .font(egui::TextStyle::Monospace)
                            .desired_width(f32::INFINITY),
                    );
                });
        });
    }

    fn draw_wine_helper_card(&mut self, ui: &mut egui::Ui) {
        card_frame(Color32::from_rgb(33, 40, 50)).show(ui, |ui| {
            ui.label(
                RichText::new("Linux / Wine / Proton DLL Override Helper")
                    .size(14.0)
                    .strong(),
            );
            ui.add_space(4.0);
            ui.label(
                RichText::new(
                    "Under Wine/Proton, d3d9 defaults to builtin (DXVK), which ignores local d3d9.dll unless overridden. Set this launch option in Steam/Lutris, or patch user.reg in your prefix below:",
                )
                .size(12.0)
                .color(Color32::from_rgb(185, 195, 210)),
            );
            ui.add_space(4.0);
            ui.horizontal(|ui| {
                let snippet = "WINEDLLOVERRIDES=\"d3d9=n,b\" %command%";
                ui.monospace(snippet);
                if ui.small_button("Copy").clicked() {
                    ui.ctx().copy_text(snippet.to_string());
                    self.status_banner = Some((
                        Color32::from_rgb(90, 195, 130),
                        "Copied Steam/Proton launch option.".to_string(),
                    ));
                }
            });

            ui.add_space(8.0);
            ui.horizontal(|ui| {
                ui.label("Prefix (pfx):");
                if ui
                    .add(
                        egui::TextEdit::singleline(&mut self.prefs.wine_prefix)
                            .desired_width(ui.available_width() - 170.0)
                            .hint_text("Folder containing user.reg"),
                    )
                    .changed()
                {
                    self.prefs.save();
                }
                if ui.button("Browse...").clicked() {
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
                        .width(80.0)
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
                ui.add_space(4.0);
                ui.horizontal(|ui| match &status {
                    WineOverrideStatus::Configured => {
                        badge(ui, "user.reg: d3d9=native,builtin OK", Color32::from_rgb(40, 110, 70));
                    }
                    WineOverrideStatus::Missing => {
                        badge(ui, "user.reg: d3d9 override missing", Color32::from_rgb(155, 105, 35));
                        if ui.button("Add d3d9=native,builtin to user.reg").clicked() {
                            match apply_d3d9_override(&pfx_path) {
                                Ok(msg) => {
                                    self.push_log(msg.clone());
                                    self.status_banner =
                                        Some((Color32::from_rgb(90, 195, 130), msg));
                                }
                                Err(e) => {
                                    self.status_banner =
                                        Some((Color32::from_rgb(225, 100, 100), e));
                                }
                            }
                        }
                    }
                    WineOverrideStatus::OtherValue(val) => {
                        badge(
                            ui,
                            &format!("user.reg: d3d9=\"{}\"", val),
                            Color32::from_rgb(155, 105, 35),
                        );
                        if ui.button("Set to native,builtin").clicked() {
                            match apply_d3d9_override(&pfx_path) {
                                Ok(msg) => {
                                    self.push_log(msg.clone());
                                    self.status_banner =
                                        Some((Color32::from_rgb(90, 195, 130), msg));
                                }
                                Err(e) => {
                                    self.status_banner =
                                        Some((Color32::from_rgb(225, 100, 100), e));
                                }
                            }
                        }
                    }
                    WineOverrideStatus::UserRegNotFound => {
                        ui.label(
                            RichText::new("user.reg not found in selected prefix.")
                                .size(12.0)
                                .color(Color32::from_rgb(220, 130, 115)),
                        );
                    }
                });
            }
        });
    }
}

fn configure_visuals(ctx: &egui::Context) {
    let mut visuals = egui::Visuals::dark();
    visuals.window_rounding = Rounding::same(6.0);
    visuals.widgets.noninteractive.rounding = Rounding::same(5.0);
    visuals.widgets.inactive.rounding = Rounding::same(5.0);
    visuals.widgets.hovered.rounding = Rounding::same(5.0);
    visuals.widgets.active.rounding = Rounding::same(5.0);
    visuals.selection.bg_fill = Color32::from_rgb(46, 118, 200);
    ctx.set_visuals(visuals);
}

fn card_frame(bg: Color32) -> egui::Frame {
    egui::Frame::none()
        .fill(bg)
        .rounding(Rounding::same(6.0))
        .stroke(Stroke::new(1.0_f32, Color32::from_rgb(52, 60, 72)))
        .inner_margin(egui::Margin::same(12.0))
}

fn badge(ui: &mut egui::Ui, text: &str, bg: Color32) {
    egui::Frame::none()
        .fill(bg)
        .rounding(Rounding::same(4.0))
        .inner_margin(egui::Margin::symmetric(8.0, 2.0))
        .show(ui, |ui| {
            ui.label(RichText::new(text).size(11.5).strong().color(Color32::WHITE));
        });
}
