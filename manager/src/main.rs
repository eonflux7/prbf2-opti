#![cfg_attr(
    all(not(debug_assertions), target_os = "windows"),
    windows_subsystem = "windows"
)]

mod cli;
mod config_ini;
mod constants;
mod detect;
mod hash;
mod installer;
mod manifest;
mod qol_ini;
mod settings;
mod ui;
mod updater;
mod wine;

use cli::{maybe_run_cli, CliOutcome};
use constants::APP_NAME;

fn main() {
    updater::cleanup_old_self_update();

    let args: Vec<String> = std::env::args().collect();
    match maybe_run_cli(&args) {
        CliOutcome::Exit(code) => std::process::exit(code),
        CliOutcome::LaunchGui => {}
    }

    let options = eframe::NativeOptions {
        viewport: eframe::egui::ViewportBuilder::default()
            .with_title(APP_NAME)
            .with_inner_size([840.0, 680.0])
            .with_min_inner_size([680.0, 500.0]),
        ..Default::default()
    };

    if let Err(e) = eframe::run_native(
        APP_NAME,
        options,
        Box::new(|cc| Ok(Box::new(ui::ManagerApp::new(cc)))),
    ) {
        eprintln!("Failed to launch GUI: {}", e);
        std::process::exit(1);
    }
}
