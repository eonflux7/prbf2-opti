# PR QoL Runtime DLL (`pr_qol.dll` v0.4.1)

Client-side 32-bit Windows quality-of-life & verified retail bugfix DLL for **Project Reality: BF2 v1.9.0.1** (`PRBF2.exe` + `RendDX9.dll`), shipped as a standalone sibling DLL alongside `pr_opti.dll` and auto-loaded by `runtime/loader/d3d9.dll`.

Every target RVA, patch boundary, and coexistence constraint below was verified directly against retail `PRBF2.exe` (`v1.9.0.1`), `RendDX9.dll`, `BF2OpenAL.dll`, `rhooks.dll`, and OpenBF2 reference source. Deep forensic audits live in [audio_graphics_qol.md](../research/audio_graphics_qol.md), [input_network_latency_qol.md](../research/input_network_latency_qol.md), and [mouse_sensitivity_and_optics.md](../research/mouse_sensitivity_and_optics.md).

---

## 1. Architecture & Coexistence Policy

- **Standalone & zero-dependency:** `pr_qol.dll` has zero dependency on `pr_opti.dll` or `Memory.dll` and can be installed, versioned, and toggled independently via PR Opti Manager (`manager/`). Running the full QoL + OpenAL Soft 1.25.2 stack alongside `pr_opti.dll` adds negligible overhead (`~0.01 ms` / `0.2 FPS`, inside run-to-run noise on Omaha Beach 100p battle timedemos).
- **Safe prologue verification:** Every inline hook and byte patch verifies exact retail prologue bytes before modifying code (standing down cleanly on mismatched binaries) and logs full status + exit-time atomic `*_stats:` summaries to `pr_qol.log` (safely flushed during `DLL_PROCESS_DETACH` / `ExitProcess` without joining worker threads or touching COM).
- **Configuration:** `pr_qol.ini` next to `pr_qol.dll` (canonical defaults in [`runtime/pr_qol/pr_qol.ini`](../../runtime/pr_qol/pr_qol.ini)), overlaid by optional `PR_QOL_FLAGS` env var. Set `PR_QOL_DISABLE=1` to bypass loading.

### `PRBF2.exe` & `rhooks.dll` Coexistence Matrix

| Area | Retail PR / `rhooks.dll` Status | `pr_qol.dll` Policy |
|---|---|---|
| **Axis Resolution (`PlayerAction::setAxis`)** | Already patched in `PRBF2.exe` (`2048.0f`) | Leave untouched; Raw Input feeds into this directly. |
| **Hardware OS Cursor & `ClipCursor`** | Owned by `rhooks.dll` (`HardwareMouseEnabled`) | Never fight `rhooks.dll` over `ClipCursor` or 2D menu cursor; Raw Input only supplies 3D `MouseDevice` deltas/buttons. |
| **Crouch Toggle & `InputManager` Hook** | Owned by `rhooks.dll` (`CrouchToggleSetting`) | Hook lower at `MouseDevice`/`KeyboardDevice`; never conflict with `InputManager`. |
| **Packet-Loss HUD Telemetry** | Owned by `rhooks.dll` (`0x004D4048`, `0x005AE805/26`) | Untouched (`setConnectionType` at `0x004D3F00` is separate). |
| **`BF2Audio.dll` Obstruction** | Owned by `rhooks.dll` | Never hook `BF2Audio.dll`; use process-level WASAPI `ISimpleAudioVolume` for ducking/earplugs and standard OpenAL `ALC_SOFT_*` APIs for HRTF/limiter. |
| **`NametagManager` 100-Player Patch** | Owned by `rhooks.dll` | Untouched. |
| **Spawn-Map LAA (>2 GB) Icon Fix** | Half-patched: `Bf2MenuMapNode` patched (`je`), **`Bf2MiniMenuMapNode` (`0x007CF032`) still `jle`** | Patch only `0x007CF032` (`0f 8e → 0f 84`). |
| **`HudChat::addPlayerMessage` & PNG Alpha** | Already patched in retail PR | Skipped. |
| **Borderless Fullscreen** | Managed externally by `PRLauncher` | Never interfere with launcher window management. |

---

## 2. Subsystems (`runtime/pr_qol/src/`)

### 2.1 Input & Aiming (`input_qol.cpp`, `window_hook.cpp`)

Retail Refractor 2 polls 3D aiming and keyboard events through legacy DirectInput 8 ring buffers (128 mouse events / 100 keyboard events) stamped with 15.6 ms `GetTickCount` and feeds 30 Hz sim ticks through a mismatched `0.001f` deadzone and truncating `1/2048` axis quantization.

