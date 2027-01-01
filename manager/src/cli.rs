use std::path::PathBuf;

use crate::constants::{
    APP_NAME, APP_VERSION, DEFAULT_GITHUB_REPO, DXVK_DOWNLOAD_URL, DXVK_TARBALL_SHA256,
    DXVK_VERSION, OPENAL_SOFT_VERSION,
};
use crate::detect::discover_pr_installs;
use crate::dxvk::{
    download_dxvk_d3d9, install_dxvk_bytes, probe_vulkan_support, uninstall_dxvk,
};
use crate::hash::short_hash;
use crate::installer::{
    inspect_install, install_components, uninstall_components, InstallComponents, InstallHealth,
};
use crate::manifest::{compare_versions, is_prerelease_version, ReleaseChannel, UpdateSource};
use crate::platform::{is_elevated, probe_dir_writable};
use crate::support::export_support_bundle;
use crate::updater::{
    fetch_manifest, self_update_manager, source_allows_file_urls, stage_payload, write_update_cache,
};
use crate::wine::discover_wine_prefixes;

pub enum CliOutcome {
    LaunchGui(Option<PathBuf>),
    Exit(i32),
}

/// Returns `true` when the invocation should attach to the parent Windows console
/// (any CLI command, `--help`/`--version`, or invalid `gui` arguments).
pub fn needs_console(args: &[String]) -> bool {
    if args.len() <= 1 {
        return false;
    }
    if args[1] != "gui" {
        return true;
    }
    // Valid GUI relaunch shapes are `gui` or `gui --path <non-flag-value>`.
    if args.len() == 2 {
        return false;
    }
    !(args.len() == 4
        && args[2] == "--path"
        && !args[3].is_empty()
        && !args[3].starts_with("--"))
}

fn next_flag_value(args: &[String], i: &mut usize, flag: &str) -> Result<String, String> {
    *i += 1;
    match args.get(*i) {
        Some(v) if !v.is_empty() && !v.starts_with("--") => Ok(v.clone()),
        Some(v) => Err(format!(
            "Flag '{}' requires a value, but got flag '{}'.",
            flag, v
        )),
        None => Err(format!("Flag '{}' requires a value.", flag)),
    }
}

