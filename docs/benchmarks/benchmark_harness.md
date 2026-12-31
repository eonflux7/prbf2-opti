# PR:BF2 Wine 11.23 Benchmark & Launch Harness (`bench/`)

Automated, hands-free performance benchmarking, live profiling, and game launching harness running **unmodified retail `PRBF2.exe` + `RendDX9.dll` + `rhooks.dll`** under **Wine 11.23 (`Staging`) + custom `wineserver-prfix`** (with optional `--proton` fallback), without mutating your retail PR:BF2 installation.

`PRBENCH_PR_ROOT` auto-detects `/run/media/$USER/ssd1/games/prbf2` (or `~/games/pr/game`), or can be overridden via `PRBENCH_PR_ROOT=/path/to/prbf2` / `--pr-root /path/to/prbf2`.

## Architecture

- **`bench/prbench.py`** — Unified orchestrator CLI (`build`, `play`, `run`, `record-demo`, `gen-cam`, `timedemo`, `ab`, `compare`, `kill`, `clean`).
  - Defaults to `/usr/bin/wine` (**Wine 11.23**) + `WINESERVER=~/.local/bin/wineserver-prfix` (auto-detected, overridable via `--wine`, `--wineserver`, `PRBENCH_WINE`, `PRBENCH_WINESERVER`, or `--proton` for Steam Proton fallback).
  - Mirrors read-only retail PR:BF2 into `bench/runtime/` via symlinks (copying `PRBF2.exe`, `PRBF2_w32ded.exe`, `RendDX9.dll`, `rhooks.dll`, and `d3d9.dll` so Wine app-dir lookup resolves cleanly).
  - Stages optimization overlays into `bench/runtime/mods/pr_opti` when `--staging <dir>` is passed (zero-copy symlinks overriding only modified files).
  - Bootstraps an isolated Wine 11.23 bench prefix (`~/.local/share/pr-bench/winepfx`) synced with the same DXVK 32-bit `d3d9.dll` and native `d3dx9_24.dll`, `d3dx9_43.dll`, `d3dcompiler_43.dll` as `~/.wine` (falling back to `~/.cache/winetricks/directx9/directx_Jun2010_redist.exe` via `cabextract`), and unlinks `Documents` from `~/Documents` so seeded `Video.con`/`Profile.con` never touch your live PR profile.
  - Provides `play` to launch live PR (`PRLauncher.exe`, or `--direct` for `PRBF2.exe`) against `~/.wine` and `~/games/pr/mount.sh` using the exact same Wine 11.23 + `wineserver-prfix` stack.
- **`bench/analyze_demo.py`** — Parses real multiplayer `.bf2demo` recordings to locate peak-action combat hotzones and emits deterministic slow-pan `.bf2cam` tracks + `*_hotzone.json` specs.
- **`bench/hook/`** — Measurement-only 32-bit `d3d9.dll` COM proxy (`IDirect3D9`, `IDirect3DDevice9`, `IDirect3DSwapChain9`) + ImGui overlay:
  - Built with `bash bench/hook/build.sh` natively (`i686-w64-mingw32-g++`) or inside `localhost/prbench-mingw:latest` (`bench/hook/Containerfile`).
  - `build.sh` tracks `src/*.h` timestamps and rebuilds all `src/*.cpp` whenever any header changes.
  - Tracks FPS, 1%/0.1% lows, frame time, CPU submit ms, async GPU timestamp ms, draw calls (backbuffer vs offscreen), triangles, tris/DC, shader switches, unique textures, texture binds, render-state changes, CTAB per-subsystem shader attribution, created texture/geometry VRAM, plus recorded-window timestamps (`record_start_epoch_ms` / `record_end_epoch_ms`), `unfocused_frames`, `focus_transitions`, and `present_errors`.
  - Exports `prbench_summary.json`, `prbench_frames.csv`, `prbench.log`, and clean BMP + JSON snapshots (captured before ImGui renders).
  - Live hotkeys: `F9` Record/Stop, `F10` Toggle HUD, `F11` Toggle Mouse Capture, `F12` Screenshot + JSON.
  - Auto-continues `"BF2 Error"` assertion dialogs and logs them to `prbench.log`.
  - Zero-overhead mode (`--no-overlay`, default for `timedemo`) skips ImGui rendering while still collecting metrics, screenshots, and auto-join.
