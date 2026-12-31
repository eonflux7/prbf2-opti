# Documentation Index

Documentation is organized across four areas:

## Support & Troubleshooting
- [TROUBLESHOOTING.md](TROUBLESHOOTING.md) — **Troubleshooting, Support Bundles & Crash Symbolization** — exporting one-click Support Bundles, Defender/SmartScreen, `Program Files` UAC fallback logs, Wine/Proton overrides, ReShade/overlay conflicts, crash bisection, and maintainer symbol resolution.

## Architecture & Implementation (`docs/architecture/`)
- [runtime_cpu_optimization.md](architecture/runtime_cpu_optimization.md) — **Runtime CPU optimization & targeted multithreading (`pr_opti.dll` v1.2.1 + `Memory.dll`)** — measured per-subsystem CPU profiles, Tier 1 algorithmic fixes & direct `RaShader` constant coalescing / fused `drawWalkNear`, Tier 2 lock-free hybrid-spin worker-thread culling/enqueue/OverGrowth/overlap, Wave 3–8 frametime, terrain/HUD, stutter reduction & zero-rebuild `sim_opt` passes, and OpenBF2 porting guide.
- [load_time_optimization.md](architecture/load_time_optimization.md) — **Load-time & benchmark fast-forward architecture (`L1`–`L8`)** — measured 80.0 s → 26.0 s (`3.1×`) retail load reduction across GameSpy bypass, shader `.cfx` caching, O(1) archive/console/HUD caches, and parallel ZIP DDS prefetch.
- [pr_qol.md](architecture/pr_qol.md) — **Client-side QoL & verified retail PR bugfix DLL (`pr_qol.dll` v0.4.1 + OpenAL Soft 1.25.2)** — `rhooks.dll` coexistence policy and subsystem-by-subsystem breakdown covering Input & Aiming, Network & Remote Interpolation, Frame Pacing & Display Latency, Graphics Clarity & 4km–8km Precision, Audio Fidelity & OpenAL Soft 1.25.2, Verified Retail Bugfixes, Window & Desktop Ergonomics, and full `pr_qol.ini` reference.
- [offline_toolchain.md](architecture/offline_toolchain.md) — **Mod-wide offline asset optimization toolchain (`offline/`)** — 7 safety invariants, 14 implemented passes across M1–M3 & Wave C, C++20 `pybind11` (`meshoptimizer` + `rgbcx` + SAH BSP) native accelerator, and automated `verify` gate.

## Benchmarks & Profiling (`docs/benchmarks/`)
- [benchmark_results.md](benchmarks/benchmark_results.md) — **Measured retail `PRBF2.exe` v1.9.0.1 A/B results** — Wave 5 8-map 1440p60 100-player battle 3-way benchmarks, load-time progression, dense-area & pilot offline results, and empirical safety guardrails.
- [benchmark_harness.md](benchmarks/benchmark_harness.md) — **Wine 11.23 (`wineserver-prfix`, optional `--proton`) automated timedemo & 32-bit `d3d9.dll` metrics/CTAB/CPU profiler harness guide** (`bench/prbench.py`, `bench/analyze_demo.py`, `bench/hook/`).

## Forensic Audits & Research (`docs/research/`)
- [weapon_deviation_and_recoil.md](research/weapon_deviation_and_recoil.md) — Forensic engine & 518-weapon audit of retail `SoldierDeviationComp`, `DeviationComp::postFire`, server-only `DeviationOnSwitch` weapon-switch desync (`realityutilities.pyc`), sniper `<= 0.01f` zero-deviation cliff, shipped buckshot `subProjectileDev` bug, GPMG `59× × 5×` vertical turn trap, and `SoldierBasedRecoilComp` tick-order bugs.
- [mp_vehicle_bug_audit.md](research/mp_vehicle_bug_audit.md) — Forensic trace of multiplayer-only vehicle gameplay regressions (multi-level zoom jumping, CAS HUD afterburner+freelook regression, and why local/co-op didn't reproduce), tracing both to stale `HotUpdateEntry::freqType` caching in `pr_opti.dll` (`sim_phys_nodes.cpp`), plus next-session plan for vehicle camera & emplacement jitter.
- [audio_graphics_qol.md](research/audio_graphics_qol.md) — Forensic binary audit of retail `RendDX9.dll` 2×/4× anisotropy caps, long-session `GlobalTime`, `SkinnedMesh`/`pr_opti` 4km worker WVP precision, Creative `BF2OpenAL.dll` vs OpenAL Soft hot-plug, `BfSound` Doppler spikes, and already-patched MSAA depth-stencil leak.
- [input_network_latency_qol.md](research/input_network_latency_qol.md) — Forensic binary audit of retail `PRBF2.exe` + `RendDX9.dll` GPU render-ahead/fence spin, sub-33ms dropped taps, UDP socket buffers, long-session interpolation precision, remote soldier rotation, and joystick disconnect freezes.
- [mouse_sensitivity_and_optics.md](research/mouse_sensitivity_and_optics.md) — Forensic audit of retail mouse scaling, PR's `0x005A61EC` FOV-scaling binary patch, weapon `.tweak` `mouseSpeedMod` distributions, and `pr_qol.dll` USA/ADS design.
- [prbf2_all_maps_audit.md](research/prbf2_all_maps_audit.md) — Mod-wide 85-map forensic audit (root causes, shared-asset offenders, ranked worst maps).
- [fallujah_west_static_analysis.md](research/fallujah_west_static_analysis.md) — Deep single-map archive/binary format & 13-map urban analysis.
- [fallujah_west_optimization_blueprint.md](research/fallujah_west_optimization_blueprint.md) — OpenBF2-verified optimization blueprint for `fallujah_west`.
