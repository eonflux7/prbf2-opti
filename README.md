# PR:BF2 Optimization Concept (Mod-Wide 85-Map Research & Mass Optimization)

Static analysis findings across **all 85 PR:BF2 maps**, Refractor 2 (`OpenBF2`-verified) optimization blueprints, and Python inspection/simulation tools targeting Project Reality: BF2 (`/run/media/eon/ssd1/games/prbf2/`).

## Documentation (`docs/`)

- [benchmark_results.md](docs/benchmark_results.md) — **Measured retail `PRBF2.exe` A/B benchmark results & offline telemetry across all 5 pilot maps** (`fields_of_kassel` +92.6% Avg / +114.0% 1% Low FPS, `fallujah_west` +34.5%–50.0%, `burning_sands` +35.4%, `the_falklands`, `operation_soul_rebel`), milestone progression, visual/Z-fighting verification log, and empirical safety guardrails.
- [benchmark_harness.md](docs/benchmark_harness.md) — Steam Proton (`GE-Proton10-34`) automated timedemo & 32-bit `d3d9.dll` ImGui metrics harness guide.
- [prbf2_all_maps_audit.md](docs/prbf2_all_maps_audit.md) — **Engine-faithful forensic audit across all 85 PR:BF2 maps**: ranked worst offenders, 10 systemic root causes (global `PR_LOG_DEPTH` Early-Z kill, kitbash fragmentation, broken Overgrowth adoption & `closeDistPercentage`, quadratic Undergrowth VD, `.occ` gap, 23 giant-field maps, 17.7M road tris, 7.3GB lightmap scatter, `DestroyableObject` permanent ghost pressure), and shared-asset culprits.
- [mass_optimization_tools_plan.md](docs/mass_optimization_tools_plan.md) — **Architecture & 3-phase build plan for the `pr-opti` mass optimization toolchain** (`shaders`, `config-sweep`, `tweak-sweep`, `bloat-clean`, `mesh-lod`, `field-slice`, `road-decimate`, `occ-gen`, `static-batch`, `lm-repack`, `hlod`, `destr-audit`), 100% compatible with retail `PRBF2.exe` + `RendDX9.dll`.
- [next_wave_optimization_plan.md](docs/next_wave_optimization_plan.md) — **Next-wave optimization roadmap & native C++ (`meshoptimizer` + `rgbcx`) accelerator architecture**: UV4-baked 1-DC chunk HLODs, `.collisionmesh` merging, per-shader `d3d9.dll` profiler, closing unbatched static leakage, vegetation/OSR fixes, multi-slab `.occ` occlusion, and 85-map scaling.
- [fallujah_west_static_analysis.md](docs/fallujah_west_static_analysis.md) — Deep single-map case study of `fallujah_west` (archive/binary format reference, spatial density grid, and 13-map urban comparison).
- [fallujah_west_optimization_blueprint.md](docs/fallujah_west_optimization_blueprint.md) — Deep Refractor 2 (`OpenBF2`-verified) optimization blueprint for `fallujah_west`.

## Analysis & Simulation Tools (`tools/`)

All scripts are standalone Python 3 (stdlib only) and read directly from `/run/media/eon/ssd1/games/prbf2/mods/pr/`:

- `audit_all_maps.py` — **Engine-faithful 85-map + mod-wide shared-asset auditor** (models Refractor 2 `OverGrowth::addStaticObjects()` adoption, 85° FOV frustum sweep, 64m static batching simulation, `.occ` coverage, lightmap spatial scatter, roads, undergrowth, destructibles, and dead bloat; outputs `tools/all_maps_audit.json`).
- `bf2_mesh_parser.py` — Binary parser for BF2 `.staticmesh` (v11), `.bundledmesh` (v10), and `.skinnedmesh` files.
- `benchmark_maps.py` — Scans all 85 PR:BF2 maps for object counts, map size, density, view distance, lightmap atlases, road mesh bytes, and map-local archives.
- `analyze_fallujah_objects.py` — Resolves all `.con`/`.tweak` templates and meshes in `fallujah_west` (object types, bundles, destructibles, draw calls, triangles, `cullRadiusScale`, single-LOD templates).
- `analyze_fallujah_deep.py` — Full LOD distance parsing, shader/technique breakdown, 8×8 spatial density grid, and 85° FOV camera frustum / view-distance sensitivity simulation.
- `analyze_terrain_roads_lm_veg.py` — Heightmap elevation/water analysis, `lightmapatlas.tai`/DDS formats, undergrowth/overgrowth coverage, and hotspot tile breakdowns.
- `analyze_roads_shaders_effects.py` — Compiled road `.mesh` header inspection, secondary heightmaps, full `undergrowth.cfg`, `lightmapatlas.tai`, gameplay objects, and AI settings.
- `analyze_details_and_compare.py` — Exact compiled road geometry totals, lightmap atlas spatial scatter per 128m tile, ambient particle emitters, overgrowth mesh LODs, and shader overview.
- `compare_urban_maps.py` — Deep 13-map urban comparison (exact frustum draw calls/triangles, kitbash fragmentation `Tris/DC`, `cullRadiusScale`, flatness, lightmaps, static texture VRAM).
- `simulate_static_batching.py` — Simulates offline spatial static batching (`64m`/`96m`/`128m` cells respecting `D3DFMT_INDEX16`) and unique material signature consolidation on `fallujah_west`.

## Optimization Toolchain (Root Layout)

The offline optimization CLI lives directly at the repository root (stdlib Python 3.11+):

- `cli.py` — Unified CLI entrypoint (`python3 cli.py list`, `python3 cli.py <pass> --dry-run`, `python3 cli.py verify`).
- `core/` — Shared config/reporting (`config.py`), non-destructive deterministic zip stager (`archive.py`), lossless `.con`/`.tweak`/`.cfg` patcher (`con_parser.py`), and binary I/O modules (`staticmesh_io.py`, `roadmesh_io.py`, `occ_writer.py`, `dds_atlas.py`).
- `passes/` — Optimization pass modules grouped by milestone (`M1`: `shaders`, `config-sweep`, `tweak-sweep`, `bloat-clean`; `M2`: `field-slice`, `road-decimate`, `occ-gen`, `mesh-lod`; `M3`: `static-batch`, `lm-repack`, `hlod`, `destr-audit`).
- `verify/` — Automated OpenBF2 binary-cap and frustum telemetry validator (`validator.py`).
- `tests/` — `unittest` suite (`python3 -m unittest discover -s tests -v`).

### Quick Run Example

```bash
python3 cli.py list
python3 cli.py shaders --dry-run --json
python3 -m unittest discover -s tests -v
python3 tools/simulate_static_batching.py
python3 tools/compare_urban_maps.py
```
