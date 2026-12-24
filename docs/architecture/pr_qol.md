# PR QoL Runtime DLL (`pr_qol.dll`)

Client-side 32-bit Windows quality-of-life & verified retail bugfix DLL for **Project Reality: BF2 v1.9.0.1** (`PRBF2.exe` + `RendDX9.dll`), shipped as a standalone sibling DLL alongside `pr_opti.dll` and auto-loaded by `runtime/loader/d3d9.dll`.

Every target RVA, patch boundary, and coexistence constraint below was verified directly against retail `PRBF2.exe` (`v1.9.0.1`), `RendDX9.dll`, `BF2OpenAL.dll`, `rhooks.dll`, and OpenBF2 reference source. Deep forensic audits live in [audio_graphics_qol.md](../research/audio_graphics_qol.md), [input_network_latency_qol.md](../research/input_network_latency_qol.md), and [mouse_sensitivity_and_optics.md](../research/mouse_sensitivity_and_optics.md).

---

## 1. Architecture & Coexistence Policy

- **Standalone & zero-dependency:** `pr_qol.dll` has zero dependency on `pr_opti.dll` or `Memory.dll` and can be installed, versioned, and toggled independently via PR Opti Manager (`manager/`).
- **Safe prologue verification:** Every inline hook and byte patch verifies exact retail prologue bytes before modifying code (standing down cleanly on mismatched binaries) and logs full status to `pr_qol.log`.
- **Configuration:** `pr_qol.ini` next to `pr_qol.dll` (canonical defaults in [`runtime/pr_qol/pr_qol.ini`](../../runtime/pr_qol/pr_qol.ini)), overlaid by optional `PR_QOL_FLAGS` env var. Set `PR_QOL_DISABLE=1` to bypass loading.

### `PRBF2.exe` & `rhooks.dll` Coexistence Matrix

| Area | Retail PR / `rhooks.dll` Status | `pr_qol.dll` Policy |
|---|---|---|
| **Axis Resolution (`PlayerAction::setAxis`)** | Already patched in `PRBF2.exe` (`2048.0f`) | Leave untouched; Raw Input feeds into this directly. |
| **Hardware OS Cursor & `ClipCursor`** | Owned by `rhooks.dll` (`HardwareMouseEnabled`) | Never fight `rhooks.dll` over `ClipCursor` or 2D menu cursor; Raw Input only supplies 3D `MouseDevice` deltas/buttons. |
| **Crouch Toggle & `InputManager` Hook** | Owned by `rhooks.dll` (`CrouchToggleSetting`) | Hook lower at `MouseDevice`/`KeyboardDevice`; never conflict with `InputManager`. |
| **Packet-Loss HUD Telemetry** | Owned by `rhooks.dll` (`0x004D4048`, `0x005AE805/26`) | Untouched (`setConnectionType` at `0x004D3F00` is separate). |
| **`BF2Audio.dll` Obstruction** | Owned by `rhooks.dll` | Never hook `BF2Audio.dll`; use process-level WASAPI `ISimpleAudioVolume` for focus-loss ducking. |
| **`NametagManager` 100-Player Patch** | Owned by `rhooks.dll` | Untouched. |
| **Spawn-Map LAA (>2 GB) Icon Fix** | Half-patched: `Bf2MenuMapNode` patched (`je`), **`Bf2MiniMenuMapNode` (`0x007CF032`) still `jle`** | Patch only `0x007CF032` (`0f 8e → 0f 84`). |
| **`HudChat::addPlayerMessage` & PNG Alpha** | Already patched in retail PR | Skipped. |
| **Borderless Fullscreen** | Managed externally by `PRLauncher` | Never interfere with launcher window management. |

---

## 2. Implemented Feature Modules (`runtime/pr_qol/src/`)

