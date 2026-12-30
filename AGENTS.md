# AGENTS.md

Runtime CPU/renderer optimization DLLs, client-side QoL DLL, cross-platform Rust+egui manager, offline asset optimization toolchain, and automated Wine 11.23 benchmark & launch harness for **Project Reality: BF2** (Refractor 2), targeting 100% compatibility with unmodified retail `PRBF2.exe` + `RendDX9.dll` (and direct portability to OpenBF2).

## Environment & Paths
- **Retail PR:BF2 data (READ-ONLY):** Configure via `PRBF2_DIR=/path/to/prbf2/mods/pr` (`--pr-dir`) and `PRBENCH_PR_ROOT=/path/to/prbf2` (`--pr-root`) — **never mutate retail files in place**; all offline passes write non-destructively to `--out staging/...`.
- **Engine reference:** Verify Refractor 2 engine behavior, caps, and struct layouts against OpenBF2 source before assuming.
- **Offline Runtime:** Python 3.11+ stdlib core (`unittest` for tests) with an optional C++20 `pybind11` native accelerator (`offline.core._prnative` via `bash offline/native/build.sh`, embedding `zeux/meshoptimizer` + `richgel999/rgbcx`, plus `numpy`/`Pillow` for `hlod --bake-albedo`). Core passes keep a graceful pure-Python fallback when `_prnative` is unbuilt.
- **Windows 32-bit Cross-Toolchain:** Pinned **LLVM-MinGW** (`20261215` / Clang 23.1.8 + LLD + UCRT, auto-cached via `cmake/ensure_llvm_mingw.sh`) with CMake + Ninja (`cmake/toolchain-llvm-mingw32.cmake`), used uniformly by `runtime/build.sh`, `runtime/openal/build_openal.sh`, and `bench/hook/build.sh` (emitting ThinLTO DLLs + native CodeView `.pdb` symbols). Optional `PR_TOOLCHAIN=gcc` fallback uses `i686-w64-mingw32-g++` (`cmake/toolchain-gcc-mingw32.cmake`).

## Layout
- `cli.py` — Thin root CLI shim delegating to `offline.cli:main`.
- `runtime/` — Client-side 32-bit Windows runtime DLLs (separate from benchmark hook):
  - `common/` (ABI-agnostic thread pool, frame bump arena, runtime config), `memory_dll/` (drop-in thread-safe `Memory.dll`), `loader/` (zero-overhead `d3d9.dll` loader shim with `d3d9_chain.dll` chaining), `pr_opti/` (`pr_opti.dll` retail CPU/renderer/load-time hooks + shared `include/pr_offsets.h`), `pr_qol/` (standalone `pr_qol.dll` QoL & verified retail PR bugfix pack + `pr_qol.ini`), `openbf2/` (OpenBF2 source-port roadmap), `build.sh`.
- `manager/` — Lightweight Windows + Linux Rust + `egui` GUI & headless CLI installer/updater/configurator (`PR Opti Manager`), `build.sh`, and `scripts/package_release.py`.
- `offline/` — Offline asset optimization toolchain:
  - `cli.py` (`list`, 14 passes, `verify`, `build-all`), `core/` (`config.py`, `archive.py`, `con_parser.py`, `meshopt_bridge.py`, `orchestrator.py`, binary I/O modules), `passes/` (M1/M2/M3/Wave C), `verify/` (`validator.py`), `native/` (`_prnative` C++20 accelerator), `tests/` (`unittest` suite).
- `bench/` — Retail `PRBF2.exe` Wine 11.23 (`wineserver-prfix`) benchmark, launch & ImGui profiling harness (`prbench.py`, `analyze_demo.py`, `hook/` measurement-only 32-bit `d3d9.dll` proxy with CTAB shader attribution, 66-scope CPU profiler & load profiler + `build.sh`, `demos/`, `waypoints/`).
- `research/` — Standalone exploratory analysis/audit scripts (`audit_all_maps.py`, `bf2_mesh_parser.py`, `simulate_static_batching.py`, `render_showcase.py`, etc.).
- `docs/` — Organized into `docs/architecture/` (`runtime_cpu_optimization.md`, `load_time_optimization.md`, `pr_qol.md`, `offline_toolchain.md`), `docs/benchmarks/` (`benchmark_harness.md`, `benchmark_results.md`), and `docs/research/` (QoL/input/optics audits, 85-map audit, `fallujah_west` deep dives), indexed by `docs/README.md`.

## Commands
```bash
python3 cli.py list
python3 cli.py <pass> --maps pilot --dry-run --json
python3 -m unittest discover -s offline/tests -v
bash offline/native/build.sh
bash bench/hook/build.sh
bash runtime/build.sh
cargo test --manifest-path manager/Cargo.toml
python3 bench/prbench.py timedemo --hotzone bench/demos/battle/omaha_beach_battle_gpm_cq_64_hotzone.json --label base
python3 bench/prbench.py compare bench/results/base/prbench_summary.json bench/results/opti/prbench_summary.json
```

