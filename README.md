# PR:BF2 Performance & QoL Suite

Client-side runtime CPU/renderer optimization DLLs (**`pr_opti.dll`**), quality-of-life & retail bugfix DLL (**`pr_qol.dll`**), cross-platform installer/configurator (**PR Opti Manager**), mod-wide offline asset optimization toolchain, and automated Steam Proton benchmarking harness for **Project Reality: BF2** (`PRBF2.exe` + `RendDX9.dll`, Refractor 2).

> **100% Multiplayer-Safe Runtime:** `pr_opti.dll`, `pr_qol.dll`, `Memory.dll`, and `d3d9.dll` are strictly **client-side rendering, CPU, load-time, input, and verified bugfix** improvements. They make zero gameplay, physics, hitbox, map, or netcode modifications and are designed for unmodified retail PR:BF2 v1.9.0.1 servers and `rhooks.dll` coexistence.

---

## Highlights (Measured on Retail PR:BF2 v1.9.0.1)

### 100-Player Real Battle Hotzones (`2560×1440` High, 30s Flyovers, 1,800 Frames)

Measured on real 100-player multiplayer `.bf2demo` combat windows via the zero-overlay `d3d9.dll` metrics proxy (`bench/prbench.py`):

| Map (100p Battle Layer) | Retail Avg / 1% Low | + `pr_opti.dll` *(Client-Only)* | Gain *(Client-Only)* | + Offline Assets & `pr_opti.dll` | Combined Gain |
| :--- | ---: | ---: | ---: | ---: | ---: |
| **`omaha_beach`** *(AAS 64)* | 63.5 / 53.4 FPS | **157.7 / 118.6 FPS** | **+148% (2.48×)** | **192.4 / 143.2 FPS** | **+203% (3.03×)** |
| **`fallujah_west`** *(INS 64)* | 82.5 / 66.6 FPS | **204.7 / 153.2 FPS** | **+148% (2.48×)** | **271.6 / 179.5 FPS** | **+229% (3.29×)** |
| **`kokan`** *(INS 64)* | 97.7 / 74.5 FPS | **293.1 / 179.0 FPS** | **+200% (3.00×)** | **331.2 / 205.0 FPS** | **+239% (3.39×)** |
| **`donbas`** *(AAS 64)* | 118.7 / 82.0 FPS | **358.9 / 220.1 FPS** | **+202% (3.02×)** | **394.1 / 244.1 FPS** | **+232% (3.32×)** |
| **`korbach_offensive`** *(AAS 32)* | 130.2 / 95.9 FPS | **283.7 / 173.0 FPS** | **+118% (2.18×)** | **351.6 / 181.1 FPS** | **+170% (2.70×)** |
| **`masirah`** *(AAS 64)* | 141.4 / 108.3 FPS | **354.7 / 228.2 FPS** | **+151% (2.51×)** | **390.4 / 267.8 FPS** | **+176% (2.76×)** |
| **`belyaevo`** *(AAS 64, GPU-bound)* | 168.3 / 120.8 FPS | **199.6 / 136.5 FPS** | **+19% (1.19×)** | **218.8 / 149.8 FPS** | **+30% (1.30×)** |
| **`dovre_winter`** *(AAS 64)* | 264.6 / 176.8 FPS | **490.9 / 252.4 FPS** | **+86% (1.86×)** | **502.2 / 233.1 FPS** | **+90% (1.90×)** |

- **Load Time (`omaha_beach`, warm shader cache):** **80.0 s → 26.0 s** (**3.1× faster**, `-67.5%`), including bypassing the dead 32-second GameSpy timeout, O(1) archive/console/HUD caches, and parallel ZIP DDS texture prefetch.
- See [docs/benchmarks/benchmark_results.md](docs/benchmarks/benchmark_results.md) for full telemetry, frametime percentiles, and offline dense-map benchmarks.

---

## Quick Start for Players (PR Opti Manager)

The easiest way to install, configure, update, or cleanly uninstall the runtime DLLs on **Windows** or **Linux (Wine/Proton)** is **PR Opti Manager** (`manager/`):