pub fn maybe_run_cli(args: &[String]) -> CliOutcome {
    if args.len() <= 1 {
        return CliOutcome::LaunchGui(None);
    }

    let cmd = args[1].as_str();
    match cmd {
        "-h" | "--help" | "help" => {
            print_help();
            return CliOutcome::Exit(0);
        }
        "-V" | "--version" | "version" => {
            println!("{} v{}", APP_NAME, APP_VERSION);
            return CliOutcome::Exit(0);
        }
        "gui" => {
            let mut path_arg: Option<PathBuf> = None;
            let mut i = 2;
            while i < args.len() {
                match args[i].as_str() {
                    "--path" => match next_flag_value(args, &mut i, "--path") {
                        Ok(v) => path_arg = Some(PathBuf::from(v)),
                        Err(e) => {
                            eprintln!("{}", e);
                            return CliOutcome::Exit(2);
                        }
                    },
                    other => {
                        eprintln!("Unknown flag '{}' for 'gui'.", other);
                        return CliOutcome::Exit(2);
                    }
                }
                i += 1;
            }
            return CliOutcome::LaunchGui(path_arg);
        }
        "status"
        | "install"
        | "update"
        | "uninstall"
        | "check-update"
        | "self-update"
        | "diag"
        | "vulkan-check"
        | "dxvk-install"
        | "dxvk-uninstall" => {}
        _ => {
            eprintln!("Unknown command '{}'. Run with --help for usage.", cmd);
            return CliOutcome::Exit(2);
        }
    }

    let mut path_arg: Option<PathBuf> = None;
    let mut repo_arg: Option<String> = None;
    let mut channel_arg: Option<ReleaseChannel> = None;
    let mut manifest_url_arg: Option<String> = None;
    let mut local_dir_arg: Option<PathBuf> = None;
    let mut bundle_arg: Option<PathBuf> = None;
    let mut out_arg: Option<PathBuf> = None;
    let mut allow_unverified = false;
    let mut purge_config = false;
    let mut opti_only = false;
    let mut qol_only = false;
    let mut openal_only = false;
    let mut with_openal = false;
    let mut no_openal = false;
    let mut borderless_flag = false;

    let mut i = 2;
    while i < args.len() {
        let flag = args[i].as_str();
        match flag {
            "--path" => match next_flag_value(args, &mut i, flag) {
                Ok(v) => path_arg = Some(PathBuf::from(v)),
                Err(e) => {
                    eprintln!("{}", e);
                    return CliOutcome::Exit(2);
                }
            },
            "--repo" => match next_flag_value(args, &mut i, flag) {
                Ok(v) => repo_arg = Some(v),
                Err(e) => {
                    eprintln!("{}", e);
                    return CliOutcome::Exit(2);
                }
            },
            "--channel" => match next_flag_value(args, &mut i, flag) {
                Ok(v) => match ReleaseChannel::parse(&v) {
                    Ok(ch) => channel_arg = Some(ch),
                    Err(e) => {
                        eprintln!("{}", e);
                        return CliOutcome::Exit(2);
                    }
                },
                Err(e) => {
                    eprintln!("{}", e);
                    return CliOutcome::Exit(2);
                }
            },
            "--manifest-url" => match next_flag_value(args, &mut i, flag) {
                Ok(v) => manifest_url_arg = Some(v),
                Err(e) => {
                    eprintln!("{}", e);
                    return CliOutcome::Exit(2);
                }
            },
            "--local-dir" => match next_flag_value(args, &mut i, flag) {
                Ok(v) => local_dir_arg = Some(PathBuf::from(v)),
                Err(e) => {
                    eprintln!("{}", e);
                    return CliOutcome::Exit(2);
                }
            },
            "--bundle" => match next_flag_value(args, &mut i, flag) {
                Ok(v) => bundle_arg = Some(PathBuf::from(v)),
                Err(e) => {
                    eprintln!("{}", e);
                    return CliOutcome::Exit(2);
                }
            },
            "--out" => match next_flag_value(args, &mut i, flag) {
                Ok(v) => out_arg = Some(PathBuf::from(v)),
                Err(e) => {
                    eprintln!("{}", e);
                    return CliOutcome::Exit(2);
                }
            },
            "--allow-unverified" | "--force" => allow_unverified = true,
            "--purge-config" => purge_config = true,
            "--opti-only" => opti_only = true,
            "--qol-only" => qol_only = true,
            "--openal-only" => openal_only = true,
            "--with-openal" => with_openal = true,
            "--no-openal" => no_openal = true,
            "--borderless" => borderless_flag = true,
            other => {
                eprintln!("Unknown flag '{}'", other);
                return CliOutcome::Exit(2);
            }
        }
        i += 1;
    }

    if with_openal && no_openal {
        eprintln!("Conflicting flags: --with-openal and --no-openal cannot be used together.");
        return CliOutcome::Exit(2);
    }
    if openal_only && no_openal {
        eprintln!("Conflicting flags: --openal-only and --no-openal cannot be used together.");
        return CliOutcome::Exit(2);
    }
    let openal_override = if with_openal {
        Some(true)
    } else if no_openal {
        Some(false)
    } else {
        None
    };

    let explicit_channel = channel_arg.is_some();
    let channel = channel_arg
        .or_else(|| {
            std::env::var("PR_OPTI_CHANNEL")
                .ok()
                .and_then(|s| ReleaseChannel::parse(&s).ok())
        })
        .unwrap_or_else(|| {
            if is_prerelease_version(APP_VERSION) {
                ReleaseChannel::Beta
            } else {
                ReleaseChannel::Stable
            }
        });

    let explicit_source = repo_arg.is_some()
        || explicit_channel
        || manifest_url_arg.is_some()
        || local_dir_arg.is_some()
        || bundle_arg.is_some();

    let source = if let Some(dir) = local_dir_arg {
        UpdateSource::LocalDir(dir)
    } else if let Some(zip) = bundle_arg {
        UpdateSource::LocalZip(zip)
    } else if let Some(url) = manifest_url_arg {
        UpdateSource::ManifestUrl(url)
    } else if let Ok(url) = std::env::var("PR_OPTI_MANIFEST_URL") {
        if !url.trim().is_empty() {
            UpdateSource::ManifestUrl(url)
        } else {
            UpdateSource::GitHubRepo {
                repo: repo_arg
                    .or_else(|| std::env::var("PR_OPTI_REPO").ok())
                    .unwrap_or_else(|| DEFAULT_GITHUB_REPO.to_string()),
                channel,
            }
        }
    } else {
        UpdateSource::GitHubRepo {
            repo: repo_arg
                .or_else(|| std::env::var("PR_OPTI_REPO").ok())
                .unwrap_or_else(|| DEFAULT_GITHUB_REPO.to_string()),
            channel,
        }
    };

    if cmd == "vulkan-check" {
        let preflight = probe_vulkan_support();
        println!("Vulkan preflight: {}", preflight.summary_line());
        for adapter in &preflight.adapters {
            let kind = if adapter.is_discrete {
                "discrete"
            } else if adapter.is_integrated {
                "integrated"
            } else {
                "other"
            };
            println!(
                "  - {} [Vulkan {}, {}, GPL={}, maint5={}]",
                adapter.name,
                adapter.api_version_string(),
                kind,
                adapter.has_gpl,
                adapter.has_maintenance5
            );
        }
        return CliOutcome::Exit(0);
    }

    if cmd == "check-update" {
        match fetch_manifest(&source) {
            Ok(m) => {
                println!(
                    "Release channel:        {} (manifest: {})",
                    channel.as_str(),
                    m.effective_channel().as_str()
                );
                println!("Latest PR Opti version: v{}", m.version);
                if let Some(qv) = m.effective_qol_version() {
                    println!("Latest PR QoL version:  v{}", qv);
                }
                if let Some(oalv) = m.effective_openal_version() {
                    println!("Latest OpenAL Soft:     v{} (BF2OpenAL.dll)", oalv);
                }
                if let Some(bin) = m.current_platform_manager_binary() {
                    println!(
                        "Latest manager version: v{} (current: v{})",
                        bin.version, APP_VERSION
                    );
                }
                if !m.released_at.is_empty() {
                    println!("Released: {}", m.released_at);
                }
                if !m.notes.is_empty() {
                    println!("Notes:\n{}", m.notes);
                }
                return CliOutcome::Exit(0);
            }
            Err(e) => {
                eprintln!("Error: {}", e);
                return CliOutcome::Exit(1);
            }
        }
    }

    if cmd == "self-update" {
        let manifest = match fetch_manifest(&source) {
            Ok(m) => m,
            Err(e) => {
                eprintln!("Error fetching manifest: {}", e);
                return CliOutcome::Exit(1);
            }
        };
        let Some(bin) = manifest.current_platform_manager_binary() else {
            eprintln!("Manifest does not include a manager binary for this platform.");
            return CliOutcome::Exit(1);
        };
        let cmp = compare_versions(&bin.version, APP_VERSION);
        let allow_stable_switch = channel == ReleaseChannel::Stable
            && is_prerelease_version(APP_VERSION)
            && !is_prerelease_version(&bin.version)
            && cmp == std::cmp::Ordering::Less
            && (explicit_channel || allow_unverified);
        if cmp != std::cmp::Ordering::Greater && !allow_stable_switch {
            println!("{} is already up to date (v{}).", APP_NAME, APP_VERSION);
            return CliOutcome::Exit(0);
        }
        match self_update_manager(bin, source_allows_file_urls(&source)) {
            Ok((_, ver)) => {
                println!("Updated {} to v{}.", APP_NAME, ver);
                return CliOutcome::Exit(0);
            }
            Err(e) => {
                eprintln!("Self-update failed: {}", e);
                return CliOutcome::Exit(1);
            }
        }
    }

    let game_dir = match path_arg.or_else(|| discover_pr_installs().into_iter().next()) {
        Some(p) => p,
        None => {
            eprintln!("Could not auto-detect PR:BF2 directory. Pass --path <dir>.");
            return CliOutcome::Exit(1);
        }
    };

    match cmd {
        "status" => {
            let manifest = match fetch_manifest(&source) {
                Ok(m) => Some(m),
                Err(e) => {
                    if explicit_source {
                        eprintln!("Warning: failed fetching release manifest: {}", e);
                    }
                    None
                }
            };
            let report = inspect_install(&game_dir, manifest.as_ref());
            let write_access = probe_dir_writable(&game_dir);
            println!("Game directory: {}", game_dir.display());
            println!("Elevated:       {}", is_elevated());
            println!(
                "Write access:   {}",
                match &write_access {
                    crate::platform::DirWriteAccess::Writable => "writable".to_string(),
                    other => other.message().unwrap_or("not writable").to_string(),
                }
            );
            println!(
                "Binary check: {}",
                report
                    .check
                    .matched_version_label
                    .as_deref()
                    .unwrap_or(if report.check.valid_dir {
                        "Unverified binary"
                    } else {
                        "Invalid directory (PRBF2.exe / RendDX9.dll missing)"
                    })
            );
            if let Some(h) = &report.check.prbf2_exe_sha256 {
                println!("  PRBF2.exe   sha256: {}", short_hash(h));
            }
            if let Some(h) = &report.check.renddx9_sha256 {
                println!("  RendDX9.dll sha256: {}", short_hash(h));
            }
            if let Some(w) = &report.state_warning {
                eprintln!("Warning: {}", w);
            }
            println!("PR Opti:     {:?}", report.opti_health);
            println!("PR QoL:      {:?}", report.qol_health);
            println!("OpenAL Soft: {:?}", report.openal_health);
            println!("DXVK:        {:?}", report.dxvk_health);
            if report.check.d3d9_chain_is_reshade {
                println!("Note:        D3D9 ReShade detected in d3d9_chain.dll");
            }
            if report.check.d3d9_chain_is_dxvk {
                println!("Note:        Manual DXVK detected in d3d9_chain.dll");
            }
            println!("Overall:     {:?}", report.health);
            match report.health {
                InstallHealth::InvalidDirectory => CliOutcome::Exit(1),
                _ => CliOutcome::Exit(0),
            }
        }
        "install" | "update" => {
            if let Some(msg) = probe_dir_writable(&game_dir).message() {
                eprintln!("Install failed: {}", msg);
                return CliOutcome::Exit(1);
            }
            let manifest = match fetch_manifest(&source) {
                Ok(m) => m,
                Err(e) => {
                    eprintln!("Error fetching manifest: {}", e);
                    return CliOutcome::Exit(1);
                }
            };
            let payload = match stage_payload(&source, &manifest) {
                Ok(p) => p,
                Err(e) => {
                    eprintln!("Error staging payload: {}", e);
                    return CliOutcome::Exit(1);
                }
            };
            let components = resolve_install_components(
                opti_only,
                qol_only,
                openal_only,
                openal_override,
                payload.dll_bytes.contains_key(crate::constants::DLL_PR_QOL),
                payload
                    .dll_bytes
                    .contains_key(crate::constants::DLL_BF2_OPENAL),
            );
            match install_components(
                &game_dir,
                &payload,
                components,
                &manifest.compatible_targets,
                allow_unverified,
            ) {
                Ok(lines) => {
                    if matches!(
                        source,
                        UpdateSource::GitHubRepo { .. } | UpdateSource::ManifestUrl(_)
                    ) {
                        let cache_channel = match source {
                            UpdateSource::GitHubRepo { channel, .. } => channel,
                            _ => manifest.effective_channel(),
                        };
                        write_update_cache(&game_dir, &manifest, cache_channel);
                    }
                    for line in lines {
                        println!("{}", line);
                    }
                    CliOutcome::Exit(0)
                }
                Err(e) => {
                    eprintln!("Install failed: {}", e);
                    CliOutcome::Exit(1)
                }
            }
        }
        "diag" => {
            let report = inspect_install(&game_dir, None);
            let out_zip = out_arg.unwrap_or_else(|| PathBuf::from("pr-opti-support-bundle.zip"));
            let wine_pfx = if cfg!(target_os = "linux") {
                discover_wine_prefixes().into_iter().next()
            } else {
                None
            };
            match export_support_bundle(
                &game_dir,
                wine_pfx.as_deref(),
                Some(&report),
                &[],
                &out_zip,
            ) {
                Ok(summary) => {
                    println!(
                        "Created support bundle: {} ({} files{})",
                        summary.dest.display(),
                        summary.included_files.len(),
                        if summary.has_crash_report {
                            ", includes crash report"
                        } else {
                            ""
                        }
                    );
                    for f in &summary.included_files {
                        println!("  - {}", f);
                    }
                    CliOutcome::Exit(0)
                }
                Err(e) => {
                    eprintln!("Failed creating support bundle: {}", e);
                    CliOutcome::Exit(1)
                }
            }
        }
        "dxvk-install" => {
            if let Some(msg) = probe_dir_writable(&game_dir).message() {
                eprintln!("DXVK install failed: {}", msg);
                return CliOutcome::Exit(1);
            }
            let check = crate::detect::inspect_game_dir(&game_dir, &[]);
            if !check.valid_dir {
                eprintln!(
                    "DXVK install failed: {} does not contain PRBF2.exe and RendDX9.dll",
                    game_dir.display()
                );
                return CliOutcome::Exit(1);
            }
            if !check.is_compatible() && !allow_unverified {
                eprintln!("DXVK install failed: unverified PRBF2.exe / RendDX9.dll binary (pass --allow-unverified to override).");
                return CliOutcome::Exit(1);
            }
            if crate::detect::is_prbf2_running(&game_dir) {
                eprintln!("DXVK install failed: PRBF2.exe appears to be running.");
                return CliOutcome::Exit(1);
            }
            let preflight = probe_vulkan_support();
            println!("Vulkan preflight: {}", preflight.summary_line());
            if !preflight.is_eligible() && !allow_unverified {
                eprintln!(
                    "Vulkan preflight did not pass (pass --force / --allow-unverified to install DXVK anyway)."
                );
                return CliOutcome::Exit(1);
            }
            if borderless_flag {
                eprintln!(
                    "Note: --borderless is deprecated and ignored (managed dxvk.conf always sets d3d9.deviceLossOnFocusLoss = True)."
                );
            }
            let (dll_bytes, dll_sha256) =
                match download_dxvk_d3d9(DXVK_DOWNLOAD_URL, Some(DXVK_TARBALL_SHA256)) {
                    Ok(v) => v,
                    Err(e) => {
                        eprintln!("Failed downloading DXVK v{}: {}", DXVK_VERSION, e);
                        return CliOutcome::Exit(1);
                    }
                };
            match install_dxvk_bytes(
                &game_dir,
                &dll_bytes,
                &dll_sha256,
                DXVK_VERSION,
                &[],
                allow_unverified,
            ) {
                Ok(lines) => {
                    for line in lines {
                        println!("{}", line);
                    }
                    CliOutcome::Exit(0)
                }
                Err(e) => {
                    eprintln!("DXVK install failed: {}", e);
                    CliOutcome::Exit(1)
                }
            }
        }
        "dxvk-uninstall" => match uninstall_dxvk(&game_dir) {
            Ok(lines) => {
                for line in lines {
                    println!("{}", line);
                }
                CliOutcome::Exit(0)
            }
            Err(e) => {
                eprintln!("DXVK uninstall failed: {}", e);
                CliOutcome::Exit(1)
            }
        },
        "uninstall" => {
            let components = resolve_uninstall_components(
                opti_only,
                qol_only,
                openal_only,
                openal_override,
            );
            match uninstall_components(&game_dir, components, purge_config) {
                Ok(lines) => {
                    for line in lines {
                        println!("{}", line);
                    }
                    CliOutcome::Exit(0)
                }
                Err(e) => {
                    eprintln!("Uninstall failed: {}", e);
                    CliOutcome::Exit(1)
                }
            }
        }
        _ => CliOutcome::Exit(2),
    }
}

