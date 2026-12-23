# PR QoL Runtime DLL Plan (`pr_qol.dll`)

Client-side 32-bit Windows quality-of-life & retail bugfix DLL for **Project Reality: BF2** (`PRBF2.exe` + `RendDX9.dll`), shipped as a standalone sibling DLL alongside `pr_opti.dll` and auto-loaded by `runtime/loader/d3d9.dll`.

Every target RVA, patch boundary, and coexistence constraint below was verified directly against retail `PRBF2.exe` (`v1.9.0.1`), `RendDX9.dll`, `rhooks.dll` (build `2026-03-09`), and `/home/eon/Projects/OpenBF2`.

---

## 1. Architecture & Packaging

- **Separate DLL (`pr_qol.dll`), shared loader (`d3d9.dll`):**
  - `pr_opti.dll` stays **strictly zero-behavior-change performance optimization** (pure A/B benchmarkable via `bench/prbench.py`).
  - `pr_qol.dll` owns user-facing QoL improvements and verified retail client bugfixes, with zero dependency on `Memory.dll` or `pr_opti.dll`.
  - `runtime/loader/d3d9_loader.cpp` optionally loads sibling `pr_qol.dll` (if present and `PR_QOL_DISABLE != 1`) inside `Direct3DCreate9()` after `pr_opti.dll`, calling `PrQol_Init()` on attach and `PrQol_Shutdown()` on detach.
- **Directory layout:**
  - `runtime/pr_qol/` — `pr_qol.def`, `include/`, `src/dllmain.cpp`, `src/qol_config.{h,cpp}`, and modular per-feature `.h/.cpp` units.
  - Shared verified retail RVAs in `runtime/pr_opti/include/pr_offsets.h` (or promoted to `runtime/common/pr_offsets.h`).
  - Built into `runtime/build/pr_qol.dll` by `runtime/build.sh` (`i686-w64-mingw32-g++ -m32 -O2 -msse2 -mfpmath=sse`).
- **Configuration & Logging:**
  - `pr_qol.ini` next to `pr_qol.dll`, overlaid by optional `PR_QOL_FLAGS` environment variable.
  - Every hook/patch verifies exact expected retail prologue bytes before modifying code (safe stand-down on mismatched binaries) and logs install status + stats to `pr_qol.log`.

---

## 2. Binary Audit: `PRBF2.exe`, `RendDX9.dll`, and `rhooks.dll` Coexistence

Before installing any hook, `pr_qol.dll` respects what retail PR and `rhooks.dll` already patch or own:

