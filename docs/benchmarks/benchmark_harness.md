# PR:BF2 Steam Proton Benchmark & ImGui Profiling Harness (`bench/`)

Automated, hands-free performance benchmarking and live profiling harness running **unmodified retail `PRBF2.exe` + `RendDX9.dll` + `rhooks.dll`** under Steam Proton (`GE-Proton10-34`), without mutating your retail PR:BF2 installation.

Set `PRBENCH_PR_ROOT=/path/to/prbf2` (or pass `--pr-root /path/to/prbf2`) to point the harness at your read-only retail PR:BF2 root directory.

## Architecture

- **`bench/prbench.py`** — Orchestrator CLI (`build`, `run`, `record-demo`, `gen-cam`, `timedemo`, `compare`, `clean`).
  - Mirrors read-only retail PR:BF2 into `bench/runtime/` via symlinks (copying `PRBF2.exe`, `PRBF2_w32ded.exe`, `RendDX9.dll`, `rhooks.dll`, and `d3d9.dll` so Wine app-dir lookup resolves cleanly).
  - Stages optimization overlays into `bench/runtime/mods/pr_opti` when `--staging <dir>` is passed (zero-copy symlinks overriding only modified files).
  - Auto-extracts native 32-bit `d3dx9_24.dll`, `d3dx9_43.dll`, and `d3dcompiler_43.dll` from `~/.cache/winetricks/directx9/directx_Jun2010_redist.exe` via `cabextract` into `pfx/drive_c/windows/syswow64/` if missing or Wine stubs.
  - Seeds deterministic `Video.con` / `Profile.con` / `Global.con` in a dedicated Proton prefix (`~/.local/share/pr-bench/compatdata`).
- **`bench/analyze_demo.py`** — Parses real multiplayer `.bf2demo` recordings to locate peak-action combat hotzones and emits deterministic slow-pan `.bf2cam` tracks + `*_hotzone.json` specs.
- **`bench/hook/`** — Measurement-only 32-bit `d3d9.dll` COM proxy (`IDirect3D9`, `IDirect3DDevice9`, `IDirect3DSwapChain9`) + ImGui overlay:
  - Built with `bash bench/hook/build.sh` natively (`i686-w64-mingw32-g++`) or inside `localhost/prbench-mingw:latest` (`bench/hook/Containerfile`).
  - `build.sh` tracks `src/*.h` timestamps and rebuilds all `src/*.cpp` whenever any header changes.
  - Tracks FPS, 1%/0.1% lows, frame time, CPU submit ms, async GPU timestamp ms, draw calls (backbuffer vs offscreen), triangles, tris/DC, shader switches, unique textures, texture binds, render-state changes, CTAB per-subsystem shader attribution, and created texture/geometry VRAM.
  - Exports `prbench_summary.json`, `prbench_frames.csv`, `prbench.log`, and clean BMP + JSON snapshots (captured before ImGui renders).
  - Live hotkeys: `F9` Record/Stop, `F10` Toggle HUD, `F11` Toggle Mouse Capture, `F12` Screenshot + JSON.
  - Auto-continues `"BF2 Error"` assertion dialogs and logs them to `prbench.log`.
  - Zero-overhead mode (`--no-overlay`, default for `timedemo`) skips ImGui rendering while still collecting metrics, screenshots, and auto-join.
- **`bench/demos/` & `bench/waypoints/`** — Recorded `.bf2demo` files, waypoint JSONs, generated `.bf2cam` camera tracks, and real-battle `*_hotzone.json` specs (large raw battle `.bf2demo` files are gitignored).
- **`bench/results/<label>/`** — Per-run outputs (`prbench_summary.json`, `prbench_frames.csv`, `shot_*.bmp`, `snapshot_*.json`, `prbench.log`).

## Common Commands

