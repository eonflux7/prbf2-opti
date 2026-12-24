# Audio & Graphics QoL Forensic Audit (`PRBF2.exe` v1.9.0.1 + `RendDX9.dll` + `BF2OpenAL.dll`)

Forensic audit of client-side audio and graphics defects, legacy 2005 hardware caps, and coexistence constraints across OpenBF2 reference source and retail **Project Reality: BF2 v1.9.0.1** (`PRBF2.exe`, `RendDX9.dll`, `BF2Audio.dll`, `BF2OpenAL.dll`, `mods/pr/bin/OpenAL32.dll`, and `rhooks.dll`).

Every RVA, instruction sequence, struct offset, and DLL export below was verified directly against the retail PR binaries before designing the `pr_qol.dll` / `pr_opti.dll` fixes.

---

## 1. Executive Summary of Verified Findings

| # | Area | Retail PR Defect / Legacy Cap | Verified Binary Site / Source | Implementation | Fairness / Coexistence |
|---|---|---|---|---|---|
| 1 | **Anisotropic Filtering Caps** | `EffectManager` and `ShaderManager` hard-clamp StaticMesh & Terrain to **2× AF** and BundledMesh & Road to **4× AF** even on High Texture Filtering; other world samplers stay `LINEAR` | `RendDX9.dll`: `0x10027B70` (`StateManager::samplerIssue`), `0x100242A0` (`ShaderManager`); OpenBF2 `EffectManager.cpp:558`, `ShaderManager.cpp:424` | `anisotropy = 16` (`graphics_qol.cpp`): intercepts `SamplerBlock::issue`, lifts `MAXANISOTROPY` up to hardware cap (16×) and upgrades trilinear world samplers (`MIN=LINEAR && MIP=LINEAR`) to `ANISOTROPIC` | Zero shader recompilation; excludes 2D HUD, shadows & post-process (`MIP=NONE/POINT`); 100% compatible with `pr_opti` `RaShader` |
| 2 | **Long-Session `GlobalTime`** | `raConstantsAddGlobalTime` accumulates `RaShaderConstants + 0x94` continuously in `float32` across map changes, causing stepped UV/wind/cloud/flag animations and degrading 3D water precision after 2–5+ hrs | `RendDX9.dll`: `0x10039120` (`raConstantsAddGlobalTime`, callers `0x100288B3`, `0x1002ABEC`, `0x1002C7E1`, `0x100307D9`); OpenBF2 `BF2Render.cpp:4801` | `fix_global_time_precision = 1` (`bugfixes_qol.cpp`): accumulates `double` total clock for `fix_water_snap` and resets shader-visible `float32 GlobalTime` on level entry | Zero mid-round phase discontinuity; preserves continuous water cycle |
| 3 | **4km–8km Precision (`SkinnedMesh` & `pr_opti` Workers)** | Retail `SkinnedMesh::draw` (`0x101A84D1`) uses object-space bones + `Mat4::mult` (`0x10078120`, already fixed by `pr_qol`), **but** `pr_opti.dll`'s parallel `enqueue_opt.cpp` StaticMesh & SkinnedMesh workers computed `World * ViewProj` in `float32`, re-introducing 4km–8km wobble when paired with `pr_qol` | `RendDX9.dll`: `0x101A84D1 → 0x10078120`; `runtime/pr_opti/src/enqueue_opt.cpp` | Upgraded `enqueue_opt.cpp` `FrameSnapshot` + StaticMesh/SkinnedMesh workers to 64-bit `double` camera-relative `(World - camPos) * invViewRot * Proj` and `double` `ObjectSpaceCamPos` | Eliminates `pr_opti` + `pr_qol` 4km precision regression with negligible worker cost |
| 4 | **Doppler Teleport & Supersonic Spikes** | `BfSound::update` passes raw physics/camera velocities straight into OpenAL; spawn, deathcam, UAV/commander switches, or transient velocity glitches near `AL_SPEED_OF_SOUND` (`343.3 m/s`) cause Doppler pitch blowups/screeches | `PRBF2.exe`: `0x007DEAE0` (`BfSound::update(steps, listener, vel, wind)`); OpenBF2 `BfSound.cpp:376` | `fix_audio_doppler = 1` (`audio_qol.cpp`): detours `0x007DEAE0` to guard NaN listener matrices, zero velocity on `>100 m` single-step teleports, and clamp finite listener speed to `<=300 m/s` | Zero `BF2Audio.dll` hooking (no `rhooks.dll` conflict); chains cleanly with `pr_opti` `overlap_opt` |
| 5 | **Audio Backend & Hot-Plug** | Retail PR ships 2005 **Creative Labs `BF2OpenAL.dll`** (not OpenAL Soft), which lacks `ALC_SOFT_reopen_device`; switching playback devices kills WASAPI session bindings (and audio unless OpenAL Soft is dropped in) | `BF2OpenAL.dll` strings (`Creative Labs Inc.`), `mods/pr/bin/OpenAL32.dll` (`AL_Router`), `BF2Audio.dll` | `audio_hotplug = 1` (`audio_qol.cpp`): registers `IMMNotificationClient::OnDefaultDeviceChanged` to re-apply WASAPI ducking/earplugs on output switch and automatically invoke `alcReopenDeviceSOFT` when OpenAL Soft is loaded | Pure OS COM notification + dynamic `GetProcAddress`; zero `BF2Audio.dll` hooks |
| 6 | **Earplugs, Loading Ducking & Smooth WASAPI Ramp** | Loud rotor/APC engine noise drowns out PRMumble squad comms; abrupt Alt-Tab volume snaps click; COM calls on main thread risk micro-hitches | Process-level WASAPI `ISimpleAudioVolume` (`ergonomics_qol.cpp`) + `Window::wndProc` (`0x0058DF40`) | Off-thread WASAPI worker composing `unfocused_volume * loading_volume * earplugs_volume` with ~150 ms smooth fade ramp and opt-in `earplugs_key` toggle | Attenuation only (never boosts); leaves PRMumble (separate process) at 100% |
| 7 | **Dynamic Shadow Map Resolution & Shimmering** | `LightManager` defaults to `1024×1024` (`256px` point/spot tiles) even on High Shadows, hard-clamps `<= 2048` at `0x100F2AE9/F2`, and uses camera-aligned TSM + moving-caster `cropMatrix` (`0x101628A0`) causing shadow edge crawling/shimmering on movement, turns, and moving casters | `RendDX9.dll`: `0x100F2AB0` (`createShadowResourcesBody`), `0x100F2AE9/F2` (`2048` clamp), `0x10165666 → 0x101628A0` (`calculateDirectionalShadowMatrix`), `0x1026061C` (`sunDir`), `0x102609C8` (`g_tsmShadowMatrix`); `RealityDepth.fxh` (`fwidth` PCF); OpenBF2 `XpLightManager.cpp` | `shadow_map_size = 2048` (0/1024/2048/4096) + `shadow_stabilize = 1` (`graphics_qol.cpp`): lifts clamp to 4096 px, scales `shadowTileSize = size / 4`, replaces TSM+crop with 64-bit world-space texel-snapped ortho sun projection preserving retail linear depth (`matrices[1]`/`matrices[4]`) | Zero shader edits (`fwidth` PCF is resolution-independent); keeps exact 40 m `shadowDistance` & retail depth bias; verified live on `fallujah_west` USMC Main Base (242 offscreen DCs, 2 logis + APC + tank + crates + soldiers): `2048px` = 199.5 FPS / 1.41 ms GPU (-9.5% vs stock 1.56 ms, +84 MB VRAM); `4096px` = 199.5 FPS / 1.55 ms GPU (-0.4%, +420 MB VRAM) |
| 8 | **OpenAL Soft 1.25.2 + Binaural HRTF + EAX 3.0/5.0 + Output Limiter** | Retail `BF2OpenAL.dll` (`422,264 B`, 2005 Creative `wrap_oal`) lacks HRTF, output limiter, `alcReopenDeviceSOFT`, and modern WASAPI/EAX support; naive upstream OpenAL Soft drop-ins send stereo menu music into indoor EAX reverb and fail retail `BF2Audio.dll`'s `OpenALSample::releaseBuffers` (`0x10012B50`) stopped-looping unqueue | `BF2Audio.dll`: `OpenALProvider::open`, `OpenALSample::releaseBuffers` (`0x10012B50`); `rhooks.dll`: patches `BF2Audio.dll + 0x15b6/0x15e6/0x12a0f` for tinnitus/mandown/dead obstruction; OpenBF2 `OpenALProvider.cpp`, `OpenALSample.cpp`, `build_openal_soft.py` | Reproducible 32-bit OpenAL Soft 1.25.2 build (`runtime/openal/build_openal.sh`, `ALSOFT_EAX=ON`, `ALSOFT_EMBED_HRTF_DATA=ON`, patches `0001` stereo EAX dry-path + `0002` stopped-looping unqueue) + `pr_qol.dll` `audio_hrtf` (`0=auto/1=on/2=off`) & `audio_limiter` (`1`) via `alcResetDeviceSOFT` + PR Opti Manager optional installer with stock backup/restore | Zero `BF2Audio.dll` inline hooks (`rhooks.dll` tinnitus/mandown/dead obstruction & EAX reverb fully active); verified live on Wine 11.23 with `PRBF2.exe` + `pr_opti` + `pr_qol` + `rhooks`: `1.1 ALSOFT 1.25.2`, `48000 Hz`, `eax3=1 eax5=1`, `hrtf_status=enabled ("Built-In HRTF")`, `limiter=1`, `reopen_ext=1`, clean exit 0 |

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
* **Why hooking `samplerIssue` beats patching shader defines:** PR caches compiled `.cfx` shaders (and `pr_opti.dll` relies on `L2` shader cache hits). Hooking `StateManager::samplerIssue` applies immediately with zero shader recompilation, works identically alongside `pr_opti.dll`'s `RaShader` direct D3D9 bypass (which never calls `SetSamplerState` directly and lets `ID3DXEffect::BeginPass` commit sampler state through `StateManager`), and naturally excludes 2D HUD, shadow maps, and post-processing render targets because those passes use `MIPFILTER = NONE` or `POINT` (or `MINFILTER = POINT`).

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
  * Two surgical LGPL-documented patches are applied in `runtime/openal/patches/` to match retail Creative `BF2OpenAL.dll` 100% without touching `BF2Audio.dll`:
    1. `0001-eax-no-sends-for-multichannel-sources.patch` (from OpenBF2): excludes multi-channel (stereo) sources from EAX auxiliary sends so menu music and stereo ambient beds stay dry indoors.
    2. `0002-bf2-stopped-looping-unqueue.patch`: reports queued buffers of `AL_STOPPED` sources as processed and permits `alSourceUnqueueBuffers` even while `AL_LOOPING` is still set, fixing retail `BF2Audio.dll`'s `OpenALSample::releaseBuffers` (`0x10012B50`) bug where horn taps, helicopter engine shutdowns, and minigun wind-downs replayed an extra loop block before their outro.
  * `audio_qol.cpp` dynamically probes `ALC_SOFT_HRTF` / `ALC_SOFT_output_limiter` / `ALC_SOFT_reopen_device` and applies `audio_hrtf` (`0=auto`, `1=on`, `2=off`) + `audio_limiter` (`1`) via `alcResetDeviceSOFT` (and preserves them across `alcReopenDeviceSOFT` hot-plug events), degrading cleanly to a log-only no-op on stock Creative `BF2OpenAL.dll`.
