# Runtime Optimization & QoL DLLs (`runtime/`)

Client-side 32-bit Windows DLLs for unmodified retail **Project Reality: BF2 v1.9.0.1** (`PRBF2.exe` + `RendDX9.dll` + `rhooks.dll`).

All hooks are **100% client-side** (CPU, rendering, load-time, input, and verified bugfixes) with zero map, physics, collision, or netcode changes — keeping full compatibility with retail PR multiplayer servers. Every patch verifies expected retail prologue bytes before modifying code and cleanly stands down on mismatched binaries.

## Layout
- **`common/`** — ABI-agnostic C++17 primitives (`thread_pool`, `frame_arena`, `config`) shared between retail hooks and future OpenBF2 ports.
- **`memory_dll/`** — Drop-in thread-safe `Memory.dll` replacement eliminating Refractor 2's main-thread-only `ChunkPools` cross-thread free abort (prerequisite for Tier 2 multithreading).
- **`loader/`** — Minimal zero-overhead `d3d9.dll` loader shim that forwards Direct3D9 calls (or chains `d3d9_chain.dll` for DXVK/ReShade) and auto-loads sibling `pr_opti.dll` and `pr_qol.dll`.
- **`pr_opti/`** — Retail `pr_opti.dll` implementing Tier 1 algorithmic fixes, Tier 2 worker-thread culling/enqueue/OverGrowth/overlap, Wave 3–5 frametime stability passes, and `L1`–`L8` load-time optimizations, plus shared retail RVAs (`include/pr_offsets.h`). See [docs/architecture/runtime_cpu_optimization.md](../docs/architecture/runtime_cpu_optimization.md) and [docs/architecture/load_time_optimization.md](../docs/architecture/load_time_optimization.md).
- **`pr_qol/`** — Standalone `pr_qol.dll` implementing Raw Input, dropped-tap/deadzone/joystick fixes, `setConnectionType` net-interp & UDP socket fixes, hybrid frame pacer, large-map double-precision WVP/1P-weapon fixes, verified retail PR bugfixes, and opt-in ergonomics (including USA/focal-length ADS & optic sensitivity scaling). See [docs/architecture/pr_qol.md](../docs/architecture/pr_qol.md) and [`pr_qol/pr_qol.ini`](pr_qol/pr_qol.ini).
- **`openbf2/`** — Clean C++ source-port roadmap for contributing Tier 1 & Tier 2 optimizations directly into OpenBF2.

## Building

```bash
bash runtime/build.sh
# Outputs in runtime/build/:
#   pr_opti.dll, pr_qol.dll, Memory.dll, d3d9.dll, version.txt, qol_version.txt
```

Uses `i686-w64-mingw32-g++` natively if installed, or automatically falls back to the `localhost/prbench-mingw:latest` container built from [`bench/hook/Containerfile`](../bench/hook/Containerfile).

## Configuration

- **`pr_opti.ini`** (next to `pr_opti.dll`, overlaid by `PR_OPTI_FLAGS`): feature toggles matching [`common/config.h`](common/config.h). Set `PR_OPTI_DISABLE=1` to bypass loading.
- **`pr_qol.ini`** (next to `pr_qol.dll`, overlaid by `PR_QOL_FLAGS`): feature toggles matching [`pr_qol/pr_qol.ini`](pr_qol/pr_qol.ini). Set `PR_QOL_DISABLE=1` to bypass loading.

## A/B Benchmarking via `bench/prbench.py`

```bash
PRBENCH_PR_ROOT=/path/to/prbf2 python3 bench/prbench.py timedemo \
  --hotzone bench/demos/battle/omaha_beach_battle_gpm_cq_64_hotzone.json \
  --opt-dll runtime/build/pr_opti.dll \
  --memory-dll runtime/build/Memory.dll \
  --opt-flags "cull=1,mt_cull=1,threads=4" \
  --label rt_omaha_test --no-overlay --cpu-profile
```