- **`bench/infantry_showcase.py` & `bench/render_infantry_showcase.py`** — Deterministic dual-client (`PRBF2_w32ded.exe` + 4× ACOG Observer `PRBF2.exe` + scripted Actor `PRBF2.exe`) infantry interpolation/extrapolation accuracy harness with a live 3D debug hitbox overlay:
  - Uses `bench/build/dbghelp_srv.dll` (`bench/hook/src/srv_hitbox_dll.cpp`, `hitbox_shm.h`) inside the disposable dedicated server to publish authoritative live + shot-now lag-compensated 3D collision skeleton capsules (`LatencyCompensation::getLatency` + `IPhysicsNode::getLatencyCompensatedTransformation` + `Soldier::getCollisionSkeleton`) over lock-free seqlock shared memory (`hitbox_shm.bin`) alongside `server_truth.csv`.
  - Runs a deterministic Python UDP impairment proxy (`lan_0ms`, `normal_70ms`, `eu_80ms`, `jitter_160ms`, `loss_200ms`) and renders synced 3D wireframe hitboxes (**Cyan** Client vs **Red** Server LagComp vs **Yellow** Server Live) directly into 120 FPS captures + `infantry_trace.csv` across `field_sprint` (65 m open sprint/stop/reverse/zigzag) and `corner_creep` (`basebarracks` crouch-creep & wide peek).
  - `bench/render_infantry_showcase.py` composites matched Stock vs PR QoL captures into 1080p60 side-by-side 1.0×/0.5× slow-motion comparison videos with a synchronized live position-error graph.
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

# Run hands-free baseline timedemo (defaults to the v1.9.0.1 100p Omaha Beach battle hotzone when --demo/--hotzone are omitted)
python3 bench/prbench.py timedemo \
  --label ab_base \
  --no-overlay --max-frames 300 --screenshot-frames 50,150,250

# Run hands-free runtime DLL verification on the default 100p Omaha Beach battle hotzone with CPU profiling
python3 bench/prbench.py timedemo \
  --hotzone bench/demos/battle/omaha_beach_battle_gpm_cq_64_hotzone.json \
  --opt-dll runtime/build/pr_opti.dll \
  --qol-dll runtime/build/pr_qol.dll \
  --memory-dll runtime/build/Memory.dll \
  --label rt_omaha \
  --no-overlay --cpu-profile

# Run interleaved A/B/B/A timedemo benchmark with median aggregation, clock/focus telemetry & taint checks
python3 bench/prbench.py ab \
  --hotzone bench/demos/battle/reichswald_battle_gpm_cq_32_hotzone.json \
  --width 2560 --height 1440 --fps 60 --no-overlay \
  --opt-dll runtime/build/pr_opti.dll --memory-dll runtime/build/Memory.dll \
  --a-label retail --a-no-dlls \
  --b-label opti --b-qol-dll runtime/build/pr_qol.dll \
  --repeats 3 --label ab_reichswald

# Print A/B delta table with clock/focus parity & taint warnings (or add --json)
python3 bench/prbench.py compare \
  bench/results/ab_base/prbench_summary.json \
  bench/results/ab_opti/prbench_summary.json

# Launch live PR:BF2 (PRLauncher) on ~/.wine via Wine 11.23 + wineserver-prfix
python3 bench/prbench.py play

# Interactive run with live ImGui HUD
python3 bench/prbench.py run --map fallujah_west --gamemode gpm_insurgency --max-players 64 --label live