```bash
export PRBENCH_PR_ROOT=/path/to/prbf2

# Build 32-bit d3d9.dll proxy hook
bash bench/hook/build.sh

# Headlessly record a .bf2demo via PRBF2_w32ded.exe (auto-selects a default-faction layer)
python3 bench/prbench.py record-demo --map fallujah_west --duration 15 --out bench/demos/fallujah_west_ins64.bf2demo

# Generate a deterministic .bf2cam free-camera track from waypoints
python3 bench/prbench.py gen-cam --waypoints bench/waypoints/fallujah_west.json --out bench/demos/fallujah_west.bf2cam

# Run hands-free baseline timedemo (zero overlay overhead, auto-exits at camera EOF or --max-frames)
python3 bench/prbench.py timedemo \
  --demo bench/demos/fallujah_west_ins64.bf2demo \
  --cam bench/demos/fallujah_west.bf2cam \
  --label ab_base \
  --warmup-frames 20 --max-frames 300 --screenshot-frames 50,150,250

# Run hands-free runtime DLL A/B on a 100p battle hotzone with CPU profiling
python3 bench/prbench.py timedemo \
  --hotzone bench/demos/battle/omaha_beach_battle_gpm_cq_64_hotzone.json \
  --opt-dll runtime/build/pr_opti.dll \
  --memory-dll runtime/build/Memory.dll \
  --label rt_omaha \
  --no-overlay --cpu-profile

# Print A/B delta table (or add --json)
python3 bench/prbench.py compare \
  bench/results/ab_base/prbench_summary.json \
  bench/results/ab_opti/prbench_summary.json

# Interactive run with live ImGui HUD
python3 bench/prbench.py run --map fallujah_west --gamemode gpm_insurgency --max-players 64 --label live
```

## Profiling & Runtime A/B Flags

- **`--cpu-profile`** (`PRBENCH_CPU_PROFILE=1`): Installs lightweight x86 call/vtable timing hooks across `PRBF2.exe` and `RendDX9.dll` (deferred until after timedemo fast-forward) with `< 0.1%` overhead. Emits category rollups and per-subsystem self/inclusive/max-spike timings into `prbench_summary.json` and `prbench.py compare`.
- **`--load-profile`** (`PRBENCH_LOAD_PROFILE=1`): Captures chronological startup and map-load timings into `prbench_load.log`.
- **`--hotzone <json>`**: Drives a real multiplayer battle `.bf2demo` recording using a hotzone spec generated by `bench/analyze_demo.py`, using `L3` fast-forward to reach the peak combat window quickly before a 150-tick full-render warmup pre-roll.
- **`--opt-dll <path>`** (`PRBENCH_OPT_DLL`): Stages a 32-bit runtime optimization DLL (e.g. `runtime/build/pr_opti.dll`) into `bench/runtime/` and instructs `d3d9.dll` to load it cleanly for A/B benchmarking under identical measurement hooks.
- **`--memory-dll <path>`**: Stages a drop-in replacement `Memory.dll` (e.g. `runtime/build/Memory.dll`) into `bench/runtime/` without modifying retail files.
- **`--opt-flags <str>`** (`PR_OPTI_FLAGS`): Passes feature toggle flags (e.g. `cull=1,mt_cull=1`) to `pr_opti.dll` so individual passes can be A/B isolated from one build.

## Verified OpenBF2 & Proton Invariants

1. **Never pass `+noSound 1` to `PRBF2.exe`:** Skipping `BF2Audio.dll` init skips PR's native `rhooks.dll` load and triggers a fatal HUD assert.
2. **Always run windowed (`+fullscreen 0`):** Avoids Wine/Wayland `xf86vm_free_modes` crashes.
3. **Never seed a stub `General.con` with `GeneralSettings.setAutoReady 1`:** Causes retail `PRBF2.exe` to exit with code `5` right after map load. (`GSDemo` already forces `getAutoReady() == true`.)
4. **Loading-screen auto-join:** `LoadGameLogic` ignores `WM_LBUTTONDOWN` and polls DirectInput. The harness handles post-load auto-join directly via `LoadGameLogic::isDone` / `MenuEvent(15)` (with `SendInput` fallback).
5. **`.bf2cam` binary layout (`DemoSpectatorCamera.cpp`):** Zlib-compressed stream of **36-byte** little-endian records (`<Ii4f3f`: `uint32 tick`, `int32 mode` where `0 = Mode_FreeFlying`, `Quat(x,y,z,w)`, `Vec3(x,y,z)`). Always use `demo.syncCameraAndDemo 0` for waypoint tracks and `qz * qx * qy` Euler order for a level horizon.
6. **Map default-faction layer for `record-demo`:** `detect_default_layer()` auto-picks a safe layer matching `init.con` to avoid `Template id ... not found` mismatches.
7. **Native DX9 shader compilers:** Retail `RendDX9.dll` needs native `d3dx9_24.dll`, `d3dx9_43.dll`, and `d3dcompiler_43.dll` (`WINEDLLOVERRIDES="d3d9=n,b;d3dx9_24=n,b;d3dx9_43=n,b;d3dcompiler_43=n,b"`). First launch populates the ~23 MB shader cache.
8. **Process cleanup:** If aborting a run manually, kill leftover Wine children with:
   ```bash
   WINEPREFIX="$HOME/.local/share/pr-bench/compatdata/pfx" \
     "$HOME/.local/share/Steam/compatibilitytools.d/GE-Proton10-34/files/bin/wineserver" -k
   ```