- **3D Mouse Raw Input (`raw_input = 1`):** Replaces DirectInput mouse buffering (`DI_BUFFEROVERFLOW` wipes axes/buttons on 1000–8000 Hz mice) with `WM_INPUT` (fast-pathed directly through `DefWindowProcA` without traversing PRBF2's full `WndProc`) and batched `GetRawInputBuffer` drains (WOW64-safe 24-byte header detection + automatic `PeekMessageA` cap-2048 fallback for Wine). Pure-motion events coalesce within `<= 0.5 ms` and compact in-place under overflow so button transitions (`buttonDownMask`/`buttonUpMask`) are never silently dropped, absolute-mode packets preserve click/wheel events, and fractional high-res scroll wheels accumulate exact `WHEEL_DELTA (120)` steps. Automatically reclaims Raw Input after `DirectInput8` init and Alt-Tab focus restoration (with exponential backoff), tracks `WM_ACTIVATEAPP` / `WM_ACTIVATE` / `WM_SETFOCUS` / `WM_KILLFOCUS` consistently, clears stuck button/axis state on focus loss and `m_active 0 → 1` transitions, swallows borderless `SC_KEYMENU` Alt-key modal menu stalls, drains pending input right after `frame_pacer` sleep and right before `peakXYAxis`, matches retail `peakXYAxis` sequence filtering, and yields cleanly to `rhooks.dll`'s 2D cursor in menus and spawn maps.
- **Keyboard DirectInput Overflow Fix (`kbd_overflow_fix = 1`):** Raises `KeyboardDevice` buffer size (`0x64 → 0x400`), drains in a loop (continuing on full 256-event batches), and recovers cleanly on both `DIERR_INPUTLOST` and `DIERR_NOTACQUIRED` instead of wiping held keys on `DI_BUFFEROVERFLOW`.
- **Look Deadzone Fix (`fix_look_deadzone = 1`):** Removes the `0.001f` sim-tick deadzone mismatch in `Soldier::handlePlayerInput` (`0x005AE242` / `0x005AE25B`), which otherwise caused visual micro-drift and 33 ms snap-back for low-sens / high-DPI players.
- **Axis Quantization Residual Carry-Over (`fix_axis_quantization = 1`):** Hooks local 30 Hz `PlayerAction::set` (`0x005C0361`) to apply round-to-nearest + delta-sigma residual carry-over (`1/2048` step, cleared cleanly on saturation) on `PIMouseLookX/Y`, eliminating 20%–100% slow micro-tracking loss and render-vs-sim snap-back on high-DPI / high-zoom optics while keeping local prediction and server packets bit-identical.
- **Sub-33ms Dropped Click/Tap Fix (`fix_dropped_taps = 1`):** Latches rapid `0 → 1 → 0` mouse clicks (when `raw_input = 1`) and key taps (with wrap-safe 49.7-day `DWORD` timestamp math) occurring inside a single 30 Hz sim tick for exactly 1 standard tick so semi-auto fire, reloads, jumps, and weapon switches are never silently swallowed.
- **Joystick Disconnect Freeze Fix (`fix_joystick_freeze = 1`):** Patches `GameControllerDevice::update` (`0x006D6DEF`: `74 F0 → 90 90`) to eliminate the unbounded `while (Acquire() == DIERR_INPUTLOST)` hard-freeze when a USB joystick/HOTAS disconnects or loses focus.
- **Opt-In USA / Focal-Length Optic & ADS Sensitivity Scaling (`zoom_sens_scale = 0`, `zoom_sens_coeff = 0.00`, `ads_sens_scale = 1.00`):** Hooked strictly at the 2 soldier mouse-look call sites (zero crouch-speed or vehicle-turret impact) and clamped `<= retail` ceiling so deployed LMGs/heavy weapons can never turn faster than retail.

---

### 2.2 Network & Remote Interpolation (`net_qol.cpp`)

Retail `GameClient::setConnectionType` clobbers `GSInterpolationTime` back to `200 ms`, leaves Windows UDP buffers at small defaults, and suffers from 360° yaw wrap seams and an off-by-one turret extrapolation bug.

- **`setConnectionType` Clobber Fix (`net_interp_fix = 1`, `force_lan_rate = 1`, `interp_ms = 100`, `extrap_ms = 200`):** Hooks `GameClient::setConnectionType` (`0x004D3F00`) to prevent unconditional overwrites of `GSInterpolationTime` (`interp_ms = 0` and `extrap_ms = 0` preserve retail/configured values), promotes connection tier to T1/LAN (`30 Hz` client send, `20 Hz` server update, `640 B` packet cap), and strictly preserves multiplayer fairness by keeping client visual interpolation and server-reported `m_playerInterpolationTime` locked together via live `NetworkManager + 0x50`.
- **UDP Socket Buffer Tuning (`net_socket_tuning = 1`):** Hooks `UDPSocket::create` (`0x006AD0C0`) to configure `SO_RCVBUF = 512 KB`, `SO_SNDBUF = 256 KB`, `SIO_UDP_CONNRESET = FALSE`, and `SIO_UDP_NETRESET = FALSE` (`0x9800000F`, preventing `WSAENETRESET` receive-loop aborts), verifying and logging effective buffer sizes via `getsockopt()` (exposing Linux/Wine `net.core.rmem_max` clamping).
- **Opt-In Windows qWave QoS + Wine/Linux `IP_TOS` Fallback (`net_qos_priority = 0`):** Hooks `UDPSocket::connect` (`0x006AD5C0`) to dynamically load `qwave.dll`, attach a `QOSTrafficTypeAudioVideo` (`WMM AC_VI` / DSCP) flow with `DestAddr = nullptr` and tracked flow cleanup (`QOSRemoveSocketFromFlow`), and fall back to `setsockopt(IPPROTO_IP, IP_TOS, 0x88)` (`DSCP AF41`) on Wine/Proton or systems where qWave is unavailable.
- **Remote Soldier Rotation Smoothing (`fix_remote_soldier_interp = 1`):** Hooks `SoldierNetworkable::setPredictedState` (`0x0062CF90`) so remote soldiers interpolate along the shortest arc across the 360° yaw wrap seam (using O(1) finite-guarded `std::remainderf` normalized to `[-180, 180]`), smooth look angles instead of snapping at 20 Hz, and skip redundant transform rebuilds when `fraction ≈ 1.0` or poses are unchanged.
- **Remote Turret Interpolation & Extrapolation Fix (`fix_remote_turret_interp = 1`):** Detours `RotationalBundleNetworkable::predict` (`0x00631C80`) to fix retail's off-by-one `(m_tail + m_count - 1) & 3 == m_head` extrapolation bug (using actual previous sample `(m_head + 3) & 3` with damped extrapolation and direction-reversal protection), add O(1) finite-guarded shortest-arc 360° wrapping on both interpolation and extrapolation of `rotation`, clamp `predictTime < oldest` to the ring tail, and remove retail's bogus 360° wrap on angular velocity `speed`.

---

### 2.3 Frame Pacing & Display Latency (`frame_pacer.cpp`)

Retail `BF2Engine::mainLoop` busy-spins at 100% CPU when capping FPS, spins at 100% CPU waiting on D3D9 GPU fences, and narrows frame-interpolator timestamps to `float32` too early.

- **Hybrid High-Resolution Frame Pacer & Adaptive Modes (`frame_pacer = 1`, `pacer_mode = 0`, `fps_cap_game = 0`, `fps_cap_menu = 0`, `fps_cap_unfocused = 0`):** Replaces `lockFPS`'s 100% CPU busy-wait loop with `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION` (`TIMER_MODIFY_STATE | SYNCHRONIZE`, dynamic wait timeout for low unfocused caps, and an adaptive `[0.5, 2.5] ms` oversleep EMA margin) + a short QPC finish spin, supporting independent opt-in caps for gameplay, menus, and unfocused windows. Optional `pacer_mode = 1` (`reflex`) trims GPU-bound render-queue bloat when running default `render_ahead_limit = 0`, and `pacer_mode = 2` (`latent_vsync`) aligns frame wake deadlines to `DwmGetCompositionTimingInfo` VBlank minus measured work time (falling back seamlessly to `fixed` on Wine). Respects `Demo::shouldLockFps()` (`0x00444E70`) so timedemo benchmarks are never over-paced.
- **OS Scheduler & Timer Hygiene:** Dynamically opts out of Win11 `ProcessPowerThrottling` (`EXECUTION_SPEED | IGNORE_TIMER_RESOLUTION`), keeps `timeBeginPeriod(1)` active while focused (even when hi-res waitable timers succeed, tightening `select()` / `Sleep()` / audio waits), and softly steers the main thread toward P-cores via `GetSystemCpuSetInformation` + `SetThreadSelectedCpuSets` on hybrid Intel CPUs.
- **Polite GPU Fence Wait & Opt-In 0-Queue Sync (`render_ahead_limit = 0`):** Replaces `RendDX9.dll`'s 100% CPU `queryWaitDone` spin loop with single-`D3DGETDATA_FLUSH` polling, a calibrated ~50 µs `_mm_pause()` spin, progressive `SwitchToThread()` → `Sleep(1)` yields, and a 2.0 s TDR safety escape. Default `0` keeps retail pipelining (`2`, zero FPS loss); setting `1` enables strict 0-queue GPU sync for minimum input-to-photon latency. For Windows borderless windowed mode (where Win11 windowed optimizations cover DX10/11 only), chaining DXVK via `d3d9_chain.dll` with `d3d9.maxFrameLatency = 1` and `dxvk.latencySleep = True` removes legacy Blt-model DWM latency (the same `dxvk.conf` flags also tighten latency on Linux Wine/Proton).
- **Long-Session Interpolation Precision (`fix_interp_time_precision = 1`):** Hooks `BF2FrameInterpolator::interpolate` (`0x0045C190`) to compute `exactTime - prevTickTime` in 64-bit `double` before narrowing to `float32`, eliminating progressive micro-stutter after 2–5+ hour sessions.

---

### 2.4 Graphics Clarity & Large-Map Precision (`graphics_qol.cpp`, `precision_qol.cpp`, `bugfixes_qol.cpp`)

Retail `RendDX9.dll` clamps world textures to 2×–4× anisotropic filtering, breaks AMD/Intel ATOC detection, caps dynamic shadows at 1024 px with unstable trapezoidal frustum fitting, and computes `WorldViewProj` in `float32` (causing severe vertex/weapon jitter near 4km–8km map borders).

- **World 16× Anisotropic Filtering, `Device::Reset()` Sync & Mipmap LOD Bias (`anisotropy = 16`, `aniso_lod_bias = 0.00`):** Hooks `StateManager::samplerIssue` (`RendDX9.dll + 0x027B70`) and `StateManager::onResetDevice` (`RendDX9.dll + 0x026C20`) to lift retail's hardcoded 2× (terrain & static meshes) and 4× (roads & bundled meshes) anisotropy caps up to hardware-supported 16× AF, upgrade trilinear world samplers (`MINFILTER=LINEAR && MIPFILTER=LINEAR`, excluding `CLAMP+CLAMP` shadow samplers) to `ANISOTROPIC`, keep sampler states synchronized across `IDirect3DDevice9::Reset()`, and optionally apply negative `D3DSAMP_MIPMAPLODBIAS` (`[-1.0, 0.0]`, default `0.00`) strictly to promoted world AF samplers without touching 2D HUD, shadow-map, or post-process samplers.
- **MSAA Alpha-to-Coverage (`ATOC`) & AMD/Intel Vendor Fix (`msaa_atoc = 1`):** Fixes retail `EffectManager`'s broken `isNVIDIA()` vendor check (`RendDX9.dll + 0x023D29` & `+ 0x034158`) so AMD and Intel GPUs passing `CheckDeviceFormat('ATOC')` emit `#define Alpha2Mask AdaptiveTess_Y` instead of `PointSize`, and detours `StateManager::renderStateIssue` (`RendDX9.dll + 0x027A40`) to enable hardware ATOC under MSAA for opaque alpha-tested world cutouts (chain-link fences, concertina wire, camo nets, grates) while strictly excluding shadow passes, blended transparency (smoke/glass/water/decals), and 2D HUD/UI and preserving retail `PR_ALPHA_REF = 127` foliage/crop concealment density.
- **Dynamic Shadow Map Scaling & Texel-Grid Stabilization (`shadow_map_size = 2048`, `shadow_stabilize = 1`):** Detours `LightManager::createShadowResourcesBody` (`RendDX9.dll + 0x0F2AB0`) and lifts the hardcoded 2048 px clamp (`0x100F2AE9` / `0x100F2AF2`) up to 4096 px (clamped to `D3DCAPS9::MaxTextureWidth/Height`, scaling `shadowTileSize` proportionally to `size / 4` to preserve the 4×4 point/spot atlas layout and falling back cleanly to 1024 px on allocation failure). PR's `RDepth_GetShadowFactor` PCF shader already uses `fwidth(ShadowCoords.xy)`, so higher resolutions sharpen all dynamic shadows with zero shader edits. When `shadow_stabilize = 1`, replaces the directional TSM + moving-caster-crop call (`RendDX9.dll + 0x165666 → 0x101628A0`) with a 64-bit world-space texel-grid-snapped orthographic sun projection (fixed world light basis from `sunDir`, rotation-invariant bounding sphere of `cameraFrustum` quantized to 0.25 m steps, snapped to exact `2R / N` texel increments) while preserving retail linear light-space depth (`matrices[1]`/`matrices[4]`) and bias.
- **Large-Map 4km–8km Precision Fix (`fix_large_map_jitter = 1`, `precision_qol.cpp` + `pr_opti/enqueue_opt.cpp`):** Computes camera-relative `WorldViewProj` in 64-bit `double` (including inside `pr_opti.dll`'s parallel StaticMesh/SkinnedMesh enqueue workers and a fast-path value-match fallback for stack-copied `ViewProj` callers such as `RoadCompiledRenderer`), applies camera-relative `RaShader` BundledMesh matrices for 1P weapons, and captures unquantized 1P weapon object-space bones — eliminating vertex/weapon jitter and positional snapping at 4km–8km map edges.
- **Long-Session `GlobalTime` & Continuous 3D Water (`fix_global_time_precision = 1`, `fix_water_snap = 1`, `fix_water_ring_guard = 1`):** Hooks `raConstantsAddGlobalTime` (`RendDX9.dll + 0x039120`) to accumulate `GlobalTime` in 64-bit `double`, keep 3D water animation continuous (`RendDX9.dll + 0x0AC1AC`), reset shader-visible `float32 GlobalTime` cleanly on level entry so multi-hour sessions never judder foliage wind, clouds, flags, or UV animations, and guard `Terrain::drawWaterCell` (`RendDX9.dll + 0x0ACCC8`) against `>= 256`-cell heap overwrites at wide views.

---

### 2.5 Audio Fidelity & OpenAL Soft 1.25.2 (`audio_qol.cpp`, `runtime/openal/`)

Retail PR audio runs on an aging 2005 Creative `BF2OpenAL.dll` (no binaural HRTF, no hot-plug recovery, no peak limiter), caps Software Audio to 32 voices even on UltraHigh, only updates 3D listener orientation at 30 Hz, and injects massive Doppler velocity spikes on teleports.

- **Doppler Teleport & NaN Spike Guard (`fix_audio_doppler = 1`):** Hooks `BfSound::update` (`PRBF2.exe + 0x3DEAE0`) to zero/clamp impossible listener velocity spikes and NaNs during spawn/deathcam/UAV/seat teleports without touching `BF2Audio.dll` (100% compatible with `rhooks.dll` indoor/outdoor & tinnitus obstruction).
- **Render-Rate 3D Listener Orientation (`audio_render_listener = 1`):** Patches the main-camera `raConstantsSetCameraMatrix` call inside `Renderer::render` (`RendDX9.dll + 0x03022D → 0x10038C30`) to compute the exact relative rotation between the 120–240 Hz render camera and the last 30 Hz `BfSound::update` listener pose and commit it to OpenAL `AL_ORIENTATION` while keeping `AL_POSITION = (0,0,0)` (so 2D/UI/music sources stay centered at the origin). Resynchronizes atomically right after each `BfSound::update` and resets cleanly to identity during menus/pause/teleports (`> 25 m` or `> 250 ms` idle), eliminating 33.3 ms directional HRTF stair-stepping with zero `pr_opti` `overlap_opt` contention.
- **Voice Starvation Relief (`audio_max_voices = 128`):** Retail `AudioSettings` (`0x008A3550`) caps `Low/Medium/High/UltraHigh` to `16/32/32/128` voices and silently downgrades Software Audio from `UltraHigh` to `High` (32 voices). Detours `BfSound::open` (`PRBF2.exe + 0x3DE290`) and applies a safe boot-time `SoundEngine::setMaxVoices` lift when `BfSound::open` ran before `d3d9.dll` loaded, granting up to `127` simultaneous voices on OpenAL Soft (automatically clamped by `BF2Audio.dll` to `provider->getMaxVoices() - 1` on stock Creative).
- **Audio Device Hot-Plug Recovery (`audio_hotplug = 1`):** Registers a Windows `IMMNotificationClient` to re-apply WASAPI ducking/earplugs on default-device switches and automatically invoke `alcReopenDeviceSOFT` (preserving HRTF and limiter attributes) when OpenAL Soft is active.
- **OpenAL Soft HRTF, Peak Limiter & Telemetry (`audio_hrtf = 1`, `audio_hrtf_id = -1`, `audio_limiter = 1`):** Dynamically probes `BF2OpenAL.dll` / `OpenAL32.dll` / `soft_oal.dll` via `ALC_SOFT_HRTF` (+ optional `ALC_HRTF_ID_SOFT` for custom `.mhr` profiles) and `alcResetDeviceSOFT` (zero `BF2Audio.dll`/`BF2OpenAL.dll` hooks) to configure binaural 3D HRTF (`0 = auto/alsoft.ini`, `1 = on (headphones)`, `2 = off (speakers)`), `ALC_OUTPUT_LIMITER_SOFT`, and log parity telemetry (`resampler`, `dist_model`, `doppler`, `sos`, `sources`, `eff_voices`); degrades gracefully on stock Creative `BF2OpenAL.dll`.
- **Bundled OpenAL Soft 1.25.2 Build (`runtime/openal/build_openal.sh`):** Reproducibly cross-compiles 32-bit Windows `BF2OpenAL.dll` (`ALSOFT_EAX=ON`, `ALSOFT_EMBED_HRTF_DATA=ON`, static MinGW runtime with zero external DLL dependencies, installable/restorable via PR Opti Manager) with two LGPL-documented BF2/PR patches:
  1. `0001-eax-no-sends-for-multichannel-sources.patch` — keeps stereo menu music and ambient beds dry under EAX indoor reverb.
  2. `0002-bf2-stopped-looping-unqueue.patch` — works around retail `BF2Audio.dll`'s `OpenALSample::releaseBuffers` stopped-looping unqueue bug affecting horns, helicopter shutdowns, and minigun wind-downs.

---

### 2.6 Verified Retail PR Bugfixes (`bugfixes_qol.cpp`)

Targeted binary fixes for verified defects in unmodified retail `PRBF2.exe` / `RendDX9.dll`:

- **Minimap LAA (>2 GB) Icon Fix (`fix_minimap_laa = 1`):** Completes PR's LAA pointer-sign fix on `Bf2MiniMenuMapNode::paintMapIcon` (`0x007CF032`: `jle → je`).
- **4 GB+ RAM Audio Wrap Fix (`fix_audio_ram = 1`):** Hooks `0x004B0B80` to query 64-bit `GlobalMemoryStatusEx` instead of overflowing 32-bit `GlobalMemoryStatus`.
- **Monitor / Refresh-Rate Crash Fallback (`fix_video_fallback = 1`):** Selects the closest supported display mode instead of crashing (`int 3`) on monitor or refresh-rate changes (automatically skips if already patched in retail `RendDX9.dll`).
- **Ground Effect Hit-Material Fix (`fix_ground_fx_mat = 1`):** Passes actual raycast hit material instead of hardcoded `0` to `GroundEffectBundle` (`0x00646D18`).
- **Server Logo URL Hardening (`fix_logo_url = 1`):** Rejects path traversal and control characters in `ServerLogoManager::parseUrl` (`0x004C3550`).
- **First-Spawn Kit Transmission Fix (`fix_first_spawn_kit = 1`):** Ensures the shown kit is transmitted cleanly on first spawn (`0x0074F180`).

---

### 2.7 Window & Desktop Ergonomics (`ergonomics_qol.cpp`)

- **Taskbar Flash on Load Complete (`flash_on_load = 1`):** Flashes the Windows taskbar (`FlashWindowEx`) when map loading finishes while tabbed out.
- **WASAPI Audio Ducking & Opt-In Earplugs (`unfocused_volume = 1.0`, `loading_volume = 1.0`, `earplugs_key = 0`, `earplugs_volume = 0.25`):** Off-thread process-level WASAPI `ISimpleAudioVolume` controller with smooth ~150 ms fade ramps for Alt-Tab focus ducking, opt-in menu/loading-screen ducking, and an opt-in **Earplugs** toggle hotkey that attenuates loud vehicle/rotor noise in `PRBF2.exe` while leaving PRMumble voice comms untouched at 100%.
- **Opt-In Ultrawide Hor+ FOV (`ultrawide_fov = 0`):** Hooks `RenderView::setAdjustedFov` (`RendDX9.dll + 0x1C2B80`) to apply Hor+ FOV scaling beyond 16:9 (`21:9` / `32:9`), automatically paired with `fix_water_ring_guard`.

---

## 3. Complete `pr_qol.ini` Reference

See [`runtime/pr_qol/pr_qol.ini`](../../runtime/pr_qol/pr_qol.ini) for the shipped template with all **54 configurable keys** and default values.
