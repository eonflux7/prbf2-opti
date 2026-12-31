# PR:BF2 Mouse Sensitivity, Optics Scaling & Deployed Weapon Audit

Forensic analysis of the complete mouse-aiming and optic sensitivity pipeline in retail **Project Reality: BF2 v1.9.0.1** (`PRBF2.exe`, `RendDX9.dll`, `rhooks.dll`, `objects_weapons_server.zip`, `objects_vehicles_server.zip`, and `Controls.con`), cross-checked against OpenBF2 reference source.

---

## 1. End-to-End Mouse Sensitivity Algorithm (Retail `PRBF2.exe`)

Refractor 2 splits mouse look into **two parallel paths**: the authoritative 30 Hz simulation tick and the high-refresh render-frame camera interpolator. Neither `rhooks.dll` nor `PRBF2.exe` modifies the first four stages.

### Path A — 30 Hz Simulation Tick
1. **`MouseDevice::updateSamples` (`PRBF2.exe +0x2D8300` / `0x006D8300`):**
   Sums buffered relative mouse counts (`dx`, `dy`) whose timestamps precede `m_sampleTime`, then scales by `ControlMap::getAxisScale(axis)` (default **`0.03f`**):
   $$\text{axis}_i = \text{rawCount}_i \times \text{axisScale}_i$$
2. **`ControlMap::axisToAxis` (`PRBF2.exe +0x2AE7E0` / `0x006AE7E0`):**
   Multiplies by `ControlMap.mouseSensitivity` (from `Controls.con`; defaults: Infantry `1.0`, Land `1.0`, Air `1.7`, Heli `3.0`) and applies asymmetric `yawFactor` / `pitchFactor` scaling if they differ (defaults both `1.0`):
   $$\text{PIMouseLookX} = \text{axis}_0 \times \text{mouseSens} \times \begin{cases}\text{yawFactor}/\text{pitchFactor} & \text{if yawFactor} > \text{pitchFactor} \\ 1 & \text{otherwise}\end{cases}$$
   $$\text{PIMouseLookY} = \text{axis}_1 \times \text{mouseSens} \times \begin{cases}\text{pitchFactor}/\text{yawFactor} & \text{if pitchFactor} > \text{yawFactor} \\ 1 & \text{otherwise}\end{cases}$$
3. **`Soldier::handlePlayerInput` (`PRBF2.exe +0x1AE1EC` / `0x005AE1EC`):**
   - Multiplies `PIMouseLookX/Y` by console vars `phy-soldier-look-factor-x` and `phy-soldier-look-factor-y` (both initialized to **`5.0f`** at `0x00853AA0` / `0x00853AC0`).
   - **Hard deadzone (`0x005AE232` / `0x005AE24B`):**
     ```cpp
     if (std::fabs(lookX) < 0.001f) lookX = 0.0f; // ds:0x0089ABD4 = 0.001f
     if (std::fabs(lookY) < 0.001f) lookY = 0.0f;
     ```
     For 1 raw count (`0.03 * 5.0 * mouseSens = 0.15 * mouseSens`), this deadzone drops single-count slow movements whenever `mouseSens < 0.00667` (high-DPI / low-sens players), or even earlier if an external hook scales down counts inside `MouseDevice`.
   - Multiplies `lookX` and `lookY` by `Soldier::getMouseSpeedMod()` (`0x005AE27B` → `call 0x005A61A0`).

### Path B — High-Refresh Render-Frame Interpolation
1. **`BF2FrameInterpolator::interpolateObjectStates` (`PRBF2.exe +0x05C40D` / `0x0045C40D`):**
   Calls `MouseDevice::peakXYAxis(dx, dy)` (`0x006D8200`), summing unconsumed events with `dwSequence > m_lastConsumedSequence` and multiplying by `axisScale * mouseSens` (and `invertMouse` on Y).
   - **Vanilla Engine Bug #1:** `peakXYAxis` does **not** apply `ControlMap::getYawFactor()` (`vtable +0xA8`, `0x006B0D10`) / `getPitchFactor()` (`vtable +0xAC`, `0x006B0D20`), causing render-frame vs 30 Hz sim-tick drift for players using unequal X/Y factors.