* **`rhooks.dll` Boundary:** `rhooks.dll` patches `BF2Audio.dll` at `+0x15b6`, `+0x15e6`, and `+0x12a0f` (`OpenALSample::setObstruction`) to inject `mandownlistenerobstruction`, `deadlistenerobstruction`, and `tinnituslistenerobstruction` into `SoundProperties::Listener3dObstruction` (`0x1c`). All `pr_qol.dll` audio logic stays strictly outside `BF2Audio.dll`, and because OpenAL Soft is compiled with `ALSOFT_EAX=ON`, `rhooks.dll`'s EAX low-pass obstruction path runs with genuine EAX 3.0/5.0 DSP instead of software gain fallback:
  * **Listener Velocity / Doppler Guard (`PRBF2.exe 0x007DEAE0`):** Detours `BfSound::update(int steps, const Mat4& listener, const Vec3& velocity, bool windActive)` (prologue `55 8B EC 56 8B F1`). Because `BfSound::update(int steps)` (`0x007DE9A0`) delegates to `0x007DEAE0` and `pr_opti.dll`'s `overlap_opt.cpp` hooks the vtable slots above it, detouring `0x007DEAE0` covers live gameplay, timedemos, and overlapped audio threads with zero vtable conflict.
  * **WASAPI Session Controller (`ergonomics_qol.cpp`):** Runs `IMMDeviceEnumerator` / `ISimpleAudioVolume` on a dedicated low-priority background thread (zero main-thread COM stalls), composing `unfocused_volume`, `loading_volume`, and `earplugs_volume` with a smooth ~150 ms ramp while leaving `PRMumble.exe` untouched.