| Area | Retail PR / `rhooks.dll` Status | `pr_qol.dll` Policy |
|---|---|---|
| **Axis Resolution (`PlayerAction::setAxis`)** | **Already patched in `PRBF2.exe`** (`0x005BC5F0` / `0x005BC890`: `ds:0x008E9474 = 2048.0f`, `ds:0x005BC88A = 1/2048.0f`) | Leave untouched; Raw Input feeds into this directly. |
| **Hardware OS Cursor & `ClipCursor`** | **Owned by `rhooks.dll`** (`hardwaremouse` / `HardwareMouseEnabled`, hooks `0x007AA307`, `0x007AA35B`, calls `ClipCursor`/`ShowCursor`/`SetCursor`) | Never fight `rhooks.dll` over `ClipCursor` or 2D menu cursor; Raw Input only supplies 3D `MouseDevice` deltas/buttons. |
| **Crouch Toggle & `InputManager` Hook** | **Owned by `rhooks.dll`** (`CrouchToggleSetting`, hooks `0x006A477A` + vtable `0x0091157C`) | Hook lower at `MouseDevice`/`KeyboardDevice`; do not hook `InputManager` without chaining. |
| **Packet-Loss HUD Telemetry** | **Owned by `rhooks.dll`** (`clientToServerLoss` / `serverToClientLoss`, hooks `0x004D4048`, `0x005AE805`, `0x005AE826`) | Do not touch those hook sites (`setConnectionType` at `0x004D3F00` is separate and untouched). |
| **`BF2Audio.dll` Obstruction** | **Owned by `rhooks.dll`** (hooks `BF2Audio.dll +0x15B6`, `+0x12A0F` for mandown/dead/tinnitus obstruction) | Never hook `BF2Audio.dll`; use process-level WASAPI `ISimpleAudioVolume` for focus-loss ducking. |
| **`NametagManager` 100-Player Patch** | **Owned by `rhooks.dll`** (`sub_1000C260` patches `RendDX9.dll +0xB1040`, `+0x12CB46`, `+0x12FE4D/56/81`) | Do not touch `NametagManager`. |
| **Spawn-Map LAA (>2 GB) Icon Fix** | **Half-patched in `PRBF2.exe`**: `Bf2MenuMapNode::paintMapIcon` (`0x007746F2`) is patched (`je`), **but `Bf2MiniMenuMapNode::paintMapIcon` (`0x007CF032`) is still `jle`!** | Patch only `0x007CF032` (`0f 8e -> 0f 84`). |
| **`HudChat::addPlayerMessage` Null Crash** | **Already patched in `PRBF2.exe`** (`0x0079F3F3`: `je 0x79f3da -> jmp 0x79feee`) | Skip (already fixed). |
| **PNG Screenshot Alpha Holes** | **Already patched in `RendDX9.dll`** (`0x1000518A`: `push 0x16` = `X8R8G8B8`) | Skip (already fixed). |
| **Borderless Fullscreen** | **Handled externally by `PRLauncher`** (`+fullscreen 0` + window style strip; `PRBF2.exe 0x0058E350` is still vanilla) | Do not interfere with launcher-managed borderless; optional fallback only if explicitly enabled. |

---

## 3. Phased Implementation Plan

### Phase 0 — Scaffolding & Shared Loader Support
- Add optional sibling `pr_qol.dll` loading (`PrQol_Init` / `PrQol_Shutdown`, `PR_QOL_DISABLE=1`, `PR_QOL_DLL` override) to `runtime/loader/d3d9_loader.cpp`.
- Create `runtime/pr_qol/` skeleton (`pr_qol.def`, `qol_config.{h,cpp}`, `dllmain.cpp`, shared prologue-verified patch helper) and add `pr_qol.dll` build target to `runtime/build.sh`.
- Add verified QoL RVAs (`PRBF2.exe` + `RendDX9.dll`) to `runtime/pr_opti/include/pr_offsets.h`.

### Phase 1 — Input Modernization (`raw_input`, `kbd_overflow_fix`)
- **3D Mouse Raw Input (`raw_input = 1`, default ON):**
  - Root cause verified in `PRBF2.exe`: `MouseDevice::init` (`0x006D7FFC`) sets `DIPROP_BUFFERSIZE = 0x80` (128). `MouseDevice::update` (`0x006D8570`, overflow wipe at `0x006D8653–0x006D8685`) clears `m_samples`, `m_peakSamples`, axes, **and `m_buttons`** on `DI_BUFFEROVERFLOW` (frequent on 1000–8000 Hz mice) and quantizes timestamps via `GetTickCount()` (~15.6 ms).
  - Subclass the BF2 main window `WndProc` (chained cleanly to `Window::wndProc` at `0x0058DF40`) once the `HWND` is created; register `RID_MOUSE` (`RIDEV_INPUTSINK` or foreground-active).
  - Drain queued packets with `GetRawInputBuffer` (avoiding per-event message-queue overhead at 4k–8k Hz), accumulating integer `lLastX`/`lLastY`/`usButtonData` (wheel) and exact button transitions stamped with `QueryPerformanceCounter`.
  - Hook `MouseDevice::update` (`0x006D8570`) and `MouseDevice::peakXYAxis` (`0x006D8200`) to feed coalesced raw deltas and accurate `m_buttonLatency` (`buttonPressedSampleLatency` -> `inputSampleLatency`) while active in 3D view.
  - Preserve `ControlMap` sensitivity, axis scaling, mouse inversion, `PlayerAction` `2048.0f` quantization, and `RotationalBundle` turret turn-rate caps 100% identically to retail.
  - Yield cleanly when `BF2HudManager` pointer / menu / console is active so `rhooks.dll`'s `HardwareMouseEnabled` 2D cursor behaves identically.
