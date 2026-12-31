# Runtime Optimization & QoL DLLs (`runtime/`)

Client-side 32-bit Windows DLLs for unmodified retail **Project Reality: BF2 v1.9.0.1** (`PRBF2.exe` + `RendDX9.dll` + `rhooks.dll`).

All hooks are **100% client-side** (CPU, rendering, load-time, input, and verified bugfixes) with zero map, physics, collision, or netcode changes — keeping full compatibility with retail PR multiplayer servers. Every patch verifies expected retail prologue bytes before modifying code and cleanly stands down on mismatched binaries.

## Layout
- **`common/`** — ABI-agnostic C++17 primitives (`thread_pool`, `timing`, `diag`, `config`, `loader_status`, `status_overlay`) shared between retail hooks and future OpenBF2 ports.
- **`memory_dll/`** — Optional standalone drop-in thread-safe `Memory.dll` reference implementation (no longer required for retail installs — `pr_opti.dll` now integrates the same TLS slab + LFH allocator directly into unmodified stock `Memory.dll` at runtime via `memory_opt.cpp`).
- **`loader/`** — Minimal zero-overhead `d3d9.dll` loader shim that forwards Direct3D9 calls (chaining managed `d3d9_dxvk.dll` with self-healing System32 fallback and `d3d9_chain.dll` for ReShade/custom DXVK), auto-loads sibling `pr_opti.dll` and `pr_qol.dll`, exports `PrLoader_GetStatus()` for the in-game status banner (including active backend & display mode), and runs an optional cached (24h, `.pr_opti_update_cache.json`) async `WinHTTP` update check against the release manifest.
- **`pr_opti/`** — Retail `pr_opti.dll` (`v1.6.6`) implementing runtime-integrated thread-safe `Memory.dll` allocator hooking with empty-slab VA reclaim (`memory_opt.cpp`, leaving stock `Memory.dll` untouched on disk), selective `D3DPOOL_DEFAULT` static 2D `.dds` texture offload (`tex_va_opt.cpp`), Tier 1 algorithmic fixes, direct D3D9 binding across `RaShader`, terrain, particles, HUD, and undergrowth, Tier 2 physical-core-aware lock-free hybrid-spin worker-thread culling/enqueue/OverGrowth/overlap/visual-update, Wave A–D frametime & `sim_opt` passes, fast disconnect (`disconnect_opt.cpp`), and `L1`–`L12` load-time optimizations, plus shared retail RVAs (`include/pr_offsets.h`). See [docs/architecture/runtime_cpu_optimization.md](../docs/architecture/runtime_cpu_optimization.md) and [docs/architecture/load_time_optimization.md](../docs/architecture/load_time_optimization.md).
- **`pr_qol/`** — Standalone `pr_qol.dll` (`v0.7.4`) organized across Input & Aiming, Network & Remote Interpolation, Frame Pacing & Latency, Graphics Clarity & 4km–8km Precision (16× AF, MSAA ATOC, 2048–4096 px stabilized shadows, double-precision WVP, opt-in Borderless windowed fullscreen), Audio Fidelity (render-rate 3D listener, voice cap lift, OpenAL Soft HRTF/limiter), verified retail PR bugfixes, and ergonomics. See [docs/architecture/pr_qol.md](../docs/architecture/pr_qol.md) and [`pr_qol/pr_qol.ini`](pr_qol/pr_qol.ini).
- **`openal/`** — Reproducible 32-bit Windows **OpenAL Soft 1.25.2** build (`build_openal.sh`) emitting `BF2OpenAL.dll` with EAX 3.0/5.0, embedded Default HRTF, static runtime, and two LGPL-documented BF2/PR compatibility patches.
- **`openbf2/`** — Clean C++ source-port roadmap for contributing Tier 1 & Tier 2 optimizations directly into OpenBF2.

## Building

```bash
bash runtime/build.sh
# Outputs in runtime/build/:
#   pr_opti.dll, pr_qol.dll, Memory.dll, d3d9.dll, version.txt, qol_version.txt,
#   symbols/{pr_opti,pr_qol,Memory,d3d9}.{pdb,dll.map}

# Optional: build patched OpenAL Soft 1.25.2 BF2OpenAL.dll (uses the same pinned LLVM-MinGW toolchain)
bash runtime/openal/build_openal.sh
# Outputs in runtime/build/:
#   BF2OpenAL.dll, OpenAL-Soft-COPYING.txt, OpenAL-Soft-NOTICE.txt
```

Uses **CMake + Ninja** with a pinned, SHA-256-verified **LLVM-MinGW** (`Clang 23.1.8 + LLD + UCRT`, auto-cached in `~/.cache/prbf2-opti` via [`cmake/ensure_llvm_mingw.sh`](../cmake/ensure_llvm_mingw.sh)) for identical local and CI builds with ThinLTO and native CodeView `.pdb` symbols. Set `PR_TOOLCHAIN=gcc` to build with system `i686-w64-mingw32-g++` for A/B comparison.

## Configuration

- **`pr_opti.ini`** (next to `pr_opti.dll`, overlaid by `PR_OPTI_FLAGS`): feature toggles matching [`common/config.h`](common/config.h) (including `status_overlay = menu|always|off` and `check_updates = 1|0`). Set `PR_OPTI_DISABLE=1` to bypass loading.
- **`pr_qol.ini`** (next to `pr_qol.dll`, overlaid by `PR_QOL_FLAGS`): feature toggles matching [`pr_qol/pr_qol.ini`](pr_qol/pr_qol.ini) (including `status_overlay = menu|always|off` and `check_updates = 1|0`). Set `PR_QOL_DISABLE=1` to bypass loading.

## A/B Benchmarking via `bench/prbench.py`

```bash
PRBENCH_PR_ROOT=/path/to/prbf2 python3 bench/prbench.py timedemo \
  --hotzone bench/demos/battle/omaha_beach_battle_gpm_cq_64_hotzone.json \
  --opt-dll runtime/build/pr_opti.dll \
  --opt-flags "cull=1,mt_cull=1,threads=0" \
  --label rt_omaha_test --no-overlay --cpu-profile
```
