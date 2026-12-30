#![cfg_attr(
    all(not(debug_assertions), target_os = "windows"),
    windows_subsystem = "windows"
)]

mod cli;
mod config_ini;
mod constants;
mod detect;
mod dxvk;
mod hash;
mod i18n;
mod installer;
mod manifest;
mod platform;
mod qol_ini;
mod settings;
mod support;
mod ui;
mod updater;
mod wine;

use cli::{maybe_run_cli, CliOutcome};
use constants::APP_NAME;

fn show_fatal_error(title: &str, msg: &str) {
    eprintln!("{}: {}", title, msg);
    rfd::MessageDialog::new()
        .set_level(rfd::MessageLevel::Error)
        .set_title(title)
        .set_description(msg)
        .show();
}

fn main() {
    updater::cleanup_old_self_update();

    let args: Vec<String> = std::env::args().collect();
    if cli::needs_console(&args) {
        platform::attach_parent_console_if_windows();
    }

    let initial_game_dir = match maybe_run_cli(&args) {
        CliOutcome::Exit(code) => std::process::exit(code),
        CliOutcome::LaunchGui(dir) => dir,
    };

    // In Windows GUI subsystem builds stderr is hidden, so surface unexpected main-thread panics in a native dialog.
    // Caught background worker panics skip the modal dialog so they are reported cleanly in the GUI error banner.
    std::panic::set_hook(Box::new(|info| {
        let msg = format!(
            "{} encountered an unexpected error:\n\n{}\n\nPlease report this issue with your support bundle.",
            APP_NAME, info
        );
        if platform::is_in_caught_worker() {
            eprintln!("Caught worker panic: {}", info);
        } else {
            show_fatal_error(&format!("{} — Unexpected Error", APP_NAME), &msg);
        }
    }));

    let options = eframe::NativeOptions {
        viewport: eframe::egui::ViewportBuilder::default()
            .with_title(APP_NAME)
            .with_icon(ui::app_icon_data())
            .with_inner_size([840.0, 680.0])
            .with_min_inner_size([680.0, 500.0]),
        ..Default::default()
    };

    if let Err(e) = eframe::run_native(
        APP_NAME,
        options,
        Box::new(move |cc| Ok(Box::new(ui::ManagerApp::new(cc, initial_game_dir)))),
    ) {
        let msg = format!(
            "Failed to launch {} GUI:\n\n{}\n\nMake sure your graphics driver supports OpenGL 2.0+, or use the headless CLI (--help).",
            APP_NAME, e
        );
        show_fatal_error(&format!("{} — Startup Failed", APP_NAME), &msg);
        std::process::exit(1);
    }
}