fn print_help() {
    println!(
        "{name} v{ver} — Installer & updater for PR:BF2 runtime optimization DLLs

USAGE:
  pr-opti-manager                            Launch the graphical manager
  pr-opti-manager status [OPTIONS]           Inspect installation & compatibility
  pr-opti-manager install [OPTIONS]          Install or repair runtime DLLs
  pr-opti-manager update [OPTIONS]           Update runtime DLLs
  pr-opti-manager uninstall [OPTIONS]        Remove installed DLLs & restore any backups
  pr-opti-manager check-update [OPTIONS]     Check latest release manifest
  pr-opti-manager self-update [OPTIONS]      Update PR Opti Manager itself
  pr-opti-manager diag [OPTIONS]             Export a support bundle ZIP (logs, configs, hashes)
  pr-opti-manager vulkan-check               Probe Vulkan 1.3 + GPL GPU support for DXVK
  pr-opti-manager dxvk-install [OPTIONS]     Download and install opt-in DXVK v{dxvk} (d3d9_dxvk.dll)
  pr-opti-manager dxvk-uninstall [OPTIONS]   Remove opt-in DXVK (d3d9_dxvk.dll & managed dxvk.conf)

OPTIONS:
  --path <dir>            PR:BF2 installation directory (auto-detected if omitted)
  --out <file.zip>        (diag) Output path for support bundle ZIP (default: pr-opti-support-bundle.zip)
  --repo <owner/repo>     GitHub repository (default: {repo})
  --channel <stable|beta> Release channel for GitHub Releases (default: stable; or PR_OPTI_CHANNEL)
  --manifest-url <url>    Custom manifest.json URL (http/https/file)
  --local-dir <dir>       Install from local built DLL directory (e.g. runtime/build)
  --bundle <zip>          Install from a local pr-opti-runtime-*.zip bundle
  --opti-only             Install/update/uninstall PR Opti (pr_opti.dll) only
  --qol-only              Install/update/uninstall PR QoL (pr_qol.dll) only
  --openal-only           Install/update/uninstall OpenAL Soft v{oal} (BF2OpenAL.dll) only
  --with-openal           Include OpenAL Soft (BF2OpenAL.dll) (default on full install; combine with --opti-only/--qol-only)
  --no-openal             Skip OpenAL Soft (BF2OpenAL.dll) on full install/update/uninstall
  --borderless            (deprecated no-op; managed dxvk.conf always keeps deviceLossOnFocusLoss = True)
  --allow-unverified      Allow installing onto unverified PRBF2.exe / RendDX9.dll
  --purge-config          (uninstall) Also remove .ini and .log files for uninstalled component(s)
  -h, --help              Show this help message
  -V, --version           Print version",
        name = APP_NAME,
        ver = APP_VERSION,
        repo = DEFAULT_GITHUB_REPO,
        oal = OPENAL_SOFT_VERSION,
        dxvk = DXVK_VERSION
    );
}

