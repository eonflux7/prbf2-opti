# Audio & Graphics QoL Forensic Audit (`PRBF2.exe` v1.9.0.1 + `RendDX9.dll` + `BF2OpenAL.dll`)

Forensic audit of client-side audio and graphics defects, legacy 2005 hardware caps, and coexistence constraints across OpenBF2 reference source and retail **Project Reality: BF2 v1.9.0.1** (`PRBF2.exe`, `RendDX9.dll`, `BF2Audio.dll`, `BF2OpenAL.dll`, `mods/pr/bin/OpenAL32.dll`, and `rhooks.dll`).

Every RVA, instruction sequence, struct offset, and DLL export below was verified directly against the retail PR binaries before designing the `pr_qol.dll` / `pr_opti.dll` fixes.

---

## 1. Executive Summary of Verified Findings

| # | Area | Retail PR Defect / Legacy Cap | Verified Binary Site / Source | Implementation | Fairness / Coexistence |
|---|---|---|---|---|---|
| 1 | **Anisotropic Filtering Caps** | `EffectManager` and `ShaderManager` hard-clamp StaticMesh & Terrain to **2× AF** and BundledMesh & Road to **4× AF** even on High Texture Filtering; other world samplers stay `LINEAR` | `RendDX9.dll`: `0x10027B70` (`StateManager::samplerIssue`), `0x100242A0` (`ShaderManager`); OpenBF2 `EffectManager.cpp:558`, `ShaderManager.cpp:424` | `anisotropy = 16` (`graphics_qol.cpp`): intercepts `SamplerBlock::issue` (stateless forwarding immune to `Device::Reset()`), lifts `MAXANISOTROPY` up to hardware cap (16×), and upgrades tiled trilinear world samplers (`MIN=LINEAR && MIP=LINEAR && !(CLAMP+CLAMP)`) to `ANISOTROPIC` | Zero shader recompilation; excludes 2D HUD, `CLAMP+CLAMP` shadow maps (`SampleShadowMap`), LUTs, and post-process; 100% compatible with `pr_opti` `RaShader` |
| 2 | **Long-Session `GlobalTime`** | `raConstantsAddGlobalTime` accumulates `RaShaderConstants + 0x94` continuously in `float32` across map changes, causing stepped UV/wind/cloud/flag animations and degrading 3D water precision after 2–5+ hrs | `RendDX9.dll`: `0x10039120` (`raConstantsAddGlobalTime`, callers `0x100288B3`, `0x1002ABEC`, `0x1002C7E1`, `0x100307D9`); OpenBF2 `BF2Render.cpp:4801` | `fix_global_time_precision = 1` (`bugfixes_qol.cpp`): accumulates `double` total clock for `fix_water_snap` and resets shader-visible `float32 GlobalTime` on level entry | Zero mid-round phase discontinuity; preserves continuous water cycle |
| 3 | **4km–8km Precision (`SkinnedMesh` & `pr_opti` Workers)** | Retail `SkinnedMesh::draw` (`0x101A84D1`) uses object-space bones + `Mat4::mult` (`0x10078120`, already fixed by `pr_qol`), **but** `pr_opti.dll`'s parallel `enqueue_opt.cpp` StaticMesh & SkinnedMesh workers computed `World * ViewProj` in `float32`, re-introducing 4km–8km wobble when paired with `pr_qol` | `RendDX9.dll`: `0x101A84D1 → 0x10078120`; `runtime/pr_opti/src/enqueue_opt.cpp` | Upgraded `enqueue_opt.cpp` `FrameSnapshot` + StaticMesh/SkinnedMesh workers to 64-bit `double` camera-relative `(World - camPos) * invViewRot * Proj` and `double` `ObjectSpaceCamPos` | Eliminates `pr_opti` + `pr_qol` 4km precision regression with negligible worker cost |
| 4 | **Doppler Teleport & Supersonic Spikes** | `BfSound::update` passes raw physics/camera velocities straight into OpenAL; spawn, deathcam, UAV/commander switches, or transient velocity glitches near `AL_SPEED_OF_SOUND` (`343.3 m/s`) cause Doppler pitch blowups/screeches | `PRBF2.exe`: `0x007DEAE0` (`BfSound::update(steps, listener, vel, wind)`); OpenBF2 `BfSound.cpp:376` | `fix_audio_doppler = 1` (`audio_qol.cpp`): detours `0x007DEAE0` to guard NaN listener matrices, zero velocity on `>100 m` single-step teleports, and clamp finite listener speed to `<=300 m/s` | Zero `BF2Audio.dll` hooking (no `rhooks.dll` conflict); chains cleanly with `pr_opti` `overlap_opt` |
| 5 | **Audio Backend & Hot-Plug** | Retail PR ships 2005 **Creative Labs `BF2OpenAL.dll`** (not OpenAL Soft), which lacks `ALC_SOFT_reopen_device`; switching playback devices kills WASAPI session bindings (and audio unless OpenAL Soft is dropped in) | `BF2OpenAL.dll` strings (`Creative Labs Inc.`), `mods/pr/bin/OpenAL32.dll` (`AL_Router`), `BF2Audio.dll` | `audio_hotplug = 1` (`audio_qol.cpp`): registers `IMMNotificationClient::OnDefaultDeviceChanged` to re-apply WASAPI ducking/earplugs on output switch and automatically invoke `alcReopenDeviceSOFT` when OpenAL Soft is loaded | Pure OS COM notification + dynamic `GetProcAddress`; zero `BF2Audio.dll` hooks |
| 6 | **Earplugs, Loading Ducking & Smooth WASAPI Ramp** | Loud rotor/APC engine noise drowns out PRMumble squad comms; abrupt Alt-Tab volume snaps click; COM calls on main thread risk micro-hitches | Process-level WASAPI `ISimpleAudioVolume` (`ergonomics_qol.cpp`) + `Window::wndProc` (`0x0058DF40`) | Off-thread WASAPI worker composing `unfocused_volume * loading_volume * earplugs_volume` with ~150 ms smooth fade ramp and opt-in `earplugs_key` toggle | Attenuation only (never boosts); leaves PRMumble (separate process) at 100% |
| 7 | **Dynamic Shadow Map Resolution & Shimmering** | `LightManager` defaults to `1024×1024` (`256px` point/spot tiles) even on High Shadows, hard-clamps `<= 2048` at `0x100F2AE9/F2`, and uses camera-aligned TSM + moving-caster `cropMatrix` (`0x101628A0`) causing shadow edge crawling/shimmering on movement, turns, and moving casters | `RendDX9.dll`: `0x100F2AB0` (`createShadowResourcesBody`), `0x100F2AE9/F2` (`2048` clamp), `0x10165666 → 0x101628A0` (`calculateDirectionalShadowMatrix`), `0x1026061C` (`sunDir`), `0x102609C8` (`g_tsmShadowMatrix`); `RealityDepth.fxh` (`fwidth` PCF); OpenBF2 `XpLightManager.cpp` | `shadow_map_size = 2048` (0/1024/2048/4096) + `shadow_stabilize = 1` (`graphics_qol.cpp`): lifts clamp to 4096 px, scales `shadowTileSize = size / 4`, replaces TSM+crop with 64-bit world-space texel-snapped ortho sun projection preserving retail linear depth (`matrices[1]`/`matrices[4]`) | Zero shader edits (`fwidth` PCF is resolution-independent); keeps exact 40 m `shadowDistance` & retail depth bias; verified live on `fallujah_west` USMC Main Base (242 offscreen DCs, 2 logis + APC + tank + crates + soldiers): `2048px` = 199.5 FPS / 1.41 ms GPU (-9.5% vs stock 1.56 ms, +84 MB VRAM); `4096px` = 199.5 FPS / 1.55 ms GPU (-0.4%, +420 MB VRAM) |
| 8 | **OpenAL Soft 1.25.2 + Binaural HRTF + Balanced EAX 3.0/5.0 + Output Limiter** | Retail `BF2OpenAL.dll` (`422,264 B`, 2005 Creative `wrap_oal`) lacks HRTF, output limiter, `alcReopenDeviceSOFT`, and modern WASAPI/EAX support; naive upstream OpenAL Soft drop-ins send stereo menu music into indoor EAX reverb, fail retail `BF2Audio.dll`'s stopped-looping unqueue (`0x10012B50`), silently activate EAX via PR's hidden `Audio.con` `setEnableEAX 1` (no in-game/Launcher toggle), hit a `0 dB LF / -46 dB HF` APC/tank obstruction cliff (`listenerObstruction = 0.995` + hardcoded `flObstructionLFRatio = 0`), and apply `5×` distant air absorption (`-60 dB @ 300 m`) | `BF2Audio.dll`: `OpenALProvider::open`, `OpenALSample::setObstruction` (`0x100129F0`), `OpenALSample::releaseBuffers` (`0x10012B50`); `PRBF2.exe`: `0x007DE290` (`BfSound::open`); `rhooks.dll`: patches `BF2Audio.dll + 0x15b6/0x15e6/0x12a0f` for tinnitus/mandown/dead obstruction; OpenBF2 `OpenALProvider.cpp`, `OpenALSample.cpp` | Reproducible 32-bit OpenAL Soft 1.25.2 build (`runtime/openal/build_openal.sh`, `ALSOFT_EAX=ON`, `ALSOFT_EMBED_HRTF_DATA=ON`, patches `0001` stereo EAX dry-path, `0002` stopped-looping unqueue, `0004` balanced vehicle obstruction + realistic air absorption) + `pr_qol.dll` `audio_hrtf` (`0=auto`, `1=on`, `2=off`), `audio_eax` (`0=off` default, `1=on` opt-in), & `audio_limiter` (`1`) + PR Opti Manager toggle & installer | Zero `BF2Audio.dll` inline hooks (`rhooks.dll` safe); verified live on Wine 11.23 (`omaha_beach_battle_gpm_cq_64`) for both `audio_eax=0` (`"2"->"1"`, `eax_ver=0`, `hrtf_status=enabled`, `eff_voices=127`) and `audio_eax=1` (`eax_ver=3`, `hrtf_status=enabled`, `eff_voices=127`), clean exit 0 |
| 9 | **Render-Rate 3D Audio Listener & Voice Starvation Relief** | `BfSound::update` updates OpenAL at **30 Hz** (`33.3 ms` HRTF stepping on 120–240 Hz displays); `AudioSettings` (`0x008A3550`) caps `Low/Med/High/UltraHigh` to **`16/32/32/128`** voices and forces Software Audio `UltraHigh → High` (**32 voices**) | `RendDX9.dll`: `0x1003022D → 0x10038C30` (`Renderer::render` main `RenderView`); `PRBF2.exe`: `0x007DE290` (`BfSound::open`), `0x007DEAE0` (`BfSound::update`), `0x008A3550`; `BF2Audio.dll`: `0x10004C60` (`SoundEngine::setMaxVoices`), `0x10011BC0` (static identity OpenAL listener) | `audio_render_listener = 1` + `audio_max_voices = 128` + `audio_hrtf_id = -1` (`audio_qol.cpp`) + `ExitProcess` stats flush (`dllmain.cpp`): updates OpenAL delta `AL_ORIENTATION` every render frame while keeping `AL_POSITION=(0,0,0)` (2D safe), lifts `maxVoices` to 128 (`eff_voices=127` on OpenAL Soft), and logs OpenAL parity telemetry (`resampler="Cubic Spline"`, `inverse_clamped`, `doppler=1.00`, `sos=343.3`) | Zero `BF2Audio.dll` inline hooks (`rhooks.dll` safe); verified live on Wine 11.23 (`fallujah_west_battle_gpm_insurgency_64`, 1920×1080, `pr_opti` + `pr_qol` + `Memory.dll` + `BF2OpenAL.dll`): 199.5 FPS avg, `render_listener_updates=419`, `eff_voices=127`, `pr_opti` `soundAsync=203 waits=0`, clean exit 0 |

