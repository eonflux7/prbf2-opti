# Documentation Index

Documentation is organized by lifecycle across three areas:

## Active Plans (`docs/plans/`)
- [pr_qol_plan.md](plans/pr_qol_plan.md) — **Client-side QoL & retail bugfix DLL plan (`pr_qol.dll`)** (Raw Input, keyboard overflow fix, `setConnectionType` net-interp clobber fix, hybrid frame pacer, verified unpatched retail PR bugfix pack, and `rhooks.dll` coexistence audit).
- [load_time_optimization_plan.md](plans/load_time_optimization_plan.md) — **Load-time & benchmark iteration optimization plan** (measured 80 s retail load + 165–225 s battle fast-forward profiles, Tier 1–3 roadmap targeting ~18–25 s game load and ~5× faster battle benchmark iteration).
- [openbf2_cpu_optimization_plan.md](plans/openbf2_cpu_optimization_plan.md) — **Active runtime CPU optimization & targeted multithreading plan** (Tier 1 single-threaded algorithmic fixes + Tier 2 worker-thread culling/enqueue/overlap, backed by live retail `PRBF2.exe` + `RendDX9.dll` per-subsystem CPU profiles and OpenBF2 source audit).
- [next_wave_optimization_plan.md](plans/next_wave_optimization_plan.md) — **Offline Wave A–C optimization roadmap & native C++ (`meshoptimizer` + `rgbcx`) accelerator** (UV4-baked HLODs, `.collisionmesh` merging, terrain pruning, decorative destructible conversion).
- [mass_optimization_tools_plan.md](plans/mass_optimization_tools_plan.md) — **Offline M1–M3 `pr-opti` toolchain architecture** (14 passes, OpenBF2 binary caps, non-destructive deterministic zip staging).

## Benchmarks & Profiling (`docs/benchmarks/`)
- [benchmark_results.md](benchmarks/benchmark_results.md) — **Measured retail `PRBF2.exe` A/B results** across the 5 pilot maps and 4 real 100-player battle demos (`omaha_beach`, `donbas`, `burning_sands`, `operation_falcon`), plus per-subsystem CPU profiling findings and safety verification logs.
- [benchmark_harness.md](benchmarks/benchmark_harness.md) — **Steam Proton (`GE-Proton10-34`) automated timedemo & 32-bit `d3d9.dll` metrics/CPU profiler harness guide** (including `--cpu-profile`, `--opt-dll`, and `--memory-dll` runtime A/B flags).

## Historical Static Analysis & Audits (`docs/research/`)
- [input_network_latency_qol.md](research/input_network_latency_qol.md) — Forensic audit of retail `PRBF2.exe` + `RendDX9.dll` input responsiveness, GPU render-ahead latency, UDP socket buffering, long-session interpolation precision, remote soldier rotation interpolation, and joystick disconnect freezes.
- [mouse_sensitivity_and_optics.md](research/mouse_sensitivity_and_optics.md) — Forensic audit of retail `PRBF2.exe` mouse scaling, the `0x005A61EC` FOV-scaling binary patch, weapon `.tweak` `mouseSpeedMod` distributions, and `pr_qol.dll` USA/ADS design.
- [prbf2_all_maps_audit.md](research/prbf2_all_maps_audit.md) — Mod-wide 85-map forensic audit (root causes, shared-asset offenders, ranked worst maps).
- [fallujah_west_static_analysis.md](research/fallujah_west_static_analysis.md) — Deep single-map archive/binary format & 13-map urban analysis.
- [fallujah_west_optimization_blueprint.md](research/fallujah_west_optimization_blueprint.md) — OpenBF2-verified optimization blueprint for `fallujah_west`.
