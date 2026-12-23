# PR:BF2 Optimization Concept

Performance research, **runtime CPU/renderer optimization DLLs**, **offline asset optimization toolchain**, and **automated Steam Proton benchmarking harness** targeting **Project Reality: BF2** (Refractor 2 / `PRBF2.exe` + `RendDX9.dll`, verified against `/home/eon/Projects/OpenBF2`).

## Repository Layout

- **`runtime/`** — **Client-side 32-bit Windows runtime optimization DLLs** (100% compatible with retail PR multiplayer servers; zero map/netcode changes):
  - `runtime/common/` — ABI-agnostic thread pool, per-thread bump arena, and feature-toggle config (reusable in both retail hooks and OpenBF2).
  - `runtime/memory_dll/` — Drop-in thread-safe `Memory.dll` replacement (removes Refractor 2's main-thread-only `ChunkPools` abort blocker).
  - `runtime/loader/` — Zero-overhead `d3d9.dll` loader shim (auto-loads sibling `pr_opti.dll`, supports `d3d9_chain.dll` chaining for DXVK/ReShade).
  - `runtime/pr_opti/` — Retail-compatible `pr_opti.dll` implementing Tier 1 (`ObjectDrawer` `O(N)` compaction, key-cached sort, flat occluder arena, mesh enqueue fast paths) & Tier 2 (worker-thread culling/enqueue/pre-`BeginScene` overlap) against retail `PRBF2.exe` + `RendDX9.dll`, plus shared retail RVAs (`include/pr_offsets.h`).
  - `runtime/openbf2/` — Notes & future patch track for porting the exact same Tier 1 + Tier 2 optimizations directly into OpenBF2's C++ source.
- **`manager/`** — **PR Opti Manager** (lightweight multiplatform Windows + Linux Rust + `egui` GUI & CLI app for installing, updating via GitHub Releases or local bundles, configuring `pr_opti.ini`, and configuring Wine/Proton `d3d9` overrides; see [manager/README.md](manager/README.md)).
- **`offline/`** — **Mod-wide offline asset optimization toolchain** (Python 3.11+ stdlib + optional C++20 `pybind11` `meshoptimizer`/`rgbcx` accelerator):
  - `offline/cli.py` (also reachable via root `cli.py` shim or `python3 -m offline.cli`) — 14 optimization passes across M1–M3 & Wave C (`shaders`, `config-sweep`, `tweak-sweep`, `bloat-clean`, `field-slice`, `road-decimate`, `occ-gen`, `mesh-lod`, `static-batch`, `lm-repack`, `hlod`, `terrain-prune`, `destr-convert`, `destr-audit`), `verify`, and parallel `build-all`.
  - `offline/core/`, `offline/passes/`, `offline/verify/`, `offline/native/`, `offline/tests/`.
- **`bench/`** — **Automated Steam Proton (`GE-Proton10-34`) benchmark & profiling harness**:
  - `bench/prbench.py` — Non-destructive shadow runtime, timedemo automation, A/B comparison, `--cpu-profile`, `--opt-dll`, and `--memory-dll` support.
  - `bench/analyze_demo.py` — Real battle `.bf2demo` combat hotzone finder + camera track generator.
  - `bench/hook/` — Measurement-only 32-bit `d3d9.dll` proxy (ImGui HUD, D3D9 CTAB shader/subsystem attribution, 42-scope x86 CPU hook profiler).
- **`research/`** — Standalone exploratory 85-map audit, mesh parsing, static-batching simulation, and showcase scripts.
- **`docs/`** — Organized by lifecycle (see [docs/README.md](docs/README.md)):
  - [docs/plans/openbf2_cpu_optimization_plan.md](docs/plans/openbf2_cpu_optimization_plan.md) — Active runtime CPU optimization & targeted multithreading plan.
  - [docs/benchmarks/benchmark_results.md](docs/benchmarks/benchmark_results.md) — Pilot & real 100p battle demo A/B results + CPU subsystem bottleneck findings.
  - [docs/benchmarks/benchmark_harness.md](docs/benchmarks/benchmark_harness.md) — Proton benchmark & profiler harness guide.
  - [docs/plans/mass_optimization_tools_plan.md](docs/plans/mass_optimization_tools_plan.md) & [docs/plans/next_wave_optimization_plan.md](docs/plans/next_wave_optimization_plan.md) — Offline toolchain architecture & Wave A–C roadmap.
  - [docs/research/prbf2_all_maps_audit.md](docs/research/prbf2_all_maps_audit.md), [docs/research/fallujah_west_static_analysis.md](docs/research/fallujah_west_static_analysis.md), [docs/research/fallujah_west_optimization_blueprint.md](docs/research/fallujah_west_optimization_blueprint.md) — Static analysis & forensic audits.

## Quick Commands

```bash
# Offline toolchain & tests
python3 cli.py list
python3 cli.py shaders --dry-run --json
python3 -m unittest discover -s offline/tests -v
bash offline/native/build.sh

# Benchmark harness & runtime DLL builds
bash bench/hook/build.sh
bash runtime/build.sh
python3 bench/prbench.py timedemo --hotzone bench/demos/battle/omaha_beach_battle_gpm_cq_64_hotzone.json --label base --no-overlay --cpu-profile
python3 bench/prbench.py compare bench/results/base/prbench_summary.json bench/results/opti/prbench_summary.json
```