1. Download `pr-opti-manager-windows-x64.exe` or `pr-opti-manager-linux-x64` from the [GitHub Releases](https://github.com/prbf2-opti/prbf2-opti/releases) page (or build locally with `bash manager/build.sh`).
2. Point the manager at your Project Reality installation directory (`PRBF2.exe`).
3. Install **PR Opti** (`pr_opti.dll` + thread-safe `Memory.dll` + `d3d9.dll` loader) and/or **PR QoL** (`pr_qol.dll`) independently.
   - Stock `Memory.dll` is automatically backed up to `.pr_opti_backup/Memory.dll.stock` and restored on uninstall.
   - Any existing third-party `d3d9.dll` (e.g. DXVK / ReShade) is preserved and chained via `d3d9_chain.dll`.
   - On Linux/Proton, the manager shows the exact `WINEDLLOVERRIDES="d3d9=n,b" %command%` launch option and can configure your prefix `user.reg`.

See [manager/README.md](manager/README.md) for CLI commands and release packaging details.

---

## Components

### 1. Runtime Optimization & QoL DLLs (`runtime/`)
- **`runtime/pr_opti/` (`pr_opti.dll`)** — Client-side CPU, renderer, and load-time optimizer:
  - **Tier 1 Algorithmic:** `O(N)` occluder compaction, key-cached `ObjectDrawer` sorting, flat occluder plane arena, `LightManager` empty-list fast path, direct D3D9 `RaShader` constant/texture binding bypassing `ID3DXEffect` per-draw binders, flat `ObjectMgr::updateObjects` / `PhysicsNodeMgr`, and distance-adaptive 3P soldier/ragdoll throttling.
  - **Tier 2 Targeted Multithreading:** Worker-thread parallel `ObjectDrawer::cullPrep`, parallel `StaticMesh`/`BundledMesh`/`SkinnedMesh`/`OverGrowth` queue preparation with thread-local bump arenas, and async `ParticleMgr` / `BfSound` overlap (all D3D9 calls stay strictly on the main thread).
  - **Load-Time (`L1`–`L8`):** Dead GameSpy timeout bypass (`-32s`), `.cfx` double-read fix, first-load shader wipe fix, unified O(1) ZIP archive index, fast-path `OldConsole` parser, O(1) HUD registry/texture cache, and parallel ZIP DDS prefetch.
- **`runtime/pr_qol/` (`pr_qol.dll`)** — Standalone, toggleable client-side QoL & verified retail PR bugfixes:
  - **Input:** Raw Input (`WM_INPUT`) 3D mouse aiming (fixes 1000–8000 Hz DirectInput overflows & Alt-Tab focus loss), keyboard DirectInput overflow fix, `0.001f` sim-tick look deadzone fix, sub-33ms dropped click/key tap fix, and USB joystick disconnect freeze fix.
  - **Network & Interpolation:** `setConnectionType` `GSInterpolationTime` clobber fix (preserving `100ms` / T1 LAN rates while keeping server-reported interpolation strictly matched), UDP socket buffer tuning (`SO_RCVBUF`/`SO_SNDBUF`/`SIO_UDP_CONNRESET`), shortest-arc remote soldier rotation smoothing, and 64-bit `double` interpolation time precision for multi-hour sessions.
  - **Frame Pacing & Precision:** Hybrid high-resolution waitable-timer frame pacer (replaces 100% CPU busy-spin; separate game/menu/unfocused caps), polite GPU fence wait + opt-in `render_ahead_limit = 1`, and double-precision camera-relative `WorldViewProj` + 1P weapon bone precision fix for 4km–8km map borders.
  - **Verified Retail PR Bugfixes & Ergonomics:** Minimap LAA (`>2 GB`) icon fix, 4 GB+ RAM audio wrap fix, monitor/Hz startup crash fallback, 3D water animation snap & 256-cell ring guard, `GroundEffectBundle` hit-material fix, server logo URL hardening, first-spawn kit transmission fix, taskbar flash on load, WASAPI focus-loss audio ducking, opt-in ultrawide Hor+ FOV, and opt-in USA/focal-length ADS & optic sensitivity scaling (`<= retail` ceiling).
- **`runtime/memory_dll/` (`Memory.dll`)** — Drop-in thread-safe replacement for Refractor 2's main-thread-only `ChunkPools` allocator.
- **`runtime/loader/` (`d3d9.dll`)** — Minimal zero-overhead D3D9 proxy shim that auto-loads sibling `pr_opti.dll` and `pr_qol.dll` and supports `d3d9_chain.dll`.
- **`runtime/openbf2/`** — Clean C++ source-port roadmap for integrating these optimizations directly into OpenBF2.

### 2. PR Opti Manager (`manager/`)
Cross-platform Windows + Linux Rust + `egui` GUI & headless CLI installer, updater (rate-limit-free GitHub Releases `manifest.json` with SHA-256 verification), `pr_opti.ini` / `pr_qol.ini` editor, and log diagnostics viewer.

### 3. Offline Asset Optimization Toolchain (`offline/`)
Mod-wide, non-destructive Python 3.11+ asset optimization pipeline (with optional C++20 `pybind11` + `meshoptimizer` + `rgbcx` native accelerator in `offline/native/`) emitting deterministic staged `server.zip` / `client.zip` builds compatible with unmodified retail `PRBF2.exe`:
- **14 passes** across M1–M3 & Wave C: `shaders`, `config-sweep`, `tweak-sweep`, `bloat-clean`, `field-slice`, `road-decimate`, `occ-gen`, `mesh-lod`, `static-batch`, `lm-repack`, `hlod`, `terrain-prune`, `destr-convert`, `destr-audit`, plus `verify` and parallel `build-all`.
- Upholds strict gameplay & engine caps (no Z-fighting regression, cover/sightline preservation, crop-field concealment, `INDEX16`/`SHORT4`/`BspV8`/`OCCLUDERPLANESv0.2` limits).

### 4. Automated Proton Benchmark & Profiling Harness (`bench/`)
Hands-free Steam Proton timedemo runner (`bench/prbench.py`), real-battle hotzone extractor (`bench/analyze_demo.py`), and measurement-only 32-bit `d3d9.dll` proxy (`bench/hook/`) with ImGui HUD, D3D9 CTAB shader/subsystem attribution, 66-scope x86 CPU profiler, and load-time profiler.

### 5. Forensic Research & Documentation (`research/`, `docs/`)
Standalone 85-map audit scripts (`research/`) and full technical documentation indexed in [docs/README.md](docs/README.md).

---

## Building from Source

```bash
# 1. Runtime DLLs (32-bit Windows via native i686-w64-mingw32-g++ or podman container)
bash runtime/build.sh
# Outputs: runtime/build/{pr_opti.dll, pr_qol.dll, Memory.dll, d3d9.dll}

# 2. PR Opti Manager (Rust 1.75+, Linux x64 and/or Windows x64 GNU cross-compile)
bash manager/build.sh linux    # or: windows | all
cargo test --manifest-path manager/Cargo.toml

# 3. Offline Asset Toolchain & Optional Native C++20 Accelerator
python3 cli.py list
PRBF2_DIR=/path/to/prbf2/mods/pr python3 cli.py shaders --dry-run --json
python3 -m unittest discover -s offline/tests -v
bash offline/native/build.sh   # optional: enables meshoptimizer + rgbcx + SAH BSP

# 4. Benchmark Harness (requires local retail PR:BF2 + Steam Proton)
bash bench/hook/build.sh
PRBENCH_PR_ROOT=/path/to/prbf2 python3 bench/prbench.py timedemo \
  --hotzone bench/demos/battle/omaha_beach_battle_gpm_cq_64_hotzone.json \
  --label base --no-overlay --cpu-profile
```

---

## License

Released under the [MIT License](LICENSE). Third-party vendored libraries (`imgui`, `meshoptimizer`, `rgbcx`, `zlib`) retain their respective open-source licenses.