---

## 2. Detailed Forensic Analysis

### 2.1 Retail Anisotropic Filtering Hard-Caps (`RendDX9.dll`)

In OpenBF2 (`Code/BF2/RendDX9/Ra/EffectManager.cpp:558–570` and `Code/BF2/RendDX9/ShaderManager.cpp:421–442`) and verified in retail `RendDX9.dll` (`FILTER_STM_DIFF_MAX_ANISOTROPY` at `0x101E0D78`, `FILTER_BM_DIFF_MAX_ANISOTROPY` at `0x101E0D0C`, `FILTER_TRN_DIFF_MAX_ANISOTROPY` at `0x101DFD70` referenced at `0x100242A0`):

* Even when the player selects **Texture Filtering = High** (`filterQuality == 3`), retail `RendDX9.dll` intentionally clamps anisotropy to 2005 GPU budgets:
  * **StaticMesh (`FILTER_STM_DIFF_MAX_ANISOTROPY`):** clamped to **`<= 2`**.
  * **Terrain (`FILTER_TRN_DIFF_MAX_ANISOTROPY`):** clamped to **`<= 2`**.
  * **BundledMesh (`FILTER_BM_DIFF_MAX_ANISOTROPY`):** clamped to **`<= 4`**.
  * **Roads (`FILTER_ROAD_DIFF_MAX_ANISOTROPY`):** clamped to **`<= 4`**.
  * Other world shaders (OverGrowth, SkinnedMesh, and Medium Texture Filtering) default to `MINFILTER = LINEAR`, `MIPFILTER = LINEAR` (trilinear without anisotropy).