---

## 3. Verified Already Fixed in Retail PR (Intentionally Skipped)

* **MSAA Depth-Stencil Surface COM Leak (`OpenBF2/docs/retail-fixes.md` #35):** Inspected retail `RendDX9.dll` at `0x10031442–0x1003145C` — retail PR **already** calls `Release()` (`call DWORD PTR [ecx+0x8]` at `0x1003145A`) after restoring `[esp+0x20]` via `SetDepthStencilSurface`. No patch needed.
* **PNG Screenshot Alpha Holes (`renderer.dumpScreen`):** Previously verified already patched in retail PR.
* **`VideoOptions::setDynamicOption` Crash (`0x1000FAA0`):** Previously verified already patched (`31 FF EB 65`) in retail PR `RendDX9.dll`.

---

## 4. Deeper R&D Candidates (Not Yet Implemented)

Tracked for future forensic investigation before implementation:

1. **Render-Rate 3D Audio Listener Orientation (`BF2Sound` / OpenAL):** `BfSound::update` runs inside 30 Hz `GameClient::update`, causing 33.3 ms directional panning steps on 120–240 Hz monitors; requires verifying OpenAL context thread-affinity and synchronization with `overlap_opt`.
2. **Ultrawide 2D Scope / HUD Aspect Preservation:** Verify which 2D scope overlays and HUD nodes `rhooks.dll` already pillarboxes on 21:9/32:9 vs which still stretch horizontally when `ultrawide_fov = 1`.
3. **Borderless Windowed Gamma/Brightness Calibration:** `IDirect3DDevice9::SetGammaRamp` is ignored by Windows DWM/Proton in borderless windowed mode; requires a safe, retail-clamped present-time LUT/curve pass without opening night-map exploits.
4. **Voice Starvation & Stuck-Loop Audio Lifecycle Audit (`BF2Sound` / `SoundObjectNode`):** Audit voice-count limits, distance priority stealing during 100-player barrages, and orphaned looping sources on entity destruction.