- **Keyboard DirectInput Overflow Fix (`kbd_overflow_fix = 1`, default ON):**
  - Root cause verified in `PRBF2.exe`: `KeyboardDevice::init` (`0x006AE17C`) hardcodes `DIPROP_BUFFERSIZE = 0x64` (100), and `KeyboardDevice::update` (`0x006AE5F0`) wipes `m_keys` on `DI_BUFFEROVERFLOW`.
  - Patch buffer size to `0x400` (1024) and drain in a loop on `DI_BUFFEROVERFLOW` instead of zeroing active key states.

### Phase 2 — Network Compensation Clobber Fix (`net_interp`)
- Root cause verified in `PRBF2.exe`:
  - `g_connectionTypes[6][6]` (`0x008A9498`) hardcodes `interpMs = 200, extrapMs = 200` for all 6 tiers.
  - `GameClient::setConnectionType` (`0x004D3F00–0x004D3F76`) unconditionally overwrites `NetworkManager::m_interpolationTime` (`[ds:0xA0398C]+0x50`) and `m_extrapolationTime` (`+0x54`) with `200`, clobbering `Usersettings.con`'s `GSInterpolationTime 100`.
- Hook `GameClient::setConnectionType` (`0x004D3F00`):
  - `force_lan_rate = 1` (default ON): promote connection type to Tier `5` (T1/LAN: `30 Hz` client send, `20 Hz` server update, `640 B` server packet cap).
  - `interp_ms = 100` (configurable, clamped `[50, 200]`; `0` = keep `Usersettings.con` `GSInterpolationTime` without clobbering).
  - `extrap_ms = 200` (configurable, clamped `[50, 1200]`).
- **Fairness invariant:** Never decouple visual interpolation from server-reported `m_playerInterpolationTime` (`ClientConnection::transmitMsgs` reads `NetworkManager::m_interpolationTime` directly, so both stay strictly matched).

### Phase 3 — Hybrid Frame Pacer (`frame_pacer`)
- Root cause verified in `PRBF2.exe`: `BF2Engine::mainLoop` (`0x0040CBD0–0x0040CBE6`) executes a 100% CPU busy-wait spin loop whenever `lockFPS > 0`, and sleeps a flat `100 ms` when unfocused.
- Hook the `lockFPS` wait region in `BF2Engine::mainLoop`:
  - Hybrid Waitable Timer (`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`, falling back to `timeBeginPeriod(1)` + `Sleep`) up to `~0.5 ms` before target deadline, then short QPC spin for sub-millisecond frame pacing.
  - Configurable caps: `fps_cap_game` (`0` = use engine `lockFPS`), `fps_cap_menu` (default `60`), `fps_cap_unfocused` (default `30`).