## Non-Negotiable Safety Invariants
1. **No Z-fighting or prone near-clip regression:** Never disable log-depth, and preserve retail PS log-depth (`shaders --mode keep-depth`, default). VS-only log-depth breaks DX9 clip-space near-plane clipping and screen-space depth interpolation on flat/low-tessellated planes intersecting the camera (verified in retail `PRBF2.exe`: clips foreground terrain into the skybox when prone at `+25cm` on `fallujah_west`, with zero GPU speedup).
2. **Cover & sightlines:** Never shrink `cullRadiusScale` on cover objects (walls, fences, trenches, sandbags, crates, rocks, vehicles/wrecks, buildings). Lock open boundary edges (windows/doorways/parapets) during QEM LOD simplification.
3. **Crop field concealment:** Never convert `fields.con` to `Undergrowth` or thin distant LODs into transparent gaps. Slice giant fields to `32–48m` tiles with height-matched canopy LODs.
4. **Gameplay & physics fidelity (matched server+client builds):** Offline builds ship `server.zip` and `client.zip` together (keep client/server archives in sync and preserve collision shapes, material IDs, navmeshes `.qtr`, capture zones, spawners, and gameplay-referenced objects; mount new static-batch/HLOD templates in late-loaded `_opti` archives so vanilla networkable template IDs never shift). Runtime DLLs (`runtime/`) must stay **100% client-side only** with zero gameplay, physics, or netcode drift.
5. **Retail `RendDX9.dll` & Physics binary caps (OpenBF2-verified):**
   - `D3DFMT_INDEX16`: `<= 60,000` verts per `.staticmesh` LOD / road mesh (hard cap `65,535`).
   - `SHORT4` vertex compression: merged chunks `<= 64m` extent (`< 1mm` quantization error); long-span `> 64m` chunks (`<= 128m`) must emit `GeometryTemplate.compressVertexData 0` (float32).
   - `.collisionmesh` (`v0.10` / `BspV8`): `<= 32,767` signed `int16` verts, `<= 65,535` `uint16` faces, `<= 255` faces/leaf with lossless spanning-face partitioning (never drop spanning faces; fall back to shells if unsplitable), preserving `col0`–`col3` and exact `mapMaterial` IDs.
   - `.occ` occluders (`OCCLUDERPLANESv0.2`): closed convex 4-vertex quads only, local X negated (`-x, y, z`), opposite shared-edge winding, `<= 256` verts/edges per `GROUP`, inset `>= 0.30m` inside solid windowless cores.
   - `OvergrowthAtlas.tai`: all adopted `_lod` textures must live on **page 0** (`overgrowthatlas0.dds`).
   - `GhostManager`: hard `1,024` permanent/dynamic ghost limit.
6. **Pilot-first verification:** Test every milestone on the pilot set (`fallujah_west`, `operation_soul_rebel`, `fields_of_kassel`, `the_falklands`, `burning_sands`) before running `--maps all`.
7. **Wine 11.23 benchmark & launch harness (`bench/`, details in [docs/benchmarks/benchmark_harness.md](docs/benchmarks/benchmark_harness.md)):**
   - Default runner: `/usr/bin/wine` (**Wine 11.23 Staging**) + `WINESERVER=~/.local/bin/wineserver-prfix` with isolated bench prefix `~/.local/share/pr-bench/winepfx` (synced with `~/.wine` DXVK `d3d9.dll` + native DX9 DLLs, and isolated `Documents`); optional `--proton` fallback. Never pass `+noSound 1`, always run windowed (`+fullscreen 0`), and never seed a stub `General.con` with `GeneralSettings.setAutoReady 1` (causes exit code `5`).
   - `.bf2cam` tracks are zlib-compressed **36-byte** `<Ii4f3f` records (`tick, mode=0, quat, pos`) with `demo.syncCameraAndDemo 0` and `qz * qx * qy` Euler order.
   - Default timedemo: `bench/demos/battle/omaha_beach_battle_gpm_cq_64_hotzone.json` (auto-selected when `--demo`/`--hotzone` are omitted; do **not** use the legacy pre-v1.9.0.1 `fallujah_west_ins64.bf2demo`, which hits a networkable-count assert on retail v1.9.0.1).
   - Always rebuild `d3d9.dll` via `bash bench/hook/build.sh` (header-timestamp aware) and `runtime/` DLLs via `bash runtime/build.sh`; clean up aborted runs with `python3 bench/prbench.py kill`.
8. **Git hygiene & commit style:** Commit all tracked changes cleanly after every turn using a consistent scoped format: `<scope>: <concise imperative lowercase summary>` (no trailing period, subject `<= 72` chars where practical). Use component scopes (`runtime`, `pr_opti`, `pr_qol`, `manager`, `offline`, `bench`, `site`, `docs`, `release`, sub-scopes like `runtime/loader`, or comma-separated scopes like `runtime,manager`), imperative verbs (`add`, `fix`, `update`, `refactor`, `bump`), and an optional body for non-trivial rationale.