2. **`Soldier::increaseSoldierCameraTransformation` (`PRBF2.exe +0x1A99A0` / `0x005A99A0`):**
   Calls `Soldier::getMouseSpeedMod()` (`0x005A99AF` → `call 0x005A61A0`) and adds `dx * mod * 5.0` / `dy * mod * 5.0` to `m_cameraYaw` / `m_cameraPitch`.
   - **Vanilla Engine Bug #2:** No `0.001f` deadzone is applied here, so any input eaten by `Soldier::handlePlayerInput`'s deadzone drifts visually between ticks and snaps back every 33.3 ms.

---

## 2. How PR Actually Handles Optics & Deployed ADS Sensitivity

### The `PRBF2.exe` Binary Patch at `0x005A61EC`
In **vanilla BF2 1.5** (verified in `OpenBF2/Code/BF2/Game/Objects/Game/Soldier.cpp`), `Soldier::getMouseSpeedMod()` (`0x005A61A0`) scaled mouse sensitivity **linearly by FOV ratio** and then multiplied by the active weapon's `.tweak` `ObjectTemplate.zoom.mouseSpeedMod`:

```cpp
// Vanilla BF2 1.5
const float playerFov = player->getFov();         // IPlayer vtable +0x8C
const float activeFov = camera->getActiveFOV();   // ICameraObject vtable +0x58 (1.1f)
float mod = (activeFov > playerFov) ? (playerFov / activeFov) : 1.0f;
if (weapon)
    return weapon->getMouseSpeedMod() * mod;      // IWeaponObject vtable +0x10C
return mod;
```

In **retail `PRBF2.exe` v1.9.0.1**, PR devs hex-patched `0x005A61EC` inside `Soldier::getMouseSpeedMod()`, replacing the 6-byte `call DWORD PTR [edx+0x8c]` (`player->getFov()`) with `fld1; nop; nop; nop; nop` (`d9 e8 90 90 90 90`):

```asm
005a61e8: mov  edx, DWORD PTR [eax]       ; dead player vtable load
005a61ea: mov  ecx, eax                   ; dead `this` load
005a61ec: fld1                            ; PR hex patch: hardcoded 1.0f
005a61ee: nop; nop; nop; nop              ; pads remaining 4 bytes
005a61f2: fstp DWORD PTR [ebp-0x8]        ; playerFov = 1.0f
...
005a620a: call DWORD PTR [edx+0x58]       ; activeFov = SoldierCamera::getActiveFOV() = 1.1f
005a6223: fdiv st, st(1)                  ; mod = 1.0f / 1.1f = 0.9090909f (CONSTANT!)
```

**Why this was likely done:** `Soldier::getMouseSpeedMod()` has 5 callers in `PRBF2.exe`:
- 2 mouse-look callers: `0x005A99AF` (`increaseSoldierCameraTransformation`) and `0x005AE27B` (`handlePlayerInput`)
- 3 crouch movement-speed callers: `0x005A69AC` (`getSoldierSpeed`), `0x005A7CA7`, and `0x005AC13F` (`updateMovement`)

In vanilla BF2, zooming a 10× sniper (`0.103 / 1.1 = 0.094`) combined with `.tweak` `mouseSpeedMod 0.2` reduced both turning and crouch walk speed to ~1.8%. Replacing `player->getFov()` with `1.0f` completely disabled automatic FOV-based sensitivity scaling across the entire game.

### Weapon `.tweak` Breakdown (`objects_weapons_server.zip`, 1,038 Handheld Tweaks)
Because FOV scaling is patched out in `PRBF2.exe`, **every ADS sensitivity difference in PR comes exclusively from `ObjectTemplate.zoom.mouseSpeedMod`** (`DefaultZoomComp::getMouseSpeedMod` at `0x00606810`, returning `m_mouseSpeedMod` when `m_currentZoom > 0`, else `1.0f`):

- **182** handheld tweaks explicitly set `zoom.mouseSpeedMod` (`0.2`, `0.4`, `0.5`, or `0.6`).
- **428** handheld tweaks have `zoom.addZoomFactor` with **no `mouseSpeedMod`** (default `1.0f`).

