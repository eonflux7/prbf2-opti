# PR Opti Manager (`manager/`)

Lightweight multiplatform (Windows + Linux) Rust + `egui` installer, updater, and configurator for the **PR:BF2** runtime DLLs (`pr_opti.dll`, `pr_qol.dll`, `Memory.dll`, `d3d9.dll`).

## Features
- **Independent PR Opti & PR QoL management:**
  - Install, update, repair, or uninstall **PR Opti** (`pr_opti.dll` + `Memory.dll` + `d3d9.dll`) and **PR QoL** (`pr_qol.dll` + `d3d9.dll`) together or independently, with separate version and SHA-256 build tracking.
  - Automatically backs up retail `Memory.dll` into `.pr_opti_backup/Memory.dll.stock` and restores it cleanly on uninstall.
  - Verifies `PRBF2.exe` & `RendDX9.dll` SHA-256 compatibility before installing.
  - Detects existing third-party `d3d9.dll` (e.g. DXVK / ReShade), chains it via `d3d9_chain.dll`, and restores it on uninstall.
  - Preserves your existing `pr_opti.ini` and `pr_qol.ini` across updates.
- **Rate-limit-free GitHub Releases updates:**
  - Fetches `https://github.com/<owner>/<repo>/releases/latest/download/manifest.json` (no API rate limits or tokens), verifies SHA-256 checksums, detects same-version DLL rebuilds via hash comparison, and supports auto-relaunch manager self-updates.
  - Also supports **Local DLL Folder** (`runtime/build/`), **Local ZIP Bundle**, and **Custom Manifest URL** (`http://` / `https://` / `file://`) for offline testing.
- **GUI Config Editors & Log Diagnostics:**
  - **`pr_opti.ini` editor:** Presets (`Recommended`, `Safe (Single-Thread)`, `Load-Time Only`) and per-feature toggles matching `runtime/common/config.h`.
  - **`pr_qol.ini` editor:** Input, network compensation, frame pacer, verified bugfixes, and opt-in optics/ergonomics controls matching `runtime/pr_qol/pr_qol.ini`.
  - Live `pr_opti.log` and `pr_qol.log` viewers inside the Diagnostics tab.
- **Linux / Wine / Proton helper:** Displays `WINEDLLOVERRIDES="d3d9=n,b" %command%` and can inspect/patch `<prefix>/user.reg` (with `.propti.bak` backup).
- **Headless CLI included** in the same binary (`status`, `install`, `update`, `uninstall`, `check-update`, `self-update`).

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

Versions default automatically from `runtime/VERSION`, `runtime/pr_qol/VERSION`, and `manager/Cargo.toml`. When publishing to GitHub, update `DEFAULT_GITHUB_REPO` in `manager/src/constants.rs` and push a `v*` tag — `.github/workflows/release.yml` builds all 4 runtime DLLs plus Linux & Windows manager binaries and publishes the GitHub Release automatically.