### Phase 4 — Verified Retail PR Bugfix Pack (`bugfixes`, individually toggleable)
1. **Minimap LAA (>2 GB) Icon Fix (`fix_minimap_laa = 1`):** `PRBF2.exe 0x007CF032` (`0f 8e -> 0f 84`), finishing PR's half-applied patch on `Bf2MiniMenuMapNode::paintMapIcon`.
2. **4 GB+ RAM Audio Wrap Fix (`fix_audio_ram = 1`):** Hook `PRBF2.exe 0x004B0B80` to use `GlobalMemoryStatusEx` with 64-bit arithmetic instead of overflowing 32-bit `GlobalMemoryStatus`.
3. **Monitor/Hz Change Startup Crash Fallback (`fix_video_fallback = 1`):** Hook `RendDX9.dll 0x1000FAC2` (`VideoOptions::setDynamicOption`) to select closest supported resolution/refresh rate instead of triggering fatal `int 3` `"Unknown DynamicOption value"`.
4. **3D Water 25–30s Animation Snap (`fix_water_snap = 1`):** Hook `RendDX9.dll 0x100DC1AC` (`Terrain::updateWaterConstants`) to advance continuous double-precision cycle time modulo 1000 instead of wrapping `frac(GlobalTime / waterAnimSpeed)`.
5. **256-Cell Water Buffer Guard (`fix_water_ring_guard = 1`):** Guard `RendDX9.dll 0x100DCCA1` (`Terrain::drawWaterCell`) when cursor `[esi+0x730] >= 256` to prevent heap overwrite at wide views.
6. **`GroundEffectBundle` Hit-Material Fix (`fix_ground_fx_mat = 1`):** Hook `PRBF2.exe 0x00646D18` to pass actual raycast hit material instead of hardcoded `0`.
7. **Security & Spawn Hardening (`fix_logo_url = 1`, `fix_first_spawn_kit = 1`):** Reject `..`/`\`/control chars in `ServerLogoManager::parseUrl` (`PRBF2.exe 0x004C3550`), and transmit shown kit on first spawn in `BF2HudManager::setDone` (`PRBF2.exe 0x0074F180`).

### Phase 5 — Alt-Tab & Control Ergonomics (Opt-In)
- **Load-Complete Taskbar Flash (`flash_on_load = 1`):** Detect post-load transition when `GetForegroundWindow() != gameHwnd` and call `FlashWindowEx(FLASHW_ALL | FLASHW_TIMERNOFG)`.
- **WASAPI Focus-Loss Audio Ducking (`unfocused_volume = 1.0`, e.g. `0.2` to enable):** Adjust `PRBF2.exe`'s own WASAPI `ISimpleAudioVolume` on `WM_ACTIVATEAPP`—zero `BF2Audio.dll` conflict and leaves PRMumble at full volume.
- **Ultrawide Hor+ FOV (`ultrawide_fov = 0`, opt-in):** Hook `RendDX9.dll 0x101C2B80` (`RenderView::setAdjustedFov`) to raise the 16:9 cap to 21:9/32:9 while preserving vertical FOV (paired automatically with the 256-cell water buffer guard).
- **Optics Zoom Sensitivity Scaling (`zoom_sens_scale = 0`, opt-in):** Scale mouse deltas using `RenderView::getZoom()` for consistent focal-length / monitor-distance feel across optics while respecting vehicle turret rotation caps.

---

## 4. Proposed `pr_qol.ini` Schema

```ini
[pr_qol]
enabled = 1
log = 1

; Phase 1: Input
raw_input = 1
kbd_overflow_fix = 1

; Phase 2: Network compensation
net_interp_fix = 1
force_lan_rate = 1
interp_ms = 100
extrap_ms = 200

; Phase 3: Frame pacer
frame_pacer = 1
fps_cap_game = 0
fps_cap_menu = 60
fps_cap_unfocused = 30

; Phase 4: Retail PR bugfixes
fix_minimap_laa = 1
fix_audio_ram = 1
fix_video_fallback = 1
fix_water_snap = 1
fix_water_ring_guard = 1
fix_ground_fx_mat = 1
fix_logo_url = 1
fix_first_spawn_kit = 1

; Phase 5: Alt-tab & opt-in ergonomics
flash_on_load = 1
unfocused_volume = 1.0
ultrawide_fov = 0
zoom_sens_scale = 0
```

---

## 5. Verification Checklist

1. **Build hygiene:** `bash runtime/build.sh` compiles `d3d9.dll`, `pr_opti.dll`, `pr_qol.dll`, and `Memory.dll` cleanly with verified PE exports and no unexpected DLL dependencies.
2. **Prologue & coexistence check:** Boot retail `PRBF2.exe` under Proton with `pr_opti.dll` + `pr_qol.dll` + `rhooks.dll` active; verify `pr_qol.log` reports every prologue verified and zero hook failures.
3. **Input check:** Verify 3D camera aiming, rapid flicks, sustained LMB/RMB (ADS + fire), `Esc` menu / spawn map / scoreboard 2D cursor (`rhooks` `hardwaremouse`), and crouch toggle (`rhooks` `CrouchToggle`).
4. **Net & pacing check:** Verify `NetworkManager::m_interpolationTime` retains configured `interp_ms` after `setConnectionType`, CPU usage drops in menus/capped scenes, and timedemo benchmark via `bench/prbench.py` shows zero regression.
