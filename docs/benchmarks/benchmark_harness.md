# PR:BF2 Steam Proton Benchmark & ImGui Profiling Harness (`bench/`)

Automated, hands-free performance benchmarking and live profiling harness running **unmodified retail `PRBF2.exe` + `RendDX9.dll` + `rhooks.dll`** under `GE-Proton10-34`, without mutating `/run/media/eon/ssd1/games/prbf2/`.

## Architecture

- **`bench/prbench.py`** — Orchestrator CLI (`build`, `run`, `record-demo`, `gen-cam`, `timedemo`, `compare`, `clean`).
  - Mirrors read-only retail PR:BF2 into `bench/runtime/` via symlinks (copying `PRBF2.exe`, `PRBF2_w32ded.exe`, `RendDX9.dll`, `rhooks.dll`, and `d3d9.dll` so Wine app-dir lookup resolves cleanly).
  - Stages optimization overlays into `bench/runtime/mods/pr_opti` when `--staging <dir>` is passed (zero-copy symlinks overriding only modified files).
  - Auto-extracts native 32-bit `d3dx9_24.dll`, `d3dx9_43.dll`, and `d3dcompiler_43.dll` from `~/.cache/winetricks/directx9/directx_Jun2010_redist.exe` via `cabextract` into `pfx/drive_c/windows/syswow64/` if missing or Wine stubs.
  - Seeds deterministic `Video.con` / `Profile.con` / `Global.con` in the dedicated Proton prefix (`/home/eon/.local/share/pr-bench/compatdata`).
- **`bench/hook/`** — 32-bit `d3d9.dll` COM proxy (`IDirect3D9`, `IDirect3DDevice9`, `IDirect3DSwapChain9`) + ImGui overlay:
  - Built with `bash bench/hook/build.sh` inside `localhost/prbench-mingw:latest` (`bench/hook/Containerfile`).
  - `build.sh` tracks `src/*.h` timestamps and rebuilds all `src/*.cpp` whenever any header changes (prevents `sizeof(Overlay)` ABI mismatch across translation units).
  - Tracks FPS, 1%/0.1% lows, frame time, CPU submit ms, async GPU timestamp ms, draw calls (backbuffer vs offscreen), triangles, tris/DC, shader switches, unique textures, texture binds, render-state changes, and created texture/geometry VRAM.
  - Exports `prbench_summary.json`, `prbench_frames.csv`, `prbench.log`, and clean BMP + JSON snapshots (captured before ImGui renders).
  - Live hotkeys: `F9` Record/Stop, `F10` Toggle HUD, `F11` Toggle Mouse Capture, `F12` Screenshot + JSON.
  - Auto-continues `"BF2 Error"` assertion dialogs and logs them to `prbench.log`.
  - Zero-overhead mode (`--no-overlay`, default for `timedemo`) skips ImGui rendering while still running metrics, screenshots, and auto-join.
- **`bench/demos/` & `bench/waypoints/`** — Recorded `.bf2demo` files, waypoint JSONs, and generated `.bf2cam` camera tracks.
- **`bench/results/<label>/`** — Per-run outputs (`prbench_summary.json`, `prbench_frames.csv`, `shot_*.bmp`, `snapshot_*.json`, `prbench.log`).

## Common Commands

```bash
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

# Run hands-free staged candidate timedemo with baseline diff
python3 bench/prbench.py timedemo \
  --demo bench/demos/fallujah_west_ins64.bf2demo \
  --cam bench/demos/fallujah_west.bf2cam \
  --staging staging \
  --baseline bench/results/ab_base/prbench_summary.json \
  --label ab_opti \
  --warmup-frames 20 --max-frames 300 --screenshot-frames 50,150,250

# Print A/B delta table (or add --json)
python3 bench/prbench.py compare \
  bench/results/ab_base/prbench_summary.json \
  bench/results/ab_opti/prbench_summary.json

# Interactive run with live ImGui HUD
python3 bench/prbench.py run --map fallujah_west --gamemode gpm_insurgency --max-players 64 --label live
```

## Verified OpenBF2 & Proton Invariants

