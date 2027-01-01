# PR Opti Manager (`manager/`)

Lightweight multiplatform (Windows + Linux) Rust + `egui` installer, updater, and configurator (`v0.4.5`) for the **PR:BF2** runtime DLLs (`pr_opti.dll`, `pr_qol.dll`, `d3d9.dll`, OpenAL Soft 1.25.2 `BF2OpenAL.dll`, and optional DXVK `d3d9_dxvk.dll` on Windows).

## Features
- **Independent PR Opti, PR QoL & OpenAL Soft management:**
  - Install, update, repair, or uninstall **PR Opti** (`pr_opti.dll` + `d3d9.dll`, with the thread-safe `Memory.dll` allocator integrated at runtime so stock `Memory.dll` stays untouched on disk), **PR QoL** (`pr_qol.dll` + `d3d9.dll`), and **OpenAL Soft 1.25.2** (`BF2OpenAL.dll`) together (default) or independently, with separate version and SHA-256 build tracking (`--no-openal` opts out on CLI).
  - Automatically restores stock `Memory.dll` when upgrading from older installs that previously replaced it, and backs up/restores retail `BF2OpenAL.dll` in `.pr_opti_backup/` when installing/uninstalling OpenAL Soft.
  - Verifies `PRBF2.exe` & `RendDX9.dll` SHA-256 compatibility before installing.
  - Detects existing third-party `d3d9.dll` (e.g. DXVK / ReShade), chains it via `d3d9_chain.dll`, and restores it on uninstall.
  - **Opt-in DXVK-on-Windows & Borderless mode:** Includes a Windows Vulkan 1.3 + GPL preflight, SHA-256 verified pure-Rust DXVK v2.7.1 installer (`d3d9_dxvk.dll` with ReShade coexistence detection and self-healing System32 fallback), and a one-click Borderless windowed fullscreen toggle.
  - Preserves your existing `pr_opti.ini` and `pr_qol.ini` across updates and shares `.pr_opti_update_cache.json` with the in-game status banner.
- **Rate-limit-free GitHub Releases updates (Stable & Beta channels):**
  - Fetches `https://github.com/<owner>/<repo>/releases/latest/download/manifest.json` on **Stable** and `https://github.com/<owner>/<repo>/releases/download/beta-channel/manifest.json` on **Beta** (falling back to Stable when no beta pointer exists — zero GitHub API rate limits or tokens), verifies SHA-256 checksums, detects same-version DLL rebuilds and Beta → Stable rollbacks via hash comparison, and supports auto-relaunch manager self-updates (`--channel stable|beta` or `PR_OPTI_CHANNEL` on CLI).
  - Also supports **Local DLL Folder** (`runtime/build/`), **Local ZIP Bundle**, and **Custom Manifest URL** (`http://` / `https://` / `file://`) for offline testing.
- **GUI Config Editors & Log Diagnostics:**
  - **`pr_opti.ini` editor:** Presets (`Recommended`, `Safe (Single-Thread)`, `Load-Time Only`) and per-feature toggles (including Fast Disconnect, `D3DPOOL_DEFAULT` texture offload, and Status Overlay) matching `runtime/common/config.h`.
  - **`pr_qol.ini` editor:** Subsystem-grouped controls across Input & Aiming, Network, Frame Pacing, Graphics (Borderless, 16× AF, MSAA ATOC, shadows, large-map precision), Audio (HRTF, limiter, render-rate listener, voice cap, OpenAL Soft), Verified Bugfixes, and Ergonomics matching `runtime/pr_qol/pr_qol.ini`.
  - Live `pr_opti.log`, `pr_qol.log`, `d3d9_loader.log`, and `pr_opti_crash.log` viewers inside the Diagnostics tab (with `%LOCALAPPDATA%\PROpti\logs\` fallback detection) plus one-click **Export Support Bundle (.zip)**.
- **Linux / Wine / Proton helper:** Displays `WINEDLLOVERRIDES="d3d9=n,b" %command%` and can inspect/patch `<prefix>/user.reg` (with `.propti.bak` backup).
- **Headless CLI included** in the same binary (`status`, `install`, `update`, `uninstall`, `check-update`, `self-update`, `diag`, `dxvk-install`, `dxvk-remove`, `borderless`).

## Building

```bash
# Build runtime DLLs first (needed for local-dir mode / release packaging)
bash runtime/build.sh

# Build Linux + Windows binaries into manager/dist/
bash manager/build.sh all

# Run unit tests
cargo test --manifest-path manager/Cargo.toml
```

## Packaging a Release Locally

```bash
python3 manager/scripts/package_release.py \
  --repo <owner>/<repo> \
  --runtime-dir runtime/build \
  --manager-dist manager/dist \
  --out dist/release
```

Versions default automatically from `runtime/VERSION`, `runtime/pr_qol/VERSION`, and `manager/Cargo.toml`. When publishing to GitHub, verify `DEFAULT_GITHUB_REPO` in `manager/src/constants.rs` and push a `v*` tag — `.github/workflows/release.yml` builds all shipping runtime DLLs (`pr_opti.dll`, `pr_qol.dll`, `d3d9.dll`, and OpenAL Soft `BF2OpenAL.dll`) plus Linux & Windows manager binaries and publishes the GitHub Release automatically. Pre-release tags containing `-` (e.g. `v1.7.0-beta.1`) are published as GitHub Pre-releases and update the rolling `beta-channel` manifest pointer without affecting Stable users; Stable releases also advance `beta-channel` whenever they are newer than the active beta.