| Weapon / Optic Category | `addZoomFactor` (rad) | Mag vs `1.1` rad | `.tweak` `mouseSpeedMod` | Angular Sens vs Hipfire | **On-Screen** Speed vs Hipfire |
|---|---:|---:|---:|---:|---:|
| Hipfire | `1.100` | 1.0× | n/a (`1.0`) | **1.00×** | **1.00×** |
| Iron Sights / RDS / EOTech | `1.099` | ~1.0× | unset (`1.0`) | **1.00×** | **1.00×** |
| **4× ACOG / SUSAT** (`usrif_m16a4`, `gbrif_l85a2acog`, `rurif_ak74mscope`) | `0.306` | ~3.9× | **unset (`1.0`)** | **1.00×** | **~3.9× faster** |
| **3.4× ELCAN / 1P78 / 3× optics** | `0.359`–`0.433` | ~2.7–3.3× | **unset (`1.0`)** | **1.00×** | **~2.7–3.3× faster** |
| **Binoculars** (`binocular`, `binocular_green`) | `0.205` / `0.154` | ~5.9–7.9× | **unset (`1.0`)** | **1.00×** | **~5.9–7.9× faster** |
| **Undeployed DMRs** (`usrif_m14ebr`, `cfrif_ar10t`, `frrif_hk417`) | `0.137`–`0.349` | ~3.4–8.9× | **unset (`1.0`)** | **1.00×** | **~3.4–8.9× faster** |
| **Deployed LMGs (Iron/RDS)** (`uslmg_m249deployed`, `cflmg_c9deployed`) | `1.099` | ~1.0× | **`0.2`** | **0.20×** | **0.20× (5× slower)** |
| **Deployed LMGs/DMRs (ACOG/ELCAN)** | `0.306` / `0.359` | ~3.3–3.9× | **`0.2`** | **0.20×** | **~0.66–0.78×** |
| **Bolt-Action Snipers** (`ussni_m24`, `gbsni_l115a3`, `rusni_sv98`) | `0.103`–`0.123` | ~10–11.8× | **`0.2`** | **0.20×** | **~2.0–2.4× faster** |
| **Vintage Snipers** (`gbsni_enfieldno4`, `gersni_k98zf39`) | `0.306`–`0.349` | ~3.4–3.9× | **`0.4`** | **0.40×** | **~1.4–1.6× faster** |
| **AT / AA Launchers** (`M72`, `RPG-7`, `PzF3`, `NLAW`, `Spike`) | `1.099` / `0.407`–`0.483` | 1.0–2.9× | **`0.5`** (`0.2` heavy) | **0.50×** (`0.20×`) | **0.50×** / **~1.2–1.4×** |

### Vehicles & Stationary Turrets (`RotationalBundle`)
`RotationalBundle::handlePlayerInput` and `calculateAndClipAngle` do **not** call `Soldier::getMouseSpeedMod()`. They feed `PIMouseLookX/Y` into `targetSpeed = input * maxSpeed`, hard-capped at `maxSpeed * rotationalbundle-max-speed-mod` (`30.0`) and ramped by `acceleration`. Per-class sensitivity is configured via `ControlMap.mouseSensitivity` in `Controls.con`.

### `rhooks.dll` Audit
`rhooks.dll` does **not** hook mouse sensitivity or `Soldier::getMouseSpeedMod()`. Its only related hooks are:
- Wrapping `DefaultZoomComp::changeZoom` (`0x00606C20`) call sites to update the `WeaponZoom` HUD variable.
- Hooking `Soldier::handlePlayerInput` (`0x005AE805` / `0x005AE826`) for prone turn-angle clamping.

---

## 3. Fairness & Design Notes (Deployed LMGs vs Hardware DPI)

Because `ObjectTemplate.zoom.mouseSpeedMod 0.2` is a pure linear input multiplier — **not** an angular-velocity clamp like vehicle `RotationalBundle::maxSpeed` — in vanilla PR any player with a higher sensitivity or a mouse hardware DPI clutch button (e.g., 800 → 4000 DPI) can already turn a deployed LMG faster within its prone/deploy yaw-pitch arc.

