# Runtime Engine Optimization DLLs (`runtime/`)

Client-side 32-bit Windows runtime optimizations for **Project Reality: BF2** (`PRBF2.exe` + `RendDX9.dll` + `Memory.dll`), designed from [docs/plans/openbf2_cpu_optimization_plan.md](../docs/plans/openbf2_cpu_optimization_plan.md).

All optimizations here are **100% client-side CPU/rendering only** — zero map, physics, collision, or network changes — so they remain compatible with unmodified retail PR multiplayer servers.

## Layout
- `common/` — ABI-agnostic C++17 primitives (`thread_pool`, `frame_arena`, `config`) shared between retail hooks and future OpenBF2 ports.
- `memory_dll/` — Phase 0: drop-in thread-safe `Memory.dll` replacement (eliminates Refractor 2's main-thread-only `ChunkPools` cross-thread free abort).
- `pr_opti/` — Retail-compatible 32-bit `pr_opti.dll` implementing Tier 1 & Tier 2 hooks against retail `PRBF2.exe` + `RendDX9.dll`, plus shared retail RVA table (`include/pr_offsets.h`, also used by `bench/hook/`).
- `openbf2/` — Notes and future patch track for porting Tier 1 & Tier 2 directly into OpenBF2 C++ source.

## Building

```bash
bash runtime/build.sh
# Output: runtime/build/pr_opti.dll
```

Uses `i686-w64-mingw32-g++` natively if installed, or reuses the `localhost/prbench-mingw:latest` container built from `bench/hook/Containerfile`.

## A/B Benchmarking via `bench/prbench.py`

```bash
python3 bench/prbench.py timedemo \
  --hotzone bench/demos/battle/omaha_beach_battle_gpm_cq_64_hotzone.json \
  --opt-dll runtime/build/pr_opti.dll \
  --opt-flags "cull=1,mt_cull=1,threads=4" \
  --label rt_omaha_test --no-overlay --cpu-profile
```