### Phase 1 — Input Modernization (`input_qol.cpp`, `window_hook.cpp`)
- **3D Mouse Raw Input (`raw_input = 1`):** Replaces DirectInput 128-event mouse buffering (`DI_BUFFEROVERFLOW` wipes axes/buttons on 1000–8000 Hz mice and quantizes timestamps via 15.6 ms `GetTickCount`) with single-syscall `WM_INPUT` stamped via `QueryPerformanceCounter`. Automatically reclaims Raw Input after `DirectInput8` init and Alt-Tab focus restoration, clears stuck button/axis state on focus loss, swallows borderless `SC_KEYMENU` Alt-key modal menu stalls, drains pending `WM_INPUT` right after `frame_pacer` sleep and right before `bf2Render->render`, matches retail `peakXYAxis` sequence filtering, and yields cleanly to `rhooks.dll`'s 2D cursor in menus/spawn map.
- **Keyboard DirectInput Overflow Fix (`kbd_overflow_fix = 1`):** Raises `KeyboardDevice` buffer size (`0x64 → 0x400`) and drains in a loop instead of wiping active keys on `DI_BUFFEROVERFLOW`.
- **Look Deadzone Fix (`fix_look_deadzone = 1`):** Removes the `0.001f` sim-tick deadzone mismatch in `Soldier::handlePlayerInput` (which caused visual micro-drift and 33 ms snap-back for low-sens / high-DPI players).
- **Axis Quantization Residual Carry-Over (`fix_axis_quantization = 1`):** Hooks local 30 Hz `PlayerAction::set` (`0x005C0361`) to apply round-to-nearest + delta-sigma residual carry-over (`1/2048` step) on `PIMouseLookX/Y`, eliminating 20%–100% slow micro-tracking loss and 33 ms render-vs-sim snap-back on high-DPI / low-sens / high-zoom optics while keeping local prediction and server packets bit-identical.
- **Sub-33ms Dropped Click/Tap Fix (`fix_dropped_taps = 1`):** Latches rapid `0 → 1 → 0` mouse clicks and key taps that occur within a single 30 Hz sim tick for exactly 1 standard tick so semi-auto fire, reloads, jumps, and weapon switches are never silently swallowed.
- **Joystick Disconnect Freeze Fix (`fix_joystick_freeze = 1`):** Patches `GameControllerDevice::update` (`0x006D6DEF`: `74 F0 → 90 90`) to eliminate the unbounded `while (Acquire() == DIERR_INPUTLOST)` hard-freeze when a USB joystick/HOTAS disconnects or loses focus.

### Phase 2 — Network Compensation, Socket Tuning & Remote Smoothing (`net_qol.cpp`)
- **`setConnectionType` Clobber Fix (`net_interp_fix = 1`, `force_lan_rate = 1`, `interp_ms = 100`, `extrap_ms = 200`):** Prevents `GameClient::setConnectionType` from unconditionally overwriting `GSInterpolationTime` with `200 ms`, promotes connection tier to T1/LAN (`30 Hz` client send, `20 Hz` server update, `640 B` packet cap), and strictly preserves fairness by keeping client visual interpolation and server-reported `m_playerInterpolationTime` locked together.
- **UDP Socket Buffer Tuning (`net_socket_tuning = 1`):** Hooks `UDPSocket::create` to set `SO_RCVBUF = 512 KB`, `SO_SNDBUF = 256 KB`, and `SIO_UDP_CONNRESET = FALSE`.
- **Opt-In Windows qWave QoS (`net_qos_priority = 0`):** Hooks `UDPSocket::connect` (`0x006AD5C0`) to dynamically load `qwave.dll` and attach a `QOSTrafficTypeAudioVideo` (`WMM AC_VI` / DSCP) flow to the game-server UDP socket on shared Wi-Fi/SQM links (degrades gracefully on Wine/Proton).
- **Remote Soldier Rotation Smoothing (`fix_remote_soldier_interp = 1`):** Fixes `SoldierNetworkable::predict` / `setPredictedState` so remote soldiers interpolate smoothly across the 360° yaw wrap seam and look angles instead of snapping at 20 Hz.
- **Remote Turret Interpolation & Extrapolation Fix (`fix_remote_turret_interp = 1`):** Detours `RotationalBundleNetworkable::predict` (`0x00631C80`) to fix retail's off-by-one `(m_tail + m_count - 1) & 3 == m_head` extrapolation bug (using actual previous sample `(m_head + 3) & 3` with gentle damping), add shortest-arc 360° wrapping on both interpolation and extrapolation of `rotation`, and remove retail's bogus 360° wrap on angular velocity `speed`.

