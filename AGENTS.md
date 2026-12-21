# AGENTS.md

Offline analysis and mass optimization toolchain for **Project Reality: BF2** (Refractor 2), targeting 100% compatibility with unmodified retail `PRBF2.exe` + `RendDX9.dll`.

## Environment & Paths
- **Retail PR:BF2 data (READ-ONLY):** `/run/media/eon/ssd1/games/prbf2/mods/pr/` — **never mutate in place**; all passes write non-destructively to `--out staging/`.
- **Engine reference source:** `/home/eon/Projects/OpenBF2` (verify engine behavior/caps here before assuming).
- **Runtime:** Python 3.11+ stdlib core (`unittest` for tests) with an optional C++20 `pybind11` native accelerator (`native/_prnative` via `bash native/build.sh`, embedding `zeux/meshoptimizer` + `richgel999/rgbcx`, plus `numpy`/`Pillow` for `hlod --bake-albedo`). Core passes keep a graceful pure-Python fallback when `_prnative` is unbuilt.

## Layout (Root Package)
- `cli.py` — Unified CLI entrypoint (`list`, 14 passes, `verify`, `build-all`).
- `core/` — `config.py` (`RunConfig`, `PassReport`), `archive.py` (deterministic zip staging), `con_parser.py` (lossless `.con`/`.tweak`/`.cfg` patcher), `meshopt_bridge.py` (native/Python bridge), `orchestrator.py` (two-phase parallel `build-all`), binary I/O modules (`staticmesh_io.py`, `collisionmesh_io.py`, `roadmesh_io.py`, `occ_writer.py`, `dds_atlas.py`).
- `native/` — C++20 `pybind11` accelerator (`build.sh`, `CMakeLists.txt`, `src/` for `meshopt_ops`, `dxt_ops`, `albedo_baker`, `bsp_builder`, plus vendored `third_party/meshoptimizer` & `rgbcx`).
- `passes/` — Pass registry (`__init__.py`) + M1 (`shaders`, `config_sweep`, `tweak_sweep`, `bloat_clean`), M2 (`field_slice`, `road_decimate`, `occ_gen`, `mesh_lod`), M3/Wave C (`static_batch`, `lm_repack`, `hlod`, `terrain_prune`, `destr_convert`, `destr_audit`).
- `verify/` — Binary-cap (`.staticmesh`, `.collisionmesh`, `.mesh`, `.occ`, `.dds`, `.tai`) and invariant verification (`validator.py`).
- `bench/` — Retail `PRBF2.exe` Steam Proton benchmark & ImGui profiling harness (`prbench.py`, `hook/` 32-bit `d3d9.dll` proxy with D3D9 CTAB shader/subsystem attribution + `build.sh`, `demos/`, `waypoints/`, `results/`).
- `tools/` — Standalone inspection/simulation scripts (`audit_all_maps.py`, `bf2_mesh_parser.py`, `simulate_static_batching.py`, etc.).
- `docs/` — Master plan (`mass_optimization_tools_plan.md`), next-wave roadmap (`next_wave_optimization_plan.md`), benchmark harness & results (`benchmark_harness.md`, `benchmark_results.md`), 85-map audit (`prbf2_all_maps_audit.md`), and `fallujah_west` deep dives.

## Commands
```bash
python3 cli.py list
python3 cli.py <pass> --maps pilot --dry-run --json
python3 -m unittest discover -s tests -v
bash native/build.sh
bash bench/hook/build.sh
python3 bench/prbench.py timedemo --demo bench/demos/fallujah_west_ins64.bf2demo --cam bench/demos/fallujah_west.bf2cam --label base
python3 bench/prbench.py compare bench/results/base/prbench_summary.json bench/results/opti/prbench_summary.json
```

## Non-Negotiable Safety Invariants
1. **No Z-fighting or prone near-clip regression:** Never disable log-depth, and preserve retail PS log-depth (`shaders --mode keep-depth`, default). VS-only log-depth breaks DX9 clip-space near-plane clipping and screen-space depth interpolation on flat/low-tessellated planes intersecting the camera (verified in retail `PRBF2.exe`: clips foreground terrain into the skybox when prone at `+25cm` on `fallujah_west`, with zero GPU speedup).
2. **Cover & sightlines:** Never shrink `cullRadiusScale` on cover objects (walls, fences, trenches, sandbags, crates, rocks, vehicles/wrecks, buildings). Lock open boundary edges (windows/doorways/parapets) during QEM LOD simplification.
3. **Crop field concealment:** Never convert `fields.con` to `Undergrowth` or thin distant LODs into transparent gaps. Slice giant fields to `32–48m` tiles with height-matched canopy LODs.
4. **Gameplay & physics fidelity (matched server+client builds):** Both `server.zip` and `client.zip` (and shared server/client content zips) are shipped together, so server-side optimizations (merged `.collisionmesh` chunks, `staticobjects.con` rewrites, converting decorative destructibles) are allowed. Keep client/server archives in sync and preserve effective collision shapes, material IDs (penetration/damage), navmeshes (`.qtr`), capture zones, spawners, and gameplay-referenced objects.
5. **Retail `RendDX9.dll` & Physics binary caps (OpenBF2-verified):**
   - `D3DFMT_INDEX16`: `<= 60,000` verts per `.staticmesh` LOD / road mesh (hard cap `65,535`).
   - `SHORT4` vertex compression: merged chunks `<= 64m` extent (`< 1mm` quantization error); long-span `> 64m` chunks (`<= 128m`) must emit `GeometryTemplate.compressVertexData 0` (float32).
   - `.collisionmesh` (`v0.10` / `BspV8`): `<= 32,767` signed `int16` verts, `<= 65,535` `uint16` faces, `<= 255` faces/leaf with lossless spanning-face partitioning (never drop spanning faces; fall back to shells if unsplitable), preserving `col0`–`col3` and exact `mapMaterial` IDs.
   - `.occ` occluders (`OCCLUDERPLANESv0.2`): closed convex 4-vertex quads only, local X negated (`-x, y, z`), opposite shared-edge winding, `<= 256` verts/edges per `GROUP`, inset `>= 0.30m` inside solid windowless cores.
   - `OvergrowthAtlas.tai`: all adopted `_lod` textures must live on **page 0** (`overgrowthatlas0.dds`).
   - `GhostManager`: hard `1,024` permanent/dynamic ghost limit.
6. **Pilot-first verification:** Test every milestone on the pilot set (`fallujah_west`, `operation_soul_rebel`, `fields_of_kassel`, `the_falklands`, `burning_sands`) before running `--maps all`.
7. **Proton benchmark harness (`bench/`, details in [docs/benchmark_harness.md](docs/benchmark_harness.md)):**
   - Dedicated prefix: `/home/eon/.local/share/pr-bench/compatdata` (`GE-Proton10-34`). Never pass `+noSound 1`, always run windowed (`+fullscreen 0`), and never seed a stub `General.con` with `GeneralSettings.setAutoReady 1` (causes exit code `5`).
   - `.bf2cam` tracks are zlib-compressed **36-byte** `<Ii4f3f` records (`tick, mode=0, quat, pos`) with `demo.syncCameraAndDemo 0` and `qz * qx * qy` Euler order.
   - `LoadGameLogic` ignores `WM_LBUTTONDOWN` and polls DirectInput; `overlay.cpp` waits for post-load transition and sends `SendInput` clicks.
   - Always rebuild `d3d9.dll` via `bash bench/hook/build.sh` (header-timestamp aware) and clean up aborted runs with `wineserver -k`.
8. **Git hygiene:** Commit all tracked changes cleanly after every turn with a concise, descriptive commit message.