* All shader sampler state changes flow through `StateManager::samplerIssue` (`RendDX9.dll + 0x027B70`, shifted `+0x430` from vanilla BF2 1.50 `0x10027740`), referenced from the `SamplerBlock` vtable at raw offset `0x1DED28`:
  ```asm
  10027b70: 55                   push   ebp
  10027b71: 8b ec                mov    ebp,esp
  10027b73: a1 70 b9 23 10       mov    eax,ds:0x1023b970       ; g_rendererBase (relocated)
  10027b78: 8b 89 28 01 00 00    mov    ecx,DWORD PTR [ecx+0x128] ; SamplerBlock::stage (296)
  10027b7e: 8b 40 0c             mov    eax,DWORD PTR [eax+0xc]  ; IDirect3DDevice9*
  10027b81: 8b 10                mov    edx,DWORD PTR [eax]
  10027b83: 56                   push   esi
  10027b84: 8b 75 0c             mov    esi,DWORD PTR [ebp+0xc]  ; value
  10027b87: 56                   push   esi
  10027b88: 8b 75 08             mov    esi,DWORD PTR [ebp+0x8]  ; type (D3DSAMPLERSTATETYPE)
  10027b8b: 56                   push   esi
  10027b8c: 51                   push   ecx                      ; stage
  10027b8d: 50                   push   eax                      ; device
  10027b8e: ff 92 14 01 00 00    call   DWORD PTR [edx+0x114]    ; SetSamplerState
  10027b94: 5e                   pop    esi
  10027b95: 5d                   pop    ebp
  10027b96: c2 08 00             ret    0x8
  ```