### Phase 3 — Hybrid Frame Pacer, Display Latency & Long-Session Precision (`frame_pacer.cpp`)
- **Hybrid High-Resolution Frame Pacer (`frame_pacer = 1`, `fps_cap_game = 0`, `fps_cap_menu = 0`, `fps_cap_unfocused = 0`):** Replaces `BF2Engine::mainLoop`'s 100% CPU busy-wait `lockFPS` spin loop with a high-resolution waitable timer (`CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`) + short QPC finish spin, with optional opt-in caps for gameplay, menus, and unfocused windows.
- **Polite GPU Fence Wait & Opt-In 0-Queue Sync (`render_ahead_limit = 0`):** Always replaces `RendDX9.dll`'s 100% CPU `queryWaitDone` spin loop with `_mm_pause()` / `SwitchToThread()`. Default `0` keeps engine pipelining (`2`, zero FPS loss); setting `1` enables strict 0-queue GPU sync for minimum input-to-photon latency.
- **Long-Session Interpolation Precision (`fix_interp_time_precision = 1`):** Computes `exactTime - prevTickTime` in 64-bit `double` before narrowing to `float32` in `BF2FrameInterpolator::interpolate`, eliminating progressive micro-stutter after 2–5+ hour sessions.

### Phase 4 — Verified Retail PR Bugfixes, Graphics Clarity & Audio Fidelity (`bugfixes_qol.cpp`, `precision_qol.cpp`, `graphics_qol.cpp`, `audio_qol.cpp`)
- `fix_minimap_laa = 1`: Completes PR's LAA (`>2 GB`) pointer-sign fix on `Bf2MiniMenuMapNode::paintMapIcon`.
- `fix_audio_ram = 1`: Uses 64-bit `GlobalMemoryStatusEx` instead of overflowing 32-bit `GlobalMemoryStatus` on 4 GB+ systems.
- `fix_video_fallback = 1`: Selects the closest supported display mode instead of crashing (`int 3`) on monitor/refresh-rate changes.
- `fix_water_snap = 1` & `fix_global_time_precision = 1`: Hooks `raConstantsAddGlobalTime` (`RendDX9.dll + 0x039120`) to accumulate `GlobalTime` in 64-bit `double` for continuous 3D water animation and cleanly reset shader-visible `float32 GlobalTime` on level entry so multi-hour sessions never judder foliage wind, clouds, flags, or scrolling UV shaders.
- `fix_water_ring_guard = 1`: Guards `Terrain::drawWaterCell` against `>= 256`-cell heap overwrite at wide views.
- `fix_ground_fx_mat = 1`: Passes actual raycast hit material instead of hardcoded `0` to `GroundEffectBundle`.
- `fix_logo_url = 1` & `fix_first_spawn_kit = 1`: Rejects path traversal/control characters in `ServerLogoManager::parseUrl` and transmits shown kit on first spawn.
- **Large-Map 4km–8km Precision Fix (`fix_large_map_jitter = 1`, `precision_qol.cpp` + `pr_opti/enqueue_opt.cpp`):** Double-precision camera-relative `WorldViewProj` computation (including inside `pr_opti.dll`'s parallel StaticMesh and SkinnedMesh enqueue workers), camera-relative `RaShader` BundledMesh matrices for 1P weapons, and unquantized 1P weapon object-space bone capture — eliminating vertex/weapon jitter and positional snapping near 4km–8km map borders.
- **World 16× Anisotropic Filtering (`anisotropy = 16`, `graphics_qol.cpp`):** Hooks `StateManager::samplerIssue` (`RendDX9.dll + 0x027B70`) to lift retail `EffectManager`/`ShaderManager`'s hardcoded 2× (terrain & static meshes) and 4× (roads & bundled meshes) anisotropy caps up to hardware-supported 16× AF and upgrade trilinear world samplers (`MINFILTER=LINEAR && MIPFILTER=LINEAR`) to `ANISOTROPIC` without shader recompilation or affecting 2D HUD, shadow-map, or post-process samplers.
- **Dynamic Shadow Map Scaling & Texel-Grid Stabilization (`shadow_map_size = 2048`, `shadow_stabilize = 1`, `graphics_qol.cpp`):** Detours `LightManager::createShadowResourcesBody` (`RendDX9.dll + 0x0F2AB0`) and lifts the hardcoded 2048 px clamp (`0x100F2AE9` / `0x100F2AF2`) up to 4096 px (clamped to `D3DCAPS9::MaxTextureWidth/Height`, scaling `shadowTileSize` proportionally to `size / 4` to preserve the 4×4 point/spot atlas layout and falling back safely to 1024 px on allocation failure). PR's `RDepth_GetShadowFactor` PCF shader already uses `fwidth(ShadowCoords.xy)`, so higher resolutions sharpen all dynamic shadows with zero shader edits. When `shadow_stabilize = 1`, replaces the directional TSM + moving-caster-crop call (`RendDX9.dll + 0x165666 → 0x101628A0`) with a 64-bit world-space texel-grid-snapped orthographic sun projection (fixed world light basis from `sunDir`, rotation-invariant minimal bounding sphere of `cameraFrustum` quantized to 0.25 m steps, snapped to exact `2R / N` texel increments) while preserving retail linear light-space depth (`matrices[1]`/`matrices[4]`) and bias.
- **Audio Doppler Spike Guard, Render-Rate 3D Listener, Voice Starvation Relief, OpenAL Soft HRTF / Limiter & Hot-Plug Monitor (`fix_audio_doppler = 1`, `audio_hotplug = 1`, `audio_render_listener = 1`, `audio_max_voices = 128`, `audio_hrtf = 1`, `audio_hrtf_id = -1`, `audio_limiter = 1`, `audio_qol.cpp` + `runtime/openal/`):**
  - Hooks `BfSound::update` (`PRBF2.exe + 0x3DEAE0`) to zero/clamp impossible listener velocity spikes and NaNs during spawn/deathcam/UAV/seat teleports without touching `BF2Audio.dll` (100% compatible with `rhooks.dll` indoor/outdoor & tinnitus obstruction).
  - **Render-Rate 3D Listener Orientation (`audio_render_listener = 1`):** Patches the main-camera `raConstantsSetCameraMatrix` call inside `Renderer::render` (`RendDX9.dll + 0x03022D → 0x10038C30`) to compute the exact relative rotation between the 120–240 Hz render camera and the last 30 Hz `BfSound::update` listener pose and commit it to OpenAL `AL_ORIENTATION` while keeping `AL_POSITION = (0,0,0)` (so 2D/UI/music sources stay centered at the origin). Resynchronizes atomically right after each `BfSound::update` and resets cleanly to identity during menus/pause/teleports (`> 25 m` or `> 250 ms` idle), eliminating 33.3 ms directional HRTF stair-stepping with zero `pr_opti` `overlap_opt` contention.
  - **Voice Starvation Relief (`audio_max_voices = 128`):** Retail `AudioSettings` (`0x008A3550`) caps `Low/Medium/High/UltraHigh` to `16/32/32/128` voices and silently downgrades Software Audio from `UltraHigh` to `High` (32 voices). Detours `BfSound::open` (`PRBF2.exe + 0x3DE290`) and applies a safe boot-time `SoundEngine::setMaxVoices` lift when `BfSound::open` ran before `d3d9.dll` loaded, granting up to `127` simultaneous voices on OpenAL Soft (automatically clamped by `BF2Audio.dll` to `provider->getMaxVoices() - 1` on stock Creative).
  - Registers an `IMMNotificationClient` to re-apply WASAPI ducking/earplugs on default-device switches and automatically invoke `alcReopenDeviceSOFT` (preserving HRTF and limiter attributes) when OpenAL Soft is loaded.
  - Dynamically probes `BF2OpenAL.dll` / `OpenAL32.dll` / `soft_oal.dll` via `ALC_SOFT_HRTF` (+ optional `ALC_HRTF_ID_SOFT` for custom `.mhr` profiles) & `alcResetDeviceSOFT` (zero `BF2Audio.dll` or `BF2OpenAL.dll` hooks) to configure binaural 3D HRTF (`audio_hrtf`: `0 = auto/alsoft.ini`, `1 = on (headphones)`, `2 = off (speakers)`), `ALC_OUTPUT_LIMITER_SOFT` (`audio_limiter = 1`), and log OpenAL parity telemetry (`resampler`, `dist_model`, `doppler`, `sos`, `sources`, `eff_voices`); degrades cleanly on stock Creative `BF2OpenAL.dll`.
  - Paired with a reproducible 32-bit Windows **OpenAL Soft 1.25.2** build (`runtime/openal/build_openal.sh`, installable/restorable via PR Opti Manager) compiled with `ALSOFT_EAX=ON`, `ALSOFT_EMBED_HRTF_DATA=ON`, static MinGW runtime (zero external DLL dependencies), and two LGPL-documented BF2/PR compatibility patches (`0001-eax-no-sends-for-multichannel-sources.patch` keeping stereo menu music/ambient dry indoors, and `0002-bf2-stopped-looping-unqueue.patch` fixing retail `BF2Audio.dll`'s `OpenALSample::releaseBuffers` stopped-looping unqueue bug for horns, heli shutdowns, and minigun wind-downs).
  - **Exit Stats Flush (`dllmain.cpp`):** Flushes atomic `*_stats:` summaries safely to `pr_qol.log` during normal `ExitProcess` (`DLL_PROCESS_DETACH`, `lpvReserved != nullptr`) without joining worker threads or touching COM.

### Phase 5 — Alt-Tab & Opt-In Ergonomics (`ergonomics_qol.cpp`, `input_qol.cpp`)
- `flash_on_load = 1`: Flashes the Windows taskbar (`FlashWindowEx`) when map loading finishes while tabbed out.
- `unfocused_volume = 1.0`, `loading_volume = 1.0`, `earplugs_key = 0`, `earplugs_volume = 0.25`: Off-thread process-level WASAPI `ISimpleAudioVolume` controller with smooth ~150 ms fade ramps for Alt-Tab focus ducking, opt-in menu/loading-screen ducking, and an opt-in **Earplugs** toggle hotkey (attenuates loud vehicle/rotor noise while leaving PRMumble untouched at 100%).
- `ultrawide_fov = 0` *(opt-in)*: Hor+ FOV beyond 16:9 (`21:9` / `32:9`), paired automatically with `fix_water_ring_guard`.
- `zoom_sens_scale = 0`, `zoom_sens_coeff = 0.00`, `ads_sens_scale = 1.00` *(opt-in)*: Uniform Soldier Aiming / focal-length optic & ADS sensitivity scaling hooked strictly at the 2 mouse-look call sites (zero crouch-speed or vehicle-turret impact) and clamped `<= retail` ceiling so deployed LMGs/heavy weapons can never turn faster than retail.

---

## 3. Complete `pr_qol.ini` Reference

See [`runtime/pr_qol/pr_qol.ini`](../../runtime/pr_qol/pr_qol.ini) for the shipped template with all 46 configurable keys and default values.