fn resolve_install_components(
    opti_only: bool,
    qol_only: bool,
    openal_only: bool,
    openal_override: Option<bool>,
    has_qol: bool,
    has_openal: bool,
) -> InstallComponents {
    if opti_only || qol_only || openal_only {
        InstallComponents {
            opti: opti_only,
            qol: qol_only,
            openal: match openal_override {
                Some(true) => true,
                Some(false) => false,
                None => openal_only,
            },
        }
    } else {
        InstallComponents {
            opti: true,
            qol: has_qol,
            openal: match openal_override {
                Some(true) => true,
                Some(false) => false,
                None => has_openal,
            },
        }
    }
}

fn resolve_uninstall_components(
    opti_only: bool,
    qol_only: bool,
    openal_only: bool,
    openal_override: Option<bool>,
) -> InstallComponents {
    if opti_only || qol_only || openal_only {
        InstallComponents {
            opti: opti_only,
            qol: qol_only,
            openal: match openal_override {
                Some(true) => true,
                Some(false) => false,
                None => openal_only,
            },
        }
    } else {
        InstallComponents {
            opti: true,
            qol: true,
            openal: openal_override != Some(false),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn default_install_includes_openal_when_available() {
        assert_eq!(
            resolve_install_components(false, false, false, None, true, true),
            InstallComponents::ALL
        );
        assert_eq!(
            resolve_install_components(false, false, false, None, true, false),
            InstallComponents::BOTH
        );
    }

    #[test]
    fn no_openal_skips_openal_on_default_install() {
        assert_eq!(
            resolve_install_components(false, false, false, Some(false), true, true),
            InstallComponents::BOTH
        );
    }

    #[test]
    fn component_only_flags_and_with_openal_work() {
        assert_eq!(
            resolve_install_components(true, false, false, None, true, true),
            InstallComponents::OPTI_ONLY
        );
        assert_eq!(
            resolve_install_components(true, false, false, Some(true), true, true),
            InstallComponents {
                opti: true,
                qol: false,
                openal: true,
            }
        );
        assert_eq!(
            resolve_install_components(false, true, false, Some(true), true, true),
            InstallComponents {
                opti: false,
                qol: true,
                openal: true,
            }
        );
        assert_eq!(
            resolve_install_components(false, false, true, None, true, true),
            InstallComponents::OPENAL_ONLY
        );
        // Combining --opti-only --qol-only selects Opti + QoL without pulling in OpenAL.
        assert_eq!(
            resolve_install_components(true, true, false, None, true, true),
            InstallComponents::BOTH
        );
        assert_eq!(
            resolve_uninstall_components(true, true, false, None),
            InstallComponents::BOTH
        );
    }

    #[test]
    fn conflicting_openal_flags_and_gui_console_detection() {
        let conflict = vec![
            "pr-opti-manager".to_string(),
            "install".to_string(),
            "--with-openal".to_string(),
            "--no-openal".to_string(),
        ];
        assert!(matches!(maybe_run_cli(&conflict), CliOutcome::Exit(2)));

        assert!(!needs_console(&["pr-opti-manager".to_string()]));
        assert!(!needs_console(&[
            "pr-opti-manager".to_string(),
            "gui".to_string(),
            "--path".to_string(),
            r"C:\Games\PRBF2".to_string(),
        ]));
        assert!(needs_console(&[
            "pr-opti-manager".to_string(),
            "gui".to_string(),
            "--bad-flag".to_string(),
        ]));
        assert!(needs_console(&[
            "pr-opti-manager".to_string(),
            "status".to_string(),
        ]));
    }

    #[test]
    fn missing_or_swallowed_flag_value_is_rejected() {
        let missing = vec![
            "pr-opti-manager".to_string(),
            "status".to_string(),
            "--path".to_string(),
        ];
        assert!(matches!(maybe_run_cli(&missing), CliOutcome::Exit(2)));

        let swallowed = vec![
            "pr-opti-manager".to_string(),
            "install".to_string(),
            "--path".to_string(),
            "--opti-only".to_string(),
        ];
        assert!(matches!(maybe_run_cli(&swallowed), CliOutcome::Exit(2)));

        let bad_channel = vec![
            "pr-opti-manager".to_string(),
            "check-update".to_string(),
            "--channel".to_string(),
            "nightly".to_string(),
        ];
        assert!(matches!(maybe_run_cli(&bad_channel), CliOutcome::Exit(2)));

        let gui_with_path = vec![
            "pr-opti-manager".to_string(),
            "gui".to_string(),
            "--path".to_string(),
            "/games/prbf2".to_string(),
        ];
        assert!(matches!(
            maybe_run_cli(&gui_with_path),
            CliOutcome::LaunchGui(Some(p)) if p == PathBuf::from("/games/prbf2")
        ));
    }
}