* **Why hooking `samplerIssue` beats patching shader defines:** PR caches compiled `.cfx` shaders (and `pr_opti.dll` relies on `L2` shader cache hits). Hooking `StateManager::samplerIssue` applies immediately with zero shader recompilation, works identically alongside `pr_opti.dll`'s `RaShader` direct D3D9 bypass (which never calls `SetSamplerState` directly and lets `ID3DXEffect::BeginPass` commit sampler state through `StateManager`), forwards directly without a stale per-stage shadow cache (remaining 100% immune to `IDirect3DDevice9::Reset()` resetting `MAXANISOTROPY` to `1` during mode switches), and naturally excludes 2D HUD, post-processing, and `CLAMP+CLAMP` shadow maps (`SampleShadowMap` / `SampleShadowOccluderMap`, which declare `LINEAR + LINEAR + CLAMP`) by gating `LINEAR → ANISOTROPIC` promotion on `!(addrU == CLAMP && addrV == CLAMP)`.

### 2.2 Long-Session `GlobalTime` Accumulation (`RendDX9.dll`)

Verified in retail `RendDX9.dll` at `0x10039120` (OpenBF2 `BF2Render.cpp:4801`, `raConstantsAddGlobalTime`, called from `0x100288B3`, `0x1002ABEC`, `0x1002C7E1`, `0x100307D9`):

```asm
10039120: 55                   push   ebp
10039121: 8b ec                mov    ebp,esp
10039123: d9 45 08             fld    DWORD PTR [ebp+0x8]       ; dt
10039126: d8 81 94 00 00 00    fadd   DWORD PTR [ecx+0x94]      ; RaShaderConstants::GlobalTime
1003912c: d9 99 94 00 00 00    fstp   DWORD PTR [ecx+0x94]
10039132: 5d                   pop    ebp
10039133: c2 04 00             ret    0x4
```

* Because `GlobalTime` is never reset across map changes, a 4.5-hour session (`16,384 s`) degrades `float32` ULP to `1.95 ms` (and adds rounding drift on every high-FPS `dt` addition), visibly stepping wind-sway foliage, clouds, flags, scrolling treads, and water shaders.
* Hooking `0x10039120` maintains two 64-bit `double` clocks: a continuous `g_globalTimeTotalD` consumed directly by `fix_water_snap` (`updateWaterCycleHelper`), and a per-map `g_globalTimeShaderD` that resets cleanly to `0.0` whenever `GameClient*` (`PRBF2.exe + 0x59E348`) transitions `nullptr → non-nullptr` on level load.

### 2.3 4km–8km Precision Audit: `SkinnedMesh` & `pr_opti.dll` Worker Interaction

* **Retail `SkinnedMesh` (`RendDX9.dll`, OpenBF2 `SkinnedMesh.cpp:1195, 1788`):**
  * Unlike `BundledMesh` (which multiplies bones by `soldierTransform` into world space before GPU skinning), `SkinnedMesh` computes `m_bonePalettes` in **object space** (`part->transform * m_boneTransforms[partId]`) and computes `RaObjectParameters::worldViewProjection` via `Mat4::mult` (`0x101A84D1 → call 0x10078120`).
  * Therefore, `pr_qol.dll`'s existing `hookMat4Mult` (`precision_qol.cpp`) **already** gives retail 1P hands and 3P soldiers full 64-bit camera-relative WVP precision.
* **Uncovered `pr_opti.dll` Interaction (`runtime/pr_opti/src/enqueue_opt.cpp`):**
  * `pr_opti.dll`'s parallel `processStaticMeshOnWorker` and `processSkinnedMeshFullOnWorker` bypassed `RendDX9.dll`'s `0x10078120` and called a local float32 SSE `mat4FullMult(wvp, transform->m, snap.viewProj.m)`, re-introducing 4km–8km float32 cancellation on all worker-enqueued StaticMeshes and 3P SkinnedMeshes even with `fix_large_map_jitter = 1`.
  * Computing `camPosD[3]` and `camRelViewProjD[16] = invViewRotD * projD` once per frame in `FrameSnapshot` and performing `(World - camPosD) * camRelViewProjD` (and `ObjectSpaceCamPos`) in 64-bit `double` inside `enqueue_opt.cpp` closes the gap completely.

### 2.4 Retail Audio Stack (`BF2Audio.dll`, `BF2OpenAL.dll`, `PRBF2.exe`)

Direct binary inspection of retail PR v1.9.0.1 established:

* **OpenAL Backend & OpenAL Soft 1.25.2 Drop-In (`runtime/openal/`):**
  * Retail `BF2OpenAL.dll` (`422,264` bytes, SHA-256 `b4c9787c...`) is 2005 **Creative Labs Inc.** `wrap_oal` (32-bit); `mods/pr/bin/OpenAL32.dll` (`123,488` bytes) is **x86-64** (used by `PRLauncher.exe`, not `PRBF2.exe`).
  * `BF2Audio.dll` dynamically loads `BF2OpenAL.dll` for all standard providers (`Software Audio`, `Hardware Audio`, `+ EAX`) and passes Creative device aliases (`"DirectSound"`, `"DirectSound3D"`, `"MMSYSTEM"`), which OpenAL Soft 1.25.2 maps natively to its default WASAPI endpoint on Windows (`alc/alc.cpp:3008`).
  * Three surgical LGPL-documented BF2/PR patches (plus 1 libc++ 23 build compat patch) are applied in `runtime/openal/patches/` to match and improve retail Creative `BF2OpenAL.dll` without touching `BF2Audio.dll`:
    1. `0001-eax-no-sends-for-multichannel-sources.patch` (from OpenBF2): excludes multi-channel (stereo) sources from EAX auxiliary sends so menu music and stereo ambient beds stay dry indoors.
    2. `0002-bf2-stopped-looping-unqueue.patch`: reports queued buffers of `AL_STOPPED` sources as processed and permits `alSourceUnqueueBuffers` even while `AL_LOOPING` is still set, fixing retail `BF2Audio.dll`'s `OpenALSample::releaseBuffers` (`0x10012B50`) bug where horn taps, helicopter engine shutdowns, and minigun wind-downs replayed an extra loop block before their outro.
    3. `0004-bf2-balanced-eax-obstruction-and-air.patch`: fixes two EAX over-muffling bugs in retail `BF2Audio.dll` + PR tweaks: (a) PR APCs/tanks/jets set `listenerObstruction = 0.995` (tuned for Software Audio's linear `1 - 0.85*k = -16.2 dB`), which under EAX's hardcoded `flObstructionLFRatio = 0.0` + skipped broadband `AL_GAIN` cut produces `0 dB` engine bass / `-46 dB @ 5 kHz` treble (`-29.6 dB @ 2 kHz`), hiding enemy 25/30mm/`.50 cal` armor hits and stripping HRTF pinna cues; beyond on-foot wall obstruction (`-602 mB`, untouched), smoothly splits `lObstruction` into broadband LF attenuation (`-15.8 dB` at `0.995`) + a gentler `-10 dB` HF shelf (`-25.8 dB @ 5 kHz`, strictly `<=` vanilla `-16.2 dB` above 1 kHz for 100% fairness), and (b) scales BF2's `5×` EAX `flAirAbsorptionFactor` by `0.30×` (`max 1.5`) so 200–300 m outdoor sounds get realistic `-9` to `-22 dB` air softening instead of `-30` to `-60 dB` mud.
  * `audio_qol.cpp` dynamically probes `ALC_SOFT_HRTF` / `ALC_SOFT_output_limiter` / `ALC_SOFT_reopen_device` and applies `audio_hrtf` (`0=auto`, `1=on`, `2=off`) + `audio_limiter` (`1`) via `alcResetDeviceSOFT` (preserving them across `alcReopenDeviceSOFT` hot-plug events), and exposes `audio_eax` (`0=off` default for vanilla non-EAX parity + HRTF, `1=on` opt-in) by remapping provider codes (`0↔6`, `2↔1`, `4↔3`) in `BfSound::open` (`PRBF2.exe 0x007DE290`) plus a one-shot boot-provider sync on the main thread when `PRBF2.exe` opened EAX before `d3d9.dll` loaded. Degrades cleanly on stock Creative `BF2OpenAL.dll`.
* **`rhooks.dll` Boundary:** `rhooks.dll` patches `BF2Audio.dll` at `+0x15b6`, `+0x15e6`, and `+0x12a0f` (`OpenALSample::setObstruction`) to inject `mandownlistenerobstruction`, `deadlistenerobstruction`, and `tinnituslistenerobstruction` into `SoundProperties::Listener3dObstruction` (`0x1c`). All `pr_qol.dll` audio logic stays strictly outside `BF2Audio.dll`, and because OpenAL Soft is compiled with `ALSOFT_EAX=ON`, `rhooks.dll`'s EAX low-pass obstruction path runs with genuine EAX 3.0/5.0 DSP instead of software gain fallback:
  * **Listener Velocity / Doppler Guard (`PRBF2.exe 0x007DEAE0`):** Detours `BfSound::update(int steps, const Mat4& listener, const Vec3& velocity, bool windActive)` (prologue `55 8B EC 56 8B F1`). Because `BfSound::update(int steps)` (`0x007DE9A0`) delegates to `0x007DEAE0` and `pr_opti.dll`'s `overlap_opt.cpp` hooks the vtable slots above it, detouring `0x007DEAE0` covers live gameplay, timedemos, and overlapped audio threads with zero vtable conflict.
  * **WASAPI Session Controller (`ergonomics_qol.cpp`):** Runs `IMMDeviceEnumerator` / `ISimpleAudioVolume` on a dedicated low-priority background thread (zero main-thread COM stalls), composing `unfocused_volume`, `loading_volume`, and `earplugs_volume` with a smooth ~150 ms ramp while leaving `PRMumble.exe` untouched.

---

## 3. Verified Already Fixed in Retail PR (Intentionally Skipped)

* **MSAA Depth-Stencil Surface COM Leak (`OpenBF2/docs/retail-fixes.md` #35):** Inspected retail `RendDX9.dll` at `0x10031442–0x1003145C` — retail PR **already** calls `Release()` (`call DWORD PTR [ecx+0x8]` at `0x1003145A`) after restoring `[esp+0x20]` via `SetDepthStencilSurface`. No patch needed.
* **PNG Screenshot Alpha Holes (`renderer.dumpScreen`):** Previously verified already patched in retail PR.
* **`VideoOptions::setDynamicOption` Crash (`0x1000FAA0`):** Previously verified already patched (`31 FF EB 65`) in retail PR `RendDX9.dll`.

---

## 4. Expanded Audio & Graphics QoL Roadmap (Phase 2)

Every item below maintains the strict client-side invariants: zero gameplay/physics/netcode drift, zero in-memory shader tampering, and zero `BF2Audio.dll` inline hooks (`rhooks.dll` coexistence).

### 4.1 Audio Phase 2 (Implemented & Verified)

1. **Render-Rate 3D Audio Listener Orientation (`audio_render_listener = 1`):**
   - **Retail defect:** `BfSound::update` runs inside 30 Hz `GameClient::update` (`33.3 ms` intervals), causing audible directional stair-stepping and rubbery panning lag on 120–240 Hz monitors — especially noticeable with binaural HRTF enabled.
   - **Forensic architecture (`BF2Audio.dll` + `RendDX9.dll`):**
     - `OpenALProvider::open` (`BF2Audio.dll + 0x11BC0`) sets OpenAL's listener **once** at init to static identity (`AL_POSITION = (0,0,0)`, `AL_ORIENTATION = (0,0,-1, 0,1,0)`). `AL_SOURCE_RELATIVE` (`0x202`) is never used; instead, `OpenALSample::update` (`+0x13603`) transforms 3D sources into sim-listener space via `SoundEngine::transformToListenerSpace` (`+0x050F0`) and negates Z (`fchs`), while 2D sources (UI, radio, music, 1P stereo) sit at `AL_POSITION = (0,0,0)`.
     - **Safe exact math:** Keep `AL_POSITION = (0,0,0)` (leaves all 2D sources at exact head center!) and update `AL_ORIENTATION` on every render frame to the exact relative rotation between the main gameplay camera `L_ren` and the last 30 Hz sim listener `L_sim`:
       - `at_AL = (dot(Z_ren, X_sim), dot(Z_ren, Y_sim), -dot(Z_ren, Z_sim))`
       - `up_AL = (dot(Y_ren, X_sim), dot(Y_ren, Y_sim), -dot(Y_ren, Z_sim))`
     - **Hook site:** Patch the single 5-byte `call 0x10038C30` (`raConstantsSetCameraMatrix`) at `RendDX9.dll + 0x03022D` inside `Renderer::render` (passes `Renderer::getMainRenderView()->getMatrix()` strictly once per render frame — never water/envmap/shadow cameras, strictly after `BF2FrameInterpolator` + `input_qol` pre-render drain, and before `Terrain::worldBegin` launches `pr_opti`'s `overlap_opt` audio lane). Immediately resynchronize `AL_ORIENTATION` right after `g_origBfSoundUpdate4` finishes to prevent 1-frame double-rotation, and reset to `(0,0,-1, 0,1,0)` whenever `|p_ren - p_sim| > 25 m` or sim audio is idle (`> 250 ms`, menus/pause).
     - **Thread safety:** OpenAL Soft's `alListenerfv` locks `context->mPropLock` internally (`al/listener.cpp:165`), and `audio_qol.cpp` serializes `(g_simPose, g_renPose)` + `alListenerfv` under a lightweight `SRWLOCK`.
2. **Voice Starvation Relief (`audio_max_voices = 64`):**
   - **Retail defect:** `PRBF2.exe` (`0x008A3550`) maps `Low / Medium / High / UltraHigh` sound quality to **`16 / 32 / 32 / 128`** voices, and `AudioSettings` (`0x004B1511–0x004B152D`) silently downgrades `UltraHigh → High` (**32 voices**) whenever Software Audio is selected. Even on Hardware + High, 99% of players are capped at 32 simultaneous voices during 100-player firefights.
   - **Forensic architecture:** `BF2Audio.dll`'s `OpenALSample` source pool (`0x10014140`) is a dynamic `std::list` with zero fixed-size array limits; `OpenALProvider::calcMaxVoices` (`0x10011EB0`) probes up to `128` sources, and `SoundEngine::setMaxVoices` (`0x10004C60`) automatically clamps `min(requested + 4, provider->getMaxVoices() - 1)` (`68` at default `64` voices, up to `127` on OpenAL Soft, or the driver's real cap on stock Creative `BF2OpenAL.dll`).
   - **Fix:** Detour `BfSound::open` (`PRBF2.exe 0x007DE290`, prologue `55 8B EC 53 8B D9`, zero `BF2Audio.dll` hooks) to apply `audio_max_voices` (default `64` to prevent nearby voice starvation without cross-map looping bleed; `0` = vanilla untouched) while preserving retail `enable-culling` and quality flags.
3. **OpenAL Soft Parity, Resampler, Latency & Custom HRTF Profile Audit:**
   - **Verified parity (`BF2Audio.dll` + OpenAL Soft 1.25.2):** Retail sets `AL_DISTANCE_MODEL = AL_INVERSE_DISTANCE_CLAMPED` (`0xD002`), `AL_DOPPLER_FACTOR = 1.0f`, and standard `AL_SPEED_OF_SOUND = 343.3 m/s` — 100% matched by OpenAL Soft 1.25.2 natively.
   - **Verified defaults:** OpenAL Soft 1.25.2 defaults to `Resampler::Spline` (cubic spline — eliminating 22 kHz linear resampling aliasing on engines/rotors/distant gunfire) and `512 × 3` samples (`~10.7 ms` update period, `~32 ms` buffer at 48 kHz), and automatically reads `<PRBF2.exe dir>\alsoft.ini` for power users (custom `.mhr` HRTF paths, `bsinc12`/`bsinc24` resampler, `cf_level` stereo crossfeed when HRTF is off, custom `period_size`/`periods`).
   - **Enhancements:** Support `audio_hrtf_id` (select specific `.mhr` HRTF profile index via `ALC_HRTF_ID_SOFT = 0x1996`, `-1 = default`) and log active distance model, Doppler factor, speed of sound, default resampler, and enumerated HRTF table names to `pr_qol.log`.
4. **Diagnostics Log Flush on Normal Exit (`pr_qol.log`):**
   - `DllMain(DLL_PROCESS_DETACH)` currently skips `*_stats:` logging when `lpvReserved != nullptr` (normal `ExitProcess`). Flush atomic `*_stats:` summaries safely on `ExitProcess` without touching worker threads or COM so every live session records complete telemetry.

### 4.2 Graphics Phase 2 & MSAA/AF Algorithm Audit (Completed & Verified)

Forensic disassembly of retail `RendDX9.dll`, `PRBF2.exe`, `rhooks.dll`, and `mods/pr/content/shaders_client.zip` (`realitygraphics.fxh`, `shared/realitydepth.fxh`, `shared/realitypixel.fxh`, `rashaderwaterbase.fx`, `decals.fx`, `roadcompiled.fx`, `particles.fx`) resolved every Graphics Phase 2 candidate and the MSAA/AF algorithm investigation:

#### Implemented & Live-Verified (`pr_qol.dll`, 1920×1080 4× MSAA `fallujah_west`: 192.6 FPS, `1.76 ms CPU / 1.73 ms GPU`, visually verified via resolved screenshots)

1. **AMD / Intel / Non-NVIDIA ATOC Shader-Macro Bug Fix & World Cutout MSAA Alpha-to-Coverage (`msaa_atoc = 1`, `graphics_qol.cpp`):**
   - **Retail Bug 1 (`RendDX9.dll + 0x023D29` & `+ 0x034158`):** `RenderBase::checkAlphaToCoverage` (`0x1000A2B0`) probes `CheckDeviceFormat('ATOC')` first — which succeeds on modern AMD, Intel, and DXVK GPUs, setting `g_atocRS (0x1023D08C) = D3DRS_ADAPTIVETESS_Y (0xB5)`, `g_atocEnable = 'ATOC' (0x434F5441)`, `g_atocDisable = 0`, and `m_supportsATOC ([rendBase+0x516]) = 1`. However, `EffectManager` (`0x10023D29` & `0x10034158`) then calls **`isNVIDIA()` (`0x100011C0`)** instead of checking `g_atocRS == D3DRS_ADAPTIVETESS_Y`. On AMD and Intel GPUs this emits `#define Alpha2Mask PointSize` paired with `'ATOC'`, corrupting `D3DRS_POINTSIZE` and breaking shader ATOC.
     - *Fix:* Patch both 5-byte `call 0x100011C0` sites to `hookIsAtocAdaptiveTessY()`, returning `true` whenever `*g_atocRS == D3DRS_ADAPTIVETESS_Y (0xB5)` (zero shader edits; verified `atoc_vendor_fixes=8`).
   - **Retail Gap 2 (`StateManager::renderStateIssue` at `RendDX9.dll + 0x027A40`):** `Renderer::render` (`0x10030BB0..0x10030CD6`) enables ATOC strictly around `OverGrowth` and `Undergrowth`, leaving all `StaticMesh` and `BundledMesh` alpha-tested cutouts (chain-link fences, concertina/barbed wire, camo nets, building grates) with harsh 1-bit binary pixel popping even at 4×/8× MSAA.
     - *Fix:* Detour `StateManager::renderStateIssue` (`0x10027A40`) to enable `g_atocRS = g_atocEnable` whenever MSAA + ATOC are active and `!g_engineAtoc && ALPHATESTENABLE == 1 && ALPHABLENDENABLE == 0 && ZWRITEENABLE == 1 && COLORWRITEENABLE != 0 && ALPHAREF >= 16`. Strictly excludes shadow maps (`COLORWRITEENABLE == 0` / `ALPHAREF == 0`), transparent/blended geometry (smoke, glass, water, decals, point lights), and 2D HUD/UI. Because retail `PR_ALPHA_REF = 127` stays intact, opaque interiors remain 100% solid (zero foliage/crop concealment thinning — visually verified on 1080p 4× MSAA `fallujah_west` screenshots, `atoc_cutout_enables=735`).
2. **AF `Device::Reset()` Shadow-State Sync & Opt-In World Mipmap LOD Bias (`aniso_lod_bias = 0.00`, `graphics_qol.cpp`):**
   - **Shadow-State Sync Fix:** Detoured `StateManager::onResetDevice` (`RendDX9.dll + 0x026C20`) so all AF sampler shadow arrays (`g_wantMin/Mip/AddrU/AddrV`) and ATOC render-state shadows reset cleanly on every `IDirect3DDevice9::Reset()` (boot format switch, Alt-Tab, resolution change; verified `device_resets=1`).
   - **Opt-In Mipmap LOD Bias (`aniso_lod_bias`, clamped `[-1.0, 0.0]`, default `0.00`):** Applies `D3DSAMP_MIPMAPLODBIAS` strictly to promoted world AF samplers (explicitly resetting to `0.0f` for `CLAMP+CLAMP` shadow/LUT/UI/post-process samplers) to counteract soft 2005 DXT mipmaps and MSAA softening for players who opt into `-0.25` to `-0.50` (verified `lod_bias_writes=18884` at `-0.25` with zero overhead when `0.00`).
3. **4km–8km Precision Expansion — Stack-Copied `ViewProj` Callers (`precision_qol.cpp`):**
   - **Verified Gap:** `RoadCompiledRenderer` (`0x10145143 → 0x10145285`) copies `RenderView::getViewProjectionMatrixPtr()` onto the local stack (`[ebp-0x128]`) before calling `Mat4::mult` (`0x10078120`), bypassing `hookMat4Mult`'s `slot.viewProjPtr == b` pointer check.
   - **Fix:** Added a fast-path value-match fallback in `hookMat4Mult` for affine `a` (`World`) against the 4 `ViewPrecisionSlot::viewProjF` entries (`m[14]/m[15]` pre-filter + `memcmp`), upgrading `RoadCompiled` and any other stack-copied `ViewProj` callers to 64-bit double camera-relative precision (verified `cam_rel_wvp_copy=629` in 150 frames on `fallujah_west`).
   - **Other Draw Paths Audited:** `SpriteParticleRenderer` (`0x10171B83`, `0x10172089`) and `DecalRenderer` (`0x101AABE8`) already pass through our double-precision `hookMat4Mult`; `Water` (`rashaderwaterbase.fx:152`) uses world XZ grid vertices directly as normal-map/heightmap UV coordinates so its static `16–64 m` grid stays in world space by design.

#### Forensically Audited & Intentionally Skipped / Hardware-Bounded

1. **MSAA & Anisotropic Filtering Hardware Algorithms:** Both MSAA sample patterns / resolve box-filtering (`vkCmdResolveImage` / GPU rasterizer) and 16× anisotropic footprint ellipse filtering (`VkSamplerCreateInfo::maxAnisotropy = 16.0f`) are fixed-function GPU hardware pipelines — not replaceable from a CPU DX9 DLL without custom shader injection. `RenderBase::enumerateMultiSampleTypes` (`0x10006D20`) already enumerates up to 16× MSAA and picks the highest hardware `QualityLevels - 1` (`0x10006D9A`). The real client-side wins are all implemented above (16× AF cap lift + trilinear promotion + `Device::Reset()` sync + `aniso_lod_bias`, plus AMD/Intel ATOC fix + world-cutout MSAA ATOC).
2. **Water Reflection & Dynamic EnvMap Resolution Scaling:** Verified architecturally **static** in `rashaderwaterbase.fx:227`, `RendDX9.dll + 0x0DAE4A`, and `EnvMapManager::update` (`0x101C0C60`). BF2/PR has no planar water reflection render target and no dynamic runtime envmap RT — both sample static pre-baked map DDS cubemaps (`/Water/envmap.dds` and `/Envmaps/EnvMap%i.dds`).
3. **Ortho Shadow Depth Bias Audit:** Verified in `shared/realitydepth.fxh:48–60` that `RDepth_GetMeshShadowProjection` takes `ShadowCoords.z` from retail `LightMat` (caster-fitted depth range), not from `LightTrapezMat` (`hookCalcDirShadowMat`), while `D3DRS_SLOPESCALEDEPTHBIAS = 1.0f` (`[lm+0x830]`) scales automatically with texel size and `mode=0` hardware PCF at `2048px` shows zero acne and zero peter-panning in live 1080p screenshots. No bias override needed.
4. **Borderless Windowed Gamma / Brightness Calibration:** Verified retail `PRBF2.exe` and `RendDX9.dll` have **zero** in-game gamma/brightness sliders and **zero** `SetGammaRamp` / `SetDeviceGammaRamp` calls (the `"Gamma"` string in `RendDX9.dll` is NATO squad name `"Gamma"`). Synthesizing an arbitrary gamma curve would risk night-map exploits — intentionally skipped.
5. **Ultrawide 2D Scope / HUD Aspect Preservation:** PR already ships widescreen HUD layouts in `menu_server.zip`; patching `BF2HudManager` without an ultrawide 21:9/32:9 verification display risks breaking optical mil-dot calibration — deferred safely.
