# PR Opti Manager (`manager/`)

Lightweight multiplatform (Windows + Linux) Rust + `egui` installer, updater, and configurator for the **PR:BF2** runtime optimization DLLs (`pr_opti.dll`, `Memory.dll`, `d3d9.dll`).

## Features
- **Safe install, update, repair, and uninstall:**
  - Automatically backs up retail `Memory.dll` into `.pr_opti_backup/Memory.dll.stock` and restores it cleanly on uninstall.
  - Verifies `PRBF2.exe` & `RendDX9.dll` SHA-256 compatibility before installing.
  - Detects existing third-party `d3d9.dll` (e.g. DXVK / ReShade), chains it via `d3d9_chain.dll`, and restores it on uninstall.
  - Preserves your existing `pr_opti.ini` across updates.
- **Rate-limit-free GitHub Releases updates:**
  - Fetches `https://github.com/<owner>/prbf2-opti/releases/latest/download/manifest.json` (no API rate limits or tokens), verifies SHA-256 checksums, and supports manager self-updates.
  - Also supports **Local DLL Folder** (`runtime/build/`), **Local ZIP Bundle**, and **Custom Manifest URL** (`http://` / `https://` / `file://`) for offline or pre-GitHub testing.
- **`pr_opti.ini` GUI editor:** Presets (`Recommended`, `Safe (Single-Thread)`, `Load-Time Only`) and per-feature toggles matching `runtime/common/config.h`.
- **Linux / Wine / Proton helper:** Displays `WINEDLLOVERRIDES="d3d9=n,b" %command%` and can inspect/patch `<prefix>/user.reg` (with `.propti.bak` backup).
- **Headless CLI included** in the same binary (`status`, `install`, `update`, `uninstall`, `check-update`).

## Building

```bash
# Build runtime DLLs first (optional, needed for local-dir mode / packaging)
bash runtime/build.sh

# Build Linux + Windows binaries into manager/dist/
bash manager/build.sh all

# Run unit tests
cargo test --manifest-path manager/Cargo.toml
```

## Packaging a Release Locally

```bash
python3 manager/scripts/package_release.py \
  --version 0.1.0 \
  --repo <your-github-user>/prbf2-opti \
  --runtime-dir runtime/build \
  --manager-dist manager/dist \
  --out dist/release
```

When you publish the repository to GitHub, update `DEFAULT_GITHUB_REPO` in `manager/src/constants.rs` to `"<your-github-user>/prbf2-opti"` and push a `v0.1.0` tag — `.github/workflows/release.yml` will build and publish everything automatically.