1. **Never pass `+noSound 1` to `PRBF2.exe`:** Skipping `BF2Audio.dll` init skips PR's native `rhooks.dll` load and triggers a fatal HUD assert.
2. **Always run windowed (`+fullscreen 0`):** Avoids Wine/Wayland `xf86vm_free_modes` crashes.
3. **Never seed a stub `General.con` with `GeneralSettings.setAutoReady 1`:** Causes retail `PRBF2.exe` to exit with code `5` right after map load. (`GSDemo` already forces `getAutoReady() == true`.)
4. **Loading-screen auto-join requires `SendInput`:** OpenBF2's `LoadGameLogic` ignores `WM_MOUSEMOVE`/`WM_LBUTTONDOWN`/`WM_LBUTTONUP` and polls DirectInput `mouse->buttonDown(1)`. `overlay.cpp` waits for the post-load transition (`frameMs > 1000` stall or `utex <= 16 && fps > 900` after loading bar activity), then moves the cursor and holds `MOUSEEVENTF_LEFTDOWN` for ~120ms across frames on PR's bottom-right `"SQUAD ASSIGNMENT"` button (`0.90, 0.96`).
5. **`.bf2cam` binary layout (OpenBF2 `DemoSpectatorCamera.cpp`):** Zlib-compressed stream of **36-byte** little-endian records (`<Ii4f3f`: `uint32 tick`, `int32 mode` where `0 = Mode_FreeFlying`, `Quat(x,y,z,w)`, `Vec3(x,y,z)`). Always use `demo.syncCameraAndDemo 0` so playback anchors to the world tick at join, and compute Euler quaternions as `qz * qx * qy` for a level horizon (`right.y == 0` under OpenBF2's row-major `Quat::toMat`).
6. **Map default-faction layer for `record-demo`:** `init.con` can override factions per mode/layer via `include init_*.con` or `faction_init.con` (causing `Template id ... not found` mismatches on some layers). `detect_default_layer()` auto-picks a safe layer (e.g. `fallujah_west -> gpm_insurgency 64`, `fields_of_kassel -> gpm_skirmish 32`).
7. **Native DX9 shader compilers:** Retail `RendDX9.dll` needs native `d3dx9_24.dll`, `d3dx9_43.dll`, and `d3dcompiler_43.dll` (`WINEDLLOVERRIDES="d3d9=n,b;d3dx9_24=n,b;d3dx9_43=n,b;d3dcompiler_43=n,b"`). First launch populates the ~23 MB shader cache in `pfx/drive_c/users/steamuser/Documents/ProjectReality/mods/bf2/cache/`.
8. **Timedemo pacing & outputs:** `demo.timedemo 1` runs unlocked (full hardware throughput), so a 10s camera path completes in ~1–2s wall time. BF2's native `timedemo_report.txt` is not emitted on camera-EOF exit in PR, so `prbench_summary.json` and `prbench_frames.csv` are the primary outputs.
9. **Process cleanup:** If aborting a run manually, kill leftover Wine children with:
   ```bash
   WINEPREFIX=/home/eon/.local/share/pr-bench/compatdata/pfx \
     /home/eon/.local/share/Steam/compatibilitytools.d/GE-Proton10-34/files/bin/wineserver -k
   ```

## Verified Baseline Reference (`fallujah_west`, 1280×720 high, windowed)

Measured across 277 matched frames (`ab_base` vs scratch `ab_opti` staging `MaximumLevelViewDistance 500 -> 350`):

| Metric | `ab_base` | `ab_opti` | Delta |
| :--- | ---: | ---: | ---: |
| Avg FPS | 161.6 | 223.0 | +38.0% |
| 1% / 0.1% Low FPS | 102.4 / 87.0 | 109.2 / 104.6 | +6.6% / +20.2% |
| Avg Frame / CPU / GPU ms | 6.19 / 4.43 / 2.69 | 4.48 / 3.15 / 1.79 | -27.5% / -28.9% / -33.4% |
| Avg / Max Draw Calls | 1,934 / 2,453 | 1,111 / 1,401 | -42.5% / -42.9% |
| Avg Triangles (Tris/DC) | 436.0K (227.8) | 322.2K (300.1) | -26.1% (+31.8%) |
| Unique Tex / Shader Switches | 221 / 181 | 201 / 173 | -9.1% / -4.5% |
| Created VRAM (Tex / Geom) | 855.9 / 266.4 MB | 855.9 / 266.4 MB | 0.0% |

---

## Per-Subsystem CPU Profiler & Runtime Optimization A/B Flags

- **`--cpu-profile`** (`PRBENCH_CPU_PROFILE=1`): Installs 42 lightweight x86 call/vtable timing hooks across `PRBF2.exe` and `RendDX9.dll` (deferred until after timedemo fast-forward) with `< 0.1%` overhead. Emits category rollups and per-subsystem self/inclusive/max-spike timings into `prbench_summary.json` and `prbench.py compare`.
- **`--hotzone <json>`**: Drives a real multiplayer battle `.bf2demo` recording using a hotzone spec generated by `bench/analyze_demo.py` (fast-forwarding to the peak combat window with zero-render skip frames before recording).
- **`--opt-dll <path>`** (`PRBENCH_OPT_DLL`): Stages a 32-bit runtime optimization DLL (e.g. `runtime/build/pr_opti.dll`) into `bench/runtime/` and instructs `d3d9.dll` to load it cleanly for A/B benchmarking under identical measurement hooks.
- **`--memory-dll <path>`**: Stages a drop-in replacement `Memory.dll` (e.g. `runtime/build/Memory.dll`) into `bench/runtime/` for non-destructive A/B testing without modifying retail files.
- **`--opt-flags <str>`** (`PR_OPTI_FLAGS`): Passes feature toggle flags (e.g. `cull=1,mt_cull=1`) to `pr_opti.dll` so individual runtime passes can be A/B tested from one build.