# Kill any stray wineserver in the isolated bench prefix
python3 bench/prbench.py kill
```

## Profiling & Runtime A/B Flags

- **`--cpu-profile`** (`PRBENCH_CPU_PROFILE=1`): Installs lightweight x86 call/vtable timing hooks across `PRBF2.exe` and `RendDX9.dll` (deferred until after timedemo fast-forward) with `< 0.1%` overhead. Emits category rollups and per-subsystem self/inclusive/max-spike timings into `prbench_summary.json` and `prbench.py compare`.
- **`--load-profile`** (`PRBENCH_LOAD_PROFILE=1`): Captures chronological startup and map-load timings into `prbench_load.log`.
- **`--hotzone <json>`**: Drives a real multiplayer battle `.bf2demo` recording using a hotzone spec generated by `bench/analyze_demo.py`, using **L4 fast-forward** (bypasses rendering, ragdolls, sound, frame interpolation, HUD/player frame updates, and non-authoritative demo sim steps while keeping `GameClient::receive`, `ObjectManager::frameUpdates`, and `destroyObjects`/`checkMessages` active, then settles in full-sim L3 for `900` frames / 15s @ 60Hz before the 300-frame full-render warmup pre-roll). Configurable via `PRBENCH_FF_LEVEL` (`4` default, `3` legacy L3, `0` off), `PRBENCH_FF_SETTLE_FRAMES` (default `900`), and `PRBENCH_FF_OBJ_STRIDE` (default `16`).
- **`--opt-dll <path>`** (`PRBENCH_OPT_DLL`): Stages a 32-bit runtime optimization DLL (e.g. `runtime/build/pr_opti.dll`) into `bench/runtime/` and instructs `d3d9.dll` to load it cleanly for A/B benchmarking under identical measurement hooks.
- **`--memory-dll <path>`**: Stages a drop-in replacement `Memory.dll` (e.g. `runtime/build/Memory.dll`) into `bench/runtime/` without modifying retail files.
- **`--opt-flags <str>`** (`PR_OPTI_FLAGS`): Passes feature toggle flags (e.g. `cull=1,mt_cull=1`) to `pr_opti.dll` so individual passes can be A/B isolated from one build.
- **Hardware Telemetry, Focus & Taint Checks (always on):** Every `run`/`timedemo`/`ab` execution runs a 4 Hz background `HardwareMonitor` capturing CPU governor/EPP, per-core CPU MHz, NVIDIA GPU clock/mem/temp/power (`nvidia-smi`), and DXVK swapchain health (`recreating swapchain` / `Surface does not allow swapchain creation`), filtered strictly to the hook's `[record_start_epoch_ms, record_end_epoch_ms]` window and saved under `"environment"` in `prbench_summary.json`. Runs are automatically flagged `tainted: true` if focus was lost (`unfocused_frames > 0`), DXVK swapchain creation failed during recording, `Present()` returned errors, CPU governor/EPP shifted mid-run, or CPU/GPU clocks swung excessively; `prbench.py compare` surfaces per-run taint, governor/EPP mismatches, and `> 3%` CPU/GPU clock drift.
- **`ab` Interleaved A/B Runner & Isolation Flags:** `prbench.py ab` alternates `A/B` and `B/A` across `--repeats N` (default `3`, with `--cooldown 3.0` and `--retry-tainted 1`), reports medians and `[min..max]` spreads across clean repeats, and writes `<label>_ab_summary.json`. Launch isolation flags `--power-profile {none,performance,balanced}` (wraps via `powerprofilesctl launch -p <profile>` when `power-profiles-daemon` is active; default `performance` for `ab`) and `--gamescope` (nested compositor for unobstructed focus when `gamescope` is installed) work across `run`, `timedemo`, and `ab`.

## Verified OpenBF2 & Wine 11.23 Invariants

1. **Never pass `+noSound 1` to `PRBF2.exe`:** Skipping `BF2Audio.dll` init skips PR's native `rhooks.dll` load and triggers a fatal HUD assert.
2. **Always run windowed (`+fullscreen 0`):** Avoids Wine/Wayland `xf86vm_free_modes` crashes.
3. **Never seed a stub `General.con` with `GeneralSettings.setAutoReady 1`:** Causes retail `PRBF2.exe` to exit with code `5` right after map load. (`GSDemo` already forces `getAutoReady() == true`.)
4. **Loading-screen auto-join:** `LoadGameLogic` ignores `WM_LBUTTONDOWN` and polls DirectInput. The harness handles post-load auto-join directly via `LoadGameLogic::isDone` / `MenuEvent(15)` (with `SendInput` fallback).
5. **`.bf2cam` binary layout (`DemoSpectatorCamera.cpp`):** Zlib-compressed stream of **36-byte** little-endian records (`<Ii4f3f`: `uint32 tick`, `int32 mode` where `0 = Mode_FreeFlying`, `Quat(x,y,z,w)`, `Vec3(x,y,z)`). Always use `demo.syncCameraAndDemo 0` for waypoint tracks and `qz * qx * qy` Euler order for a level horizon.
6. **Map default-faction layer for `record-demo`:** `detect_default_layer()` auto-picks a safe layer matching `init.con` to avoid `Template id ... not found` mismatches.
7. **DXVK & native DX9 shader compilers:** Retail `RendDX9.dll` needs DXVK `d3d9.dll` plus native `d3dx9_24.dll`, `d3dx9_43.dll`, and `d3dcompiler_43.dll` (`WINEDLLOVERRIDES="d3d9=n,b;d3dx9_24=n,b;d3dx9_43=n,b;d3dcompiler_43=n,b"`). First launch populates the ~23 MB shader cache.
8. **Process cleanup:** If aborting a run manually, kill leftover Wine children in the bench prefix with:
   ```bash
   python3 bench/prbench.py kill
   ```
