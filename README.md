# PR:BF2 Performance & QoL Suite

Client-side runtime CPU/renderer optimization DLLs (**`pr_opti.dll`**), quality-of-life & verified retail bugfix DLL (**`pr_qol.dll`**), patched **OpenAL Soft 1.25.2** audio backend (**`BF2OpenAL.dll`**), cross-platform installer/configurator (**PR Opti Manager**), mod-wide offline asset optimization toolchain, and automated Wine/Proton benchmarking harness for **Project Reality: BF2** (`PRBF2.exe` + `RendDX9.dll`, Refractor 2).

> **Unofficial Client-Side Runtime (Use at Your Own Risk):** This is an independent community project and is **not endorsed or verified by the Project Reality development team**. `pr_opti.dll`, `pr_qol.dll`, `d3d9.dll`, and `BF2OpenAL.dll` are designed as client-side CPU, rendering, load-time, input, audio, and bugfix improvements that leave gameplay, physics, hitboxes, maps, and netcode untouched (`pr_opti.dll` integrates its thread-safe `Memory.dll` allocator at runtime, leaving stock `Memory.dll` untouched on disk), but multiplayer use is at your own risk.

---

## Components

### 1. Runtime Optimization & QoL DLLs (`runtime/`)
- **`pr_opti.dll` (`v1.6.7`, `runtime/pr_opti/`)** — Client-side CPU, renderer, load-time, and memory optimizer: runtime-integrated thread-safe `Memory.dll` slab+LFH allocator with empty-slab VA reclaim (stock `Memory.dll` untouched on disk), selective `D3DPOOL_DEFAULT` static 2D `.dds` offload (eliminating 32-bit OOM VA mirrors), direct D3D9 binding across `RaShader`, terrain, particles, HUD, and undergrowth, physical-core-aware lock-free worker-thread culling/enqueue/OverGrowth/overlap/visual-update, zero-rebuild `ObjectMgr` / `PhysicsNodeMgr` updates, fast disconnect (`10 s → 0.6 s`), `L1`–`L12` load-time caches (`80 s → ~20 s`), and an in-game status/update overlay. See [runtime_cpu_optimization.md](docs/architecture/runtime_cpu_optimization.md) and [load_time_optimization.md](docs/architecture/load_time_optimization.md).
- **`pr_qol.dll` (`v0.7.4`, `runtime/pr_qol/`)** — Standalone, toggleable client-side QoL & verified retail PR bugfix pack covering Input & Aiming (Raw Input, dropped-tap/deadzone/quantization fixes, opt-in USA/ADS scaling), Network & Remote Interpolation (opt-in), Frame Pacing & Latency, Graphics Clarity & 4km–8km Precision (16× AF, MSAA ATOC, 2048–4096 px stabilized shadows, double-precision WVP, opt-in Borderless windowed fullscreen), Audio Fidelity (render-rate 3D listener, voice cap lift, HRTF/limiter), retail bugfixes, and desktop ergonomics. See [pr_qol.md](docs/architecture/pr_qol.md).
- **`BF2OpenAL.dll` (`runtime/openal/`)** — Reproducible 32-bit Windows **OpenAL Soft 1.25.2** build (`ALSOFT_EAX=ON`, embedded Default HRTF, static runtime) with BF2/PR EAX & looping-buffer compatibility patches (LGPL-2.0+). See [pr_qol.md §2.5](docs/architecture/pr_qol.md#25-audio-fidelity--openal-soft-1252).
- **`d3d9.dll` (`runtime/loader/`) & `Memory.dll` reference (`runtime/memory_dll/`)** — Zero-overhead `d3d9.dll` loader shim supporting managed `d3d9_dxvk.dll` (opt-in DXVK-on-Windows with self-healing System32 fallback) and `d3d9_chain.dll` chaining (ReShade/custom DXVK), plus a standalone reference `Memory.dll` implementation and the OpenBF2 source-port roadmap in [runtime/openbf2/README.md](runtime/openbf2/README.md).

### 2. PR Opti Manager (`manager/`, `v0.4.5`)
Cross-platform Windows + Linux Rust + `egui` GUI & headless CLI installer/updater (SHA-256 verified GitHub Releases `manifest.json`), independent **PR Opti**, **PR QoL**, and **OpenAL Soft** install/restore, opt-in **DXVK-on-Windows** (Vulkan 1.3+GPL preflight & ReShade detection) and **Borderless** mode toggles, visual `pr_opti.ini` / `pr_qol.ini` editors (EN/PT/RU), Wine/Proton `user.reg` helper, and live log diagnostics / Support Bundle export. See [manager/README.md](manager/README.md).

### 3. Offline Asset Optimization Toolchain (`offline/`)
Mod-wide, non-destructive Python 3.11+ pipeline (with optional C++20 `pybind11` + `meshoptimizer` + `rgbcx` native accelerator) implementing 14 map/content optimization passes and an automated `verify` gate emitting deterministic `server.zip` / `client.zip` builds. See [offline_toolchain.md](docs/architecture/offline_toolchain.md).

### 4. Automated Benchmark & Profiling Harness (`bench/`)
Hands-free Wine 11.23 (`wineserver-prfix`, optional `--proton` fallback) timedemo & launch harness (`bench/prbench.py`), real-battle hotzone extractor (`bench/analyze_demo.py`), and measurement-only 32-bit `d3d9.dll` proxy with ImGui HUD, CTAB shader attribution, 66-scope x86 CPU profiler, and load profiler. See [benchmark_harness.md](docs/benchmarks/benchmark_harness.md).

### 5. Forensic Research & Documentation (`research/`, `docs/`)
Standalone 85-map audit scripts (`research/`), binary forensic audits, and full technical documentation indexed in [docs/README.md](docs/README.md).

---

## Quick Start for Players (PR Opti Manager)

The easiest way to install, configure, update, or cleanly uninstall the runtime DLLs on **Windows** or **Linux (Wine/Proton)** is **PR Opti Manager** (`manager/`):

1. Download `pr-opti-manager-windows-x64.exe` or `pr-opti-manager-linux-x64` from the [GitHub Releases](https://github.com/eonflux7/prbf2-opti/releases) page (or build locally with `bash manager/build.sh`).
2. Point the manager at your Project Reality installation directory (`PRBF2.exe`).
3. Install **PR Opti** (`pr_opti.dll` + `d3d9.dll` loader; stock `Memory.dll` stays untouched on disk), **PR QoL** (`pr_qol.dll`), and **OpenAL Soft** (`BF2OpenAL.dll`, included by default on full installs; toggleable independently or via `--no-openal`).
   - Stock `BF2OpenAL.dll` is automatically backed up to `.pr_opti_backup/` and restored cleanly on uninstall (and legacy installs that replaced `Memory.dll` automatically restore stock `Memory.dll` on upgrade).
   - Any existing third-party `d3d9.dll` (e.g. DXVK / ReShade) is preserved and chained via `d3d9_chain.dll`.
   - On Linux/Wine/Proton, the manager shows the exact `WINEDLLOVERRIDES="d3d9=n,b" %command%` launch option and can configure your prefix `user.reg`.

See [manager/README.md](manager/README.md) for CLI commands and release packaging details, and [docs/TROUBLESHOOTING.md](docs/TROUBLESHOOTING.md) for issue reporting, support bundles, and common fixes.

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

- **Wave 6 (`v1.1.0`) Frametime & Zero-Cost Full Stack:** Tuned hybrid-spin `ThreadPool`/`AsyncLane`, slim direct `RaShader` hot path with compact fused `drawWalkNear` (`-96%` to `-99.996%` effect fallbacks), and zero-rebuild `ObjectMgr::updateObjects` (`rebuilds: 3,463 → 1`, `sim_opt -20%` to `-24%`) deliver **+3.2–3.4% Avg FPS** and **+8.5–16.9% 1% lows** back-to-back on Wine 11.23 + DXVK 3.2.1 (`omaha_beach` `148.8/98.5 → 153.8/115.1 FPS`, `donbas` `291.0/173.4 → 300.4/188.1 FPS`; `ParticleMgr::draw` peak spike `5.27 → 0.80 ms`). Running the full stack (`pr_opti.dll` + `pr_qol.dll` + OpenAL Soft 1.25.2 HRTF + 2048px shadows + 16× AF) measures within **`0.01 ms` (`0.2 FPS`)** of `pr_opti.dll` alone on Omaha Beach.
- **Wave 7–8, Audit & Stutter Pass (`v1.2.0`):** `PrQol_GetRaFastLoopBridge` interop, `FusedMat4Pair` + `UserData` direct upload (0 remaining `effectFallbackOps`), flat `QuadTree` mirror, incremental `FlatBinTree`, SSE2 `enqueue_opt`, `OverGrowth::update` replacement with cached fast low-LOD builder, `terrain_opt`, `hud_render`, 4-stage correctness/lifecycle/cross-DLL hardening (`-1,250+` net LOC), and 3-stage tail-latency pass lift `1080p60` fullstack performance further (**Wave 7:** `omaha_beach` `163.7/112.8 → 172.7/126.8 FPS`, `donbas` `310.3/191.1 → 347.4/210.2 FPS`; **stutter pass on Omaha:** 1% low `116.7 → 124.9 FPS` (`+7.1%`), 0.1% low `77.3 → 109.8 FPS` (`+42.0%`), max frame `15.71 → 11.85 ms` (`-24.6%`)).
- **Load Time (`omaha_beach`, warm shader cache):** **80.0 s → 26.0 s** (**3.1× faster**, `-67.5%`), including bypassing the dead 32-second GameSpy timeout, O(1) archive/console/HUD caches, and parallel ZIP DDS texture prefetch.
- See [docs/benchmarks/benchmark_results.md](docs/benchmarks/benchmark_results.md) for full telemetry, frametime percentiles, and offline dense-map benchmarks.

---

## Building from Source

```bash
# 1. Runtime DLLs (32-bit Windows via CMake + Ninja + auto-cached pinned LLVM-MinGW; optional PR_TOOLCHAIN=gcc)
bash runtime/build.sh
# Outputs: runtime/build/{pr_opti.dll, pr_qol.dll, Memory.dll, d3d9.dll, version.txt, qol_version.txt, symbols/*.pdb}

# 1b. Optional: OpenAL Soft 1.25.2 BF2OpenAL.dll (32-bit Windows, uses the same pinned LLVM-MinGW toolchain)
bash runtime/openal/build_openal.sh
# Outputs: runtime/build/{BF2OpenAL.dll, OpenAL-Soft-COPYING.txt, OpenAL-Soft-NOTICE.txt}

# 2. PR Opti Manager (Rust 1.75+, Linux x64 and/or Windows x64 GNU cross-compile)
bash manager/build.sh linux    # or: windows | all
cargo test --manifest-path manager/Cargo.toml

# 3. Offline Asset Toolchain & Optional Native C++20 Accelerator
python3 cli.py list
PRBF2_DIR=/path/to/prbf2/mods/pr python3 cli.py shaders --dry-run --json
python3 -m unittest discover -s offline/tests -v
bash offline/native/build.sh   # optional: enables meshoptimizer + rgbcx + SAH BSP

# 4. Benchmark Harness (requires local retail PR:BF2 + Wine 11.23 or --proton)
bash bench/hook/build.sh
PRBENCH_PR_ROOT=/path/to/prbf2 python3 bench/prbench.py timedemo \
  --hotzone bench/demos/battle/omaha_beach_battle_gpm_cq_64_hotzone.json \
  --label base --no-overlay --cpu-profile
```

---

## License

Released under the [MIT License](LICENSE). Third-party vendored libraries (`imgui`, `meshoptimizer`, `rgbcx`, `zlib`) and bundled manager UI fonts (`Inter`, `IBM Plex Mono` under SIL OFL 1.1 in `manager/assets/fonts/`) retain their respective open-source licenses; the optional `BF2OpenAL.dll` build is derived from OpenAL Soft 1.25.2 under GNU LGPL v2+ (see `runtime/openal/`).