To keep `pr_qol.dll` **100% fair, MP-server-synchronized, and faithful to PR's design intent**:
1. **Strict `<= retail` ceiling (`finalMod = min(desiredMod, retailMod)`):** Opt-in zoom/ADS scaling in `pr_qol.dll` may only *reduce* sensitivity on magnified optics or ADS — it can **never** increase turning speed above retail `Soldier::getMouseSpeedMod()` on deployed LMGs, heavy AT, or snipers.
2. **Pre-wire scaling (client == server parity):** Rather than patching `Soldier::getMouseSpeedMod()` downstream (which would cause dedicated `PRBF2_w32ded.exe` servers to integrate unscaled `PIMouseLookX/Y` with retail `mouseSpeedMod` and snap the client's aim forward 1 RTT later), `pr_qol.dll` multiplies `PIMouseLookX/Y` by `scaleRatio = finalMod / retailMod` **before** `PlayerAction::set` (`0x005C0361` in MP `GameClient::sampleInput` and `0x004C984E` in SP `GameServer::processLocalPlayersInputs`) and identically inside `MouseDevice::peakXYAxis` (`0x006D8200`). Dedicated server, local 30 Hz prediction, and render-frame interpolation all compute `delta * scaleRatio * retailMod == delta * finalMod` with zero desync, and crouch movement speed (`0x005A69AC`, `0x005A7CA7`, `0x005AC13F`) remains untouched.
3. **Zero vehicle interference:** Scaling activates strictly when the local player's active camera parent has template class `CID_SoldierTemplate` (on-foot infantry and open-seat passengers with hand weapons), leaving vehicle pilots, drivers, and `RotationalBundle` turrets completely untouched.

---

## 4. `pr_qol.dll` Implementation Design

1. **Opt-in Uniform Soldier Aiming / Focal-Length Scaling (`zoom_sens_scale = 0`, `zoom_sens_coeff = 0.0`):**
   - Computes `scaleRatio = min(desiredMod, retailMod) / retailMod` in `computeLocalInfantryAimScale()` using retail `Soldier::getMouseSpeedMod` (`0x005A61A0`), `player->getFov()` (`IPlayer +0x8C`), and `camera->getActiveFOV()` (`ICameraObject +0x58`).
   - Applies `scaleRatio` pre-wire to `PIMouseLookX/Y` in `hookSampleInputActionSet` (`0x005C0361` MP / `0x004C984E` SP) and identically in `hookMousePeakXYAxis` (`0x006D8200`, installed even when `raw_input = 0`).
   - Computes Monitor Distance scaling:
     - `zoom_sens_coeff == 0.0`: true focal-length / 0% Monitor Distance ($\frac{\tan(\theta_{\text{cur}}/2)}{\tan(\theta_{\text{base}}/2)}$).
     - `zoom_sens_coeff > 0.0` (e.g. `1.0` = linear FOV, `1.33` = BF4 133% USA): $\frac{\arctan(c \cdot \tan(\theta_{\text{cur}}/2))}{\arctan(c \cdot \tan(\theta_{\text{base}}/2))}$.
   - Applies to `baseMod` (hipfire baseline `1.0 / activeFov`) rather than double-stacking onto `.tweak` `mouseSpeedMod`, then clamps `min(desiredMod, retailMod)`.
2. **Opt-in ADS Sensitivity Multiplier (`ads_sens_scale = 1.0`, range `[0.10, 1.00]`):**
   - Checks `IWeaponObject::getZoom()` (`vtable +0x108`) > 0 (or `playerFov < activeFov - 0.01f`) to detect ADS even on 1× iron sights/RDS (`1.099` rad), scales `desiredMod *= ads_sens_scale`, and clamps `<= retailMod`.
3. **Look Deadzone & X/Y Parity Fix (`fix_look_deadzone = 1`):**
   - Converts `jp +7` (`0x7A`) → `jmp +7` (`0xEB`) at `0x005AE242` and `0x005AE25B` (verified against full 9-byte patterns) so `Soldier::handlePlayerInput` no longer drops sub-`0.001` micro-aiming on 30 Hz sim ticks.
   - Applies `ControlMap::getYawFactor()` (`+0xA8`) / `getPitchFactor()` (`+0xAC`) inside `hookMousePeakXYAxis` to match `ControlMap::axisToAxis` 1:1.
