# PR:BF2 Weapon Deviation, Server Switch Desync & Recoil Mechanics Audit

Forensic analysis of the complete weapon deviation and recoil pipeline in retail **Project Reality: BF2 v1.9.0.1** (`PRBF2.exe`, `PRBF2_w32ded.exe`, `rhooks.dll`, `python/game/realityutilities.pyc`, `python/game/realitymemory.pyc`, and all 518 handheld + mounted/vehicle tweaks in `objects_weapons_server.zip`), verified against **OpenBF2** engine source (`Code/BF2/Game/Objects/Weapons/...`) and live dedicated-server + client telemetry on `test_bootcamp`.

---

## 1. Core Engine Formula (`DeviationComp` & `SoldierDeviationComp`)

Refractor 2 registers exactly three concrete deviation components (`ModuleRegistry.cpp:906-908`): **`SoldierDeviationComp`** (infantry firearms), **`SimpleDeviationComp`** (mounted HMGs, RWS, tank coaxials, autocannons, AA, aircraft guns), and **`TargetDeviationComp`** (commander artillery). Every handheld firearm in PR uses `SoldierDeviationComp`.

### 1.1 Exact 30 Hz Per-Tick Composition
`SoldierDeviationComp::updateDeviation(input, movementState, firing)` (`SoldierDeviationComp.cpp:125-292`, retail `PRBF2.exe`) runs **once per 30 Hz simulation tick** (`1/30 s` = `33.33 ms`, skipped during client prediction replay `flags & 4`). It takes **no `dt` parameter** — every `Add` and `Sub` parameter in PR's `.tweak` files is strictly **per 30 Hz tick**:

$$m\_\text{deviation} = \bigl(\text{minDev} + m\_\text{fireDev} + m\_\text{speedDev} + m\_\text{turnDev} + m\_\text{miscDev}\bigr) \times m\_\text{poseMod} \times m\_\text{zoomMod}$$

- **No global ceiling:** `m_deviation` is unclamped (individual accumulators clamp at their own `*DevMax`).
- **`minDev` is scaled by both pose and zoom:** Unlike some shooters with an unscaled base floor, going from Standing Hipfire to Prone ADS scales `minDev` down by `devModLie / devModStand × devModZoom` (e.g., `5.08×` on assault rifles, `8.65×` on modern bolt-action snipers).
- **AI offset:** For AI players only, `m_aiDeviation` is added *after* multiplying by pose/zoom (`SoldierDeviationComp.cpp:277-291`).

### 1.2 Projectile Perturbation Geometry (`DeviationComp::postFire`)
When a shot launches, `GenericFireArm::postFire` (`GenericFireArm.cpp:1525-1567`) invokes **`DeviationComp::postFire`** (`DeviationComp.cpp:75-232`, retail `PRBF2.exe 0x00623770`):

1. **Process-wide Gaussian LUT:** The first `DeviationComp` constructor fills `float g_normalTable[1024]` using `Random::getNormal()` (Marsaglia polar Box-Muller $\mathcal{N}(0,1)$, fixed seed `135150`).
2. **Hard Zero-Deviation Floor (`> 0.01f`):**
   ```cpp
   float deviation = event.dummyProjectile ? m_template->getSubProjectileDev() : m_deviation;
   if (deviation > 0.01f) {
       const int idx = (event.projectileIndex + game->getCurrentInputIndex()) & 0x3FF;
       float devX = deviation * g_normalTable[idx];
       float devY = deviation * g_normalTable[(idx + 1) & 0x3FF];
       ...
       const float velocityScale = firearm()->getVelocity() * 0.01f;
       speed += transform.up    * (velocityScale * devX);
       speed += transform.right * (velocityScale * devY);
   }
   m_fireDeviation = std::min(m_fireDeviation + m_template->getFireDevAdd(),
                              m_template->getFireDevMax());
   ```
3. **Physical units of `m_deviation = D`:**
   - Perturbation is additive tangent-space velocity equal to **$0.01 \cdot D \cdot \mathcal{N}(0,1)$** of muzzle velocity along projectile **Up** and **Right**.
   - Therefore **`D = 1.0`** equals a **$1\sigma$ linear spread of $1.0\text{ cm/m}$** ($\arctan(0.01) \approx 0.573^\circ = 10\text{ mrad}$ per axis).
   - Because Up and Right are independent zero-mean normals, the 2D radial impact distance follows a **Rayleigh distribution**:
     - **$1\sigma$ circle** (radius $1.0 \cdot D\text{ cm/m}$): contains **$1 - e^{-1/2} = 39.3\%$** of shots.
     - **$2\sigma$ circle** (radius $2.0 \cdot D\text{ cm/m}$): contains **$1 - e^{-2} = 86.5\%$** of shots.
     - **$3\sigma$ circle** (radius $3.0 \cdot D\text{ cm/m}$): contains **$1 - e^{-9/2} = 98.9\%$** of shots.
   - **Pre-shot evaluation:** Shot #1 always fires with the **pre-shot** `m_deviation` from tick $T-1$. `m_fireDeviation += fireDevAdd` updates the accumulator *after* Shot #1 launches and only enters `m_deviation` on the next `updateDeviation()` call.

---

## 2. Per-Accumulator Rules & Non-Obvious Engine Quirks

Every accumulator except `speedDev` uses `updateDecayingAccumulator` (`SoldierDeviationComp.cpp:44-63`):

```cpp
void updateDecayingAccumulator(float& value, float addition, float decrement, float maximum) {
    if (addition == 0.0f) {
        value = std::max(0.0f, value - decrement);
    } else if (value >= maximum) {
        // CEILING-PINNING QUIRK: any non-zero addition keeps value pinned at maximum!
        value = std::max(maximum, value - decrement);
    } else {
        value = std::clamp(value + addition - decrement, 0.0f, maximum);
    }
}
```

### 2.1 `fireDev` — Firing Freeze & Burst/Auto Lock
- **Decay gate:** `if (!firing) decayToZero(m_fireDeviation, fireDevSub);` where `firing = (getFireState() != 0)`.
- `SingleFireComp` keeps `m_fireState != 0` for `1800 / RPM` ticks after each shot (`SingleFireComp.cpp:193, 308-356`).
- During **3-round burst** or **full-auto**, `fireComplete()` re-signals `m_signalFire` and `GenericFireArm::handleUpdate` immediately fires the next shot on the same tick, keeping `firing == true` continuously. **`fireDev` decays `0.000` between rounds of a burst or full-auto spray**, only beginning to drain `1800/RPM` ticks *after* the final shot.

### 2.2 `speedDev` — Raw-Input Reading, No Decay While Rising & Diagonal Double Ramp
`SoldierDeviationComp.cpp:166-187` reads raw quantized `PlayerInput` axes **`PIThrottle`** (W/S) and **`PIYaw`** (A/D) — **never physics velocity**:

```cpp
float speedAddition = 0.0f;
if (fabs(throttle) > 0.01f) speedAddition += speedDevAddForward;
if (fabs(yaw)      > 0.01f) speedAddition += speedDevAddStrafe;

if (speedAddition == 0.0f) {
    decayToZero(m_speedDeviation, speedDevSub);
} else if (m_speedDeviation >= speedDevMax) {
    m_speedDeviation = std::max(speedDevMax, m_speedDeviation - speedDevSub);
} else {
    // ASYMMETRY: does NOT subtract speedDevSub while rising!
    m_speedDeviation = std::min(speedDevMax, m_speedDeviation + speedAddition);
}
```

- **Diagonal `W+A` double bloom:** Holding forward + strafe simultaneously satisfies *both* `if` checks, adding `speedDevAddForward + speedDevAddStrafe` every tick. On assault rifles (`0.0168 + 0.0135 = 0.0303/tick` vs pure strafe `0.0135/tick`), moving diagonally builds movement bloom **$2.24\times$ faster** than pure A/D strafing!
- **Sprint / Crouch-walk / ADS-walk / Prone-crawl are identical at the accumulator:** `PISprint` is never read by `SoldierDeviationComp`. Sprinting, walking, crouch-walking, and crawling all add the exact same `speedDevAddForward` per tick (only the outer `poseMod` / `zoomMod` scales the result).
- **Wall-pushing, Sprint+Strafe, and Passenger seats:** Pressing WASD into a wall, holding `A/D` while sprinting (even though `updateSoldierSpeed` zeroes strafe velocity), or pressing WASD while holding a hand weapon in a vehicle passenger seat all add full `speedDev`. Conversely, releasing WASD begins decaying `speedDev` on the very next tick even while character momentum coasts to a stop.
- **Asymmetric micro-step math:** Because `speedDevSub` is *not* subtracted while rising, a 1–2 tick pure strafe tap on an M4A1 adds only `0.0135–0.0270` and drains completely in 1–2 ticks (`33–67 ms`). In stark contrast, **pistols** have `speedDevAdd = speedDevMax = 0.45` and `speedDevSub = 0.0126`, so a single 33 ms WASD tap pins pistol `speedDev` to 100% ceiling for **$1.19\text{ seconds}$**!

### 2.3 `turnDev` — Free Tracking Deadband, Ceiling-Pinning & `mouseSpeedMod` $5\times$ Amplification
`SoldierDeviationComp.cpp:189-196` reads raw `PIMouseLookX` / `PIMouseLookY` **after** `ControlMap` scaling and `0.01` quantization, **before** `phy-soldier-look-factor` (`5.0`) and **before** `Soldier::getMouseSpeedMod()` (`zoom.mouseSpeedMod`):

```cpp
float turnAddition = 0.0f;
if (fabs(mouseY) > 0.01f) turnAddition += fabs(mouseY) * turnDevAddPitch;
if (fabs(mouseX) > 0.01f) turnAddition += fabs(mouseX) * turnDevAddYaw;
updateDecayingAccumulator(m_turnDeviation, turnAddition, turnDevSub, turnDevMax);
```

- **Free below-threshold tracking:** Below `turnDevMax`, `turnDev` adds `turnAddition - turnDevSub`. Any smooth pan with `turnAddition <= turnDevSub` keeps `m_turnDeviation == 0.000` (and even allows existing `turnDev` to decay).
- **Ceiling-pinning bug:** Once `m_turnDeviation >= turnDevMax`, *any* mouse movement above `0.01` (even far below `turnDevSub`) enters `else if (value >= maximum)` and clamps back to `turnDevMax`, locking you at peak turn bloom until your mouse stops completely for at least one tick.
- **Pre-`mouseSpeedMod` $5\times$ inverse penalty (cross-ref [mouse_sensitivity_and_optics.md](mouse_sensitivity_and_optics.md)):** Because PR hex-patched FOV scaling out of `Soldier::getMouseSpeedMod()` (`0x005A61EC`), every weapon with `zoom.mouseSpeedMod 0.2` (**all 20 GPMGs, 28 deployed LMGs, 22 deployed marksman rifles, 12 modern snipers, SMAW, bazookas**) forces **$5\times$ more raw `PIMouseLookX/Y`** per degree of actual camera rotation while ADS — generating **$5\times$ larger `turnAddition`**!
- **Vertical vs. Horizontal Asymmetry × `mouseSpeedMod`:** On GPMGs (`M240B`, `PKM`, `PKP`, `MG3`, `FN MAG`), `turnDevAddPitch = 0.594` vs `turnDevAddYaw = 0.0101` (**$58.8\times$ asymmetry**). Combined with `mouseSpeedMod = 0.2`, adjusting pitch vertically by 1° while ADS on a GPMG generates **$5 \times 58.8 \approx 294\times$ more `turnDev`** than hipfire horizontal turning! Modern snipers have $10\times$ (`Alex`: $15\times$) vertical asymmetry (`50\times`–`75\times` with `mouseSpeedMod 0.2`), and deployed LMGs/marksmen have $3.6\times$–$5.1\times$ vertical asymmetry (`18\times`–`25\times` zoomed).

### 2.4 `miscDev` — Exact Triggers & Non-Triggers
There is **no** `addMiscDeviation()` method in Refractor 2. The **only** engine call passing `movementState = true` is `Soldier::handlePlayerInput` (`Soldier.cpp:4400-4444, 4799`):

```cpp
iw->updateDeviation(filtered, wantsJump || wantsProne);
```

| Action / Event | Adds `miscDev`? | Exact Engine Behavior |
|---|:---:|---|
| **Pressing Jump (`PIAction` / Space)** | **YES** | Fires on *every* tick held (except during swimming or the `1.0 s` post-prone jump lockout `m_poseTimers[1]`), **even if already airborne, crouched, or prone**! |
| **Pressing Prone (`PILie` / Z)** | **YES** | Fires on *every* tick held — **including standing UP from prone**, even when `soldierCanGoProne()` fails (blocked by wall/water), and even while airborne! |
| **Crouch (`PICrouch` / Ctrl) — Stand ↔ Crouch** | **NO** | Zero `miscDev`. Instant `-25.4%` cone reduction (`1.523× → 1.136×`) on assault rifles once pose completes. |
| **Prone → Crouch (`PICrouch` / Ctrl) Get-Up** | **NO** | Sets `wantsProne = false`! Avoids the entire `+10.56` (`5.00 s`) get-up penalty triggered by pressing `Z`! |
| **Walking/Falling off a ledge (without Space)** | **NO** | Zero `miscDev`. While airborne (`!response->m_byteFA`), `m_poseModifier` temporarily switches to `devModStand`, restoring on touchdown (`SoldierDeviationComp.cpp:207-220`). |
| **Sprinting, Reloading, Ladders, Stamina, Damage / Hit Flinch / Suppression Blur** | **NO** | Never touches any deviation component. Reloading only calls `changeZoom(0, false)` (removes `devModZoom`), while `fireDev` continues decaying normally. Stamina and suppression blur have **zero** effect on weapon deviation. |

---

## 3. Server-Side `DeviationOnSwitch` & Client-vs-Server Desync

A critical PR-specific layer exists **outside the C++ engine** inside PR's server Python (**`mods/pr/python/game/realityutilities.pyc`**, initialized by `realityinit.pyc`, using memory structs in `realitymemory.pyc` / `_realitymemory.pyd`).

### 3.1 How `DeviationOnSwitch` Works (`realityutilities.pyc`, lines 111–165)
On **every dedicated server** (`not rmemory.isWindowsListenServer`), PR registers a `PlayerChangeWeapon` handler with `switchMiscDevMod = 1.0` and `maxSwitchSpeedDevSettle = 0` (the speed-transfer block is disabled):

```python
# Decompiled from realityutilities.pyc (DeviationOnSwitch.playerChangeWeapon)
if not rmemory.isWindowsListenServer:
    newDevComp = rmemory.getWeaponsDeviationComponent(newWeapon)
    if newDevComp is not None and cls.switchMiscDevMod > 0:
        newDevComp.deviationPenaltyMisc = cls.switchMiscDevMod * newDevComp.template.contents.MiscDeviationMax
```

### 3.2 Live Retail Proof of Client-vs-Server Desync (`PRBF2_w32ded.exe` + `PRBF2.exe`)
Because `SoldierDeviationComp` runtime accumulators are **not replicated from server to client**, and **`PRBF2.exe` + `rhooks.dll` do NOT run `DeviationOnSwitch`**, every weapon switch (and initial spawn!) creates a massive **invisible server-only deviation desync**:

- **Live dedicated-server measurement (`test_bootcamp gpm_cq 64`, `isWinListen=False`, `switchMod=1.0`):**
  - On spawn (`old=None → new=usrif_m4scope`): server sets **`srv_misc = 10.5600`** (`srv_dev = 15.9323`); client reads **`0.000`**.
  - On **Knife → Prone → M4A1** (`old=kni_knife → new=usrif_m4scope`): server immediately writes **`srv_misc = 10.5600`** (`srv_dev = 11.2992`, `±4.5 m` 1σ at 40 m!) AND preserves frozen **`srv_fire = 0.8552`** from before stowing; client reads **`misc_dev = 0.000`**!
  - On **M4A1 → M92FS Pistol** (`old=usrif_m4scope → new=uspis_92fs`): server immediately writes **`srv_misc = 10.8000`** (`srv_dev = 11.3400`); client reads **`misc_dev = 0.000`**!
  - On **M4A1 → Mossberg 590** (`old=usrif_m4scope → new=ussht_mossberg590`): server immediately writes **`srv_misc = 14.4000`** (`srv_dev = 22.0320`)!

During the weapon's draw animation (`ObjectTemplate.delayToUse`), `Soldier::handlePlayerInput` *does* tick `updateDeviation` and drain `miscDev` at `miscDevSub/tick`. The **invisible post-draw server desync window** where you can already aim & fire with a lying `0.000` client crosshair/tracers while the server sprays wild shots is $\max(0,\; T_{\text{miscSettle}} - \text{delayToUse})$:

| Weapon Drawn | `delayToUse` | Server `miscMax` (`5.00 s` settle) | **Hidden Server Desync AFTER Draw Finishes** |
|---|---:|---:|---:|
| **All Pistols (`M92FS`, `Glock 17`, `1911`, `Makarov`)** | `1.20 s` | `10.80` (`5.00 s`) | **`3.80 s`** (worst in PR!) |
| **M249 SAW / C9 / Minimi Deployed Bipod (Slot 4)** | `1.80 s` | `10.56` (`5.00 s`) | **`3.20 s`** |
| **SKS (`insrg_simonov`)** | `2.20 s` | `10.56` (`5.00 s`) | **`2.80 s`** |
| **Bolt-Action Snipers (`M24`, `M40A3`, `SVD Deployed`)** | `2.30 s` | `6.00` / `9.36` (`5.00 s`) | **`2.70 s`** |
| **Shotguns (`Benelli M4 / Slug`, `Mossberg 590`)** | `2.50–2.70 s` | `14.40` (`5.00 s`) | **`2.30–2.50 s`** *(buckshot pellets 1–8 immune; slug NOT immune!)* |
| **Assault Rifles / Carbines (`M4A1`, `AK-74M`, `FAL`)** | `2.65–2.90 s` | `10.56` (`5.00 s`) | **`2.10–2.35 s`** |
| **GPMGs (`M240B`, `MG3`, `PKM`)** | `3.80–4.50 s` | `10.56` (`5.00 s`) | **`0.50–1.20 s`** |
| **AT4 (`5.40 s`), M72 (`6.50 s`), NLAW (`6.50 s`), Stinger (`5.20 s`)** | `5.20–6.50 s` | `16–2000` (`3.33–4.44 s`) | **`0.00 s`** (draw animation outlasts full settle!) |

> [!WARNING]
> **"Knife Prone-Swap Bypass" Myth Busted (MP vs. SP):** Because `Soldier::handlePlayerInput` only passes `wantsProne` to `getActiveWeapon(0)`, swapping to knife → going prone → drawing rifle looks like `miscDev = 0.000` on the **client** (and actually works on local Windows listen servers where `isWindowsListenServer == True`). On **every real multiplayer dedicated server**, swapping back from knife to rifle triggers `DeviationOnSwitch`, **restarting the full 5.00 s server `miscDev` timer later than if you had simply gone prone with your rifle out**, while simultaneously hiding it from your client reticle and tracers! By contrast, **Prone → Crouch (`Ctrl`)** never switches weapons and has **zero `miscDev` on both client and server**.

---

## 4. Shipped Engine Bugs, Hard Thresholds & Hidden Mechanics

### 4.1 The `<= 0.01f` Zero-Deviation Laser Cliff (`DeviationComp.cpp:121`)
`DeviationComp::postFire` completely skips Gaussian perturbation whenever `m_deviation <= 0.01f`:

- **Modern bolt-action snipers** (`M24`, `M40A3`, `L115A3`, `AWM`, `SV-98`, `C14`, `FR-F2`, `G22`, `TRG-22`, `SSG-P1`: `minDev = 0.040`, `devModZoom = 0.20`):
  - Standing ADS: `0.040 × 1.73 × 0.20 = 0.0138` (`> 0.01` → Gaussian spread active).
  - Crouching ADS: `0.040 × 1.41 × 0.20 = 0.0113` (`> 0.01` → Gaussian spread active).
  - **Prone ADS:** `0.040 × 1.00 × 0.20 = 0.0080` (**`<= 0.01f` → literal `0.000°` zero deviation!**).
  - Verified live on retail `PRBF2.exe` (`ussni_m24` at 40.2 m): Stand `(-0.33, -1.36) cm`, Crouch `(-0.26, +0.15) cm`, **Prone `(+0.00, +0.00) cm`!**
- **Polish `plsni_alex`** (`minDev = 0.045`, `Z = 0.20`): despite `12.5%` higher `minDev`, Prone ADS is `0.0090 <= 0.01f`, so it **still hits the exact `0.000°` laser cliff when prone**!
- **Falklands `gbsni_l42a1`** (`minDev = 0.040`, `Z = 0.30`): Prone ADS is `0.0120 > 0.01f`, so it **never** reaches the zero-deviation floor (though it gains a fast `0.4 s` `zoomDelay` instead of `1.5 s`!).
- No other infantry firearm in PR drops `<= 0.01f` (closest non-sniper is Deployed Battle DMR prone ADS at `0.055 × 0.30 = 0.0165`).

### 4.2 The Shipped Buckshot `subProjectileDev` Bug (`DeviationComp.cpp:96, 166-195`, `PRBF2.exe 0x006237C5`)
For any `batchSize > 1` weapon (all 9-pellet buckshot shotguns: `Mossberg 590`, `Benelli M4 / L128A1`, `Norinco 982`, `Remington 870`, `Saiga-12`, `M79 Buck`):

1. **8 of 9 pellets (89% of the blast) are 100% immune to `m_deviation`:** `FireComp::launchProjectile` marks pellet `i = 0` as `dummy = false` and pellets `i = 1..8` as `dummy = true`. In `postFire`, `dummy == true` selects `subProjectileDev` (`1.0`) and **writes** `m_cachedDeviationX/Y` without ever reading `m_deviation`! Jumping, sprinting, moving, turning, `fireDev`, `DeviationOnSwitch`, hipfire vs ADS, and stance have **zero effect on pellets 1–8** — they always fire centered on the exact aimpoint with fixed `subProjectileDev = 1.0`. **Verified live on retail `PRBF2.exe` (`ussht_mossberg590` post-jump at `m_deviation = 16.56`, `miscDev = 10.56`):** Pellet 0 flew **`(+588.4, +624.3) cm` (`8.58 m` off-target)**, while all 8 remaining pellets (`#1–#8`) landed within `37 cm` of dead center (`-34.8` to `+36.6 cm`), scoring **5 direct torso/head bullseyes at 40.2 m**!
2. **Pellet 0 inherits a ghost offset from the previous shot:** `dummy == false` uses `m_deviation` and **adds `m_cachedDeviationX/Y`** — which still holds **pellet 8's random offset from the previous blast**! Verified live on `Mossberg 590`: Blast #2's last pellet landed `(+6.4, -47.6) cm`, and Blast #3's Pellet 0 (in tight ADS `dev = 0.216`) landed `(+6.2, -61.6) cm` (`7.2σ` low).
3. **Axis correlation between consecutive pellets:** Because `idx = (projectileIndex + currentInputIndex) & 0x3FF` reads `g_normalTable[idx]` (Up) and `g_normalTable[idx + 1]` (Right), every pellet's vertical offset equals the previous pellet's horizontal offset (`up[i+1] == right[i]`, verified verbatim to `0.1 cm` in live `deviation_shots.csv`!).
4. **`fireDevAdd` runs 9× per blast:** Lines 211–228 are outside `if (!dummy)`, so one buckshot blast adds `9 × 0.84` (immediately pinning `fireDevMax = 1.68`), though again only Pellet 0 of the next blast feels it.

### 4.3 `DefaultZoomComp::busy()` vs. Tick-1 `setZoom(1)`
Pressing RMB sets `m_currentZoom = 1` immediately and `GenericFireArm::handleUpdate` pushes `m_deviationComp->setZoom(1)` on the **same tick**, dropping `m_deviation` (and the client HUD crosshair) by `devModZoom` (`0.30×` / `0.20×` / `0.10×`) on **Tick +1** — well before `zoomDelay` (`0.40 s`–`1.50 s`) finishes animating the optic. **However**, `DefaultZoomComp::busy()` (`DefaultZoomComp.cpp:224-230`) returns `true` until `m_changeTick + int(zoomDelay * 30) <= now`, blocking `GenericFireArm::doFire()` for the full `zoomDelay`. Verified live: RMB at tick 40 blocked firing until tick `53` on M4A1 (`+12 + 1`) and tick `86` on M24 (`+45 + 1`).

### 4.4 Frozen Stowed Accumulators & 1-Tick Stale `m_zoomed`
`GenericFireArm::disableWeapon()` (`GenericFireArm.cpp:1728-1780`) never calls `m_deviationComp->disable()`, and `SoldierDeviationComp::disable()`/`reset()` only clear `m_zoomed = false`. All 4 accumulators (`fireDev`, `speedDev`, `turnDev`, `miscDev`) remain **frozen** while a weapon is stowed (verified live: M4A1 retained `srv_fire = 0.8552` across a knife swap!). If stowed while zoomed, `m_deviationComp->m_zoomed` stays `true` for 1 tick on re-draw until Step 3 `handleUpdate` syncs `setZoom(0)`.

---

## 5. Complete 518-Weapon Retail Audit & Notable Quirks

All 518 handheld firearms (723 total handheld templates including grenades/melee/UGLs, mapped across all **32 retail PR nations**) resolve through **`weapons/common/deviation.con`** into **105 archetype signatures** — with literally only one direct `ObjectTemplate.deviation.*` override in the entire handheld directory (`fusrodah`, the Easter-egg shout weapon).

### 5.1 Master Infantry Reference Table

| Archetype / Example Weapons | `minDev` | Pose (`S/C/L`) | `zoomMod` | Hip Stand | ADS Stand | ADS Crouch | ADS Prone | `fireAdd` / `Max` (`1-sh` Reset) | `turn` `P/Y` Ratio | `mouseSpeedMod` | `zoomDelay` |
|---|---:|---|---:|---:|---:|---:|---:|---|---:|---:|---:|
| **Carbine** (`M4A1`, `C8A3`, `G36K`, `L22A2`, `Galil SAR`) | `0.255` | `1.52/1.14/1.00` | `0.30` | `0.389` | `0.117` | `0.087` | `0.077` | `0.484 / 1.012` (**`0.72 s`**) | `0.75×` | `1.0` | `0.40 s` |
| **Standard AR** (`M16A4`, `AK-74M`, `C7`, `G36`, `Beryl`) | `0.246` | `1.52/1.14/1.00` | `0.30` | `0.375` | `0.113` | `0.084` | `0.074` | `0.572 / 1.056` (`0.85 s`) | `0.75×` | `1.0` | `0.40 s` |
| **Bullpup AR** (`L85A2`, `FAMAS`, `QBZ-95`, `TAR-21`) | `0.242` | `1.52/1.14/1.00` | `0.30` | `0.368` | `0.111` | `0.083` | `0.073` | `0.572 / 1.056` (`0.85 s`) | `0.75×` | `1.0` | `0.40 s` |
| **Battle Rifle** (`FN FAL`, `G3A3`, `L1A1`, `M14 iron`) | `0.238` | `1.52/1.14/1.00` | `0.30` | `0.362` | `0.109` | `0.081` | `0.071` | `0.616 / 1.056` (`0.92 s`) | `0.75×` | `1.0` | `0.40 s` |
| **Fast-Reset SMG** (`MP5A3`, `MP40`) | `0.360` | `1.33/1.11/1.00` | `0.40` | `0.480` | `0.192` | `0.160` | `0.144` | `0.495 / 0.945` (**`0.44 s`**) | `0.75×` | `1.0` | `0.40 s` |
| **PDW** (`AKS-74U`, `Mini-Beryl`, `MP7A1`) | `0.315–0.324` | `1.33/1.11/1.00` | **`0.50`** | `0.420–0.432` | `0.210–0.216` | `0.175–0.180` | `0.158–0.162` | `0.495 / 0.855` (**`0.46 s`**) | `0.75×` | `1.0` | `0.40 s` |
| **Legacy SMG** (`Thompson`, `PPSh-41`, `M3`, `Sterling`, `MAT-49`) | `0.378` | `1.33/1.11/1.00` | `0.40` | `0.504` | `0.202` | `0.168` | `0.151` | **`1.100 / 1.100` (`1.93 s`!)** | `0.75×` | `1.0` | `0.40 s` |
| **Bolt-Action / SKS** (`K98`, `Enfield`, `Mosin`, **`SKS`**) | `0.264–0.273` | `1.57/1.14/1.00` | `0.30` | `0.414–0.428` | `0.124–0.128` | `0.090–0.093` | `0.079–0.082` | **`0.818 / 0.818` (`2.35 s`!)** | `0.75–1.0×` | `1.0` | `0.35–0.40 s` |
| **LMG Undeployed** (`M249`, `C9`, `RPK-74M`, `MG4`, `Negev`) | `0.385–0.392` | `1.64/1.29/1.00` | `0.30` | `0.633–0.644` | `0.190–0.193` | `0.149–0.151` | `0.115–0.118` | `0.576 / 1.120` (`0.86 s`) | `0.75×` | `1.0` | `0.60 s` |
| **LMG Bipod Deployed** (`M249/C9/RPK-74M Deployed`) | `0.138–0.152` | `1.79/1.26/1.00` | `0.30` | `0.246–0.272` | `0.074–0.082` | `0.052–0.058` | `0.041–0.046` | **`0.135 / 0.607` (`0.15 s`!)** | **`4.5–4.6×`** | **`0.2`** | `1.50 s` |
| **GPMG** (`M240B`, `PKM`, `PKP`, `MG3`, `FN MAG`, `C6`, `M60`) | `0.120` | `2.00/1.38/1.00` | `0.30` | `0.240` | `0.072` | `0.050` | `0.036` | **`0.180 / 0.631` (`0.21 s`!)** | **`58.8×`!** | **`0.2`** | `1.50 s` |
| **Marksman Undeployed** (`M14 EBR`, `HK417`, `SVD`, `Mk12`) | `0.238–0.246` | `1.56/1.14/1.00` | `0.30` | `0.370–0.384` | `0.111–0.115` | `0.081–0.084` | `0.071–0.074` | `0.572 / 1.056` (`0.90 s`) | `0.78×` | `1.0` | `0.40 s` |
| **Marksman Deployed** (`M14 EBR`, `FR HK417`, `AR-10T`, `G3SG1`) | **`0.055`** | `1.67/1.28/1.00` | `0.30` | `0.091` | `0.027` | `0.021` | `0.016` | `0.616 / 1.232` (**`0.33 s`**) | **`4.1×`** | **`0.2`** | `1.50 s` |
| **Modern Sniper** (`M24`, `M40A3`, `L115A3`, `SV-98`, `G22`, `C14`) | **`0.040`** | `1.73/1.41/1.00` | **`0.20`** | `0.069` | `0.0138` | `0.0113` | **`0.0080` (`0°`!)** | `1.200 / 1.800` (`4.82 s`) | **`10.0×`** | **`0.2`** | `1.50 s` |
| **Polish Sniper (`plsni_alex`)** | `0.045` | `1.73/1.41/1.00` | `0.20` | `0.078` | `0.0156` | `0.0127` | **`0.0090` (`0°`!)** | `1.200 / 1.800` (`4.82 s`) | **`15.0×`** | **`0.2`** | `1.50 s` |
| **Falklands Sniper (`gbsni_l42a1`)** | `0.040` | `1.73/1.41/1.00` | **`0.30`** | `0.069` | `0.0208` | `0.0169` | **`0.0120`** *(no 0°)* | `1.200 / 1.800` (`4.82 s`) | `10.0×` | `0.4` | **`0.40 s`** |
| **All 13 Pistols** (`M92FS`, `Glock 17`, `1911`, `Makarov`, `TT-33`) | `0.900` | `1.22/1.06/1.00` | **`0.21`** | `1.100` | `0.231` | `0.200` | `0.189` | `0.360 / 0.360` (**`0.42 s`**) | `1.0×` | `1.0` | `0.25 s` |
| **Buckshot Shotguns** (`Mossberg 590`, `Benelli M4`, `Saiga-12`) | `0.480` | **`1.50/1.00/1.17`** | `0.30` | `0.720` | `0.216` | **`0.144`** | **`0.168`** *(worse!)* | `0.840 / 1.680` (`1.01 s`, `sub=1.0`) | `1.0×` | `1.0` | `0.40 s` |
| **Slug Shotgun (`gbsht_l128a1slug`)** | `0.240` | **`1.50/1.00/1.17`** | `0.30` | `0.360` | **`0.108`** | **`0.072`** | `0.084` | **`0.120 / 0.120` (`0.56 s`!)** | `1.0×` | `1.0` | `0.40 s` |
| **LAT / SMAW** (`AT4`, `M72`, `RPG-26`, `PzF3`, `SMAW`, `RPG-29`) | `2.500` | `1.33/1.11/1.00` | **`0.10`** | `3.333` | `0.333` | `0.278` | `0.250` | `0 / 0` | `1.0×` | `0.5 / 0.2` | `1.2–1.5 s` |
| **HAT** (`NLAW`, `Eryx`, `Spike`, `Predator`) | `0.080` | `1.33/1.11/1.00` | **`1.00`** | **`0.107`** | `0.107` | `0.089` | `0.080` | `0 / 0` | `1.0×` | `0.2` | `1.50 s` |
| **MANPADS** (`Stinger`, `SA-7`, `Grom`, `QW-2`, `Blowpipe`) | `100.0` | **`1.00/1.00/40.0`** | **`0.01`** | `100.0` | `1.000` | `1.000` | **`40.0`** *(anti-prone!)* | `0 / 0` | `1.0×` | `1.0` | `1.50 s` |

### 5.2 Top Hidden Weapon Quirks & Faction Outliers Found
1. **SMGs do NOT beat Carbines in standing hipfire:** `M4A1` standing hipfire (`0.389`) is tighter than `MP5A3` (`0.480`), `MP7A1` (`0.432`), and `AKS-74U` (`0.420`)! SMGs only win on **movement decay** (`2.20 s` vs `3.71 s`) and **`fireDev` reset** (`0.44–0.46 s` vs `0.72 s`), while PDWs pay a steep `devModZoom = 0.50` penalty in ADS (`0.210–0.216`, nearly `2×` wider than `M4A1` `0.117`).
2. **4.4× Legacy SMG Trap:** `Thompson`, `PPSh-41`, `PPD-40`, `M3 Grease Gun`, `Sterling`, `MAT-49`, and `PPS-43` peg `fireDevMax = 1.100` on **Shot #1** and take **`1.93 s`** to reset — `4.4×` slower than `MP5A3` / `MP40` (`0.44 s`)!
3. **SKS Semi-Auto Bolt-Action Reset Bug (`insrg_simonov`):** Shares the bolt-action `fireDev` profile (`0.818 / 0.818`, **`2.35 s`** reset) — nearly **`3×` slower** than an AK-74M or FN FAL (`0.85–0.92 s`)! Similarly, Vietnam's **`usrif_m14_wood_vn`** uses sniper `fireDev` (`1.20 / 2.40`, **`4.82 s`** reset per shot!).
4. **Shotgun & WWII Anti-Tank Rifle Prone Penalty:** Every shotgun has `devModLie (1.167×) > devModCrouch (1.000×)` — **crouching is 16.7% tighter than going prone**! Worse, WWII anti-tank rifles **`rurif_ptrs41`** and **`gerrif_pzb784`** have `onlyFireWhenProne 1` + `onlyZoomWhenProne 1` while including `"shotgun" "semiauto" "buck"` — forcing them into the single worst stance multiplier (`1.167×`) with `minDev = 0.480`!
5. **`gbsht_l128a1slug` (Benelli M4 Slug) Zero-Bloom Laser:** Standing ADS `0.108` (tighter than an M4A1!), `fireDevMax = 0.120` (**`8.8×` smaller bloom ceiling** than rifles), and `0.56 s` reset — practically zero follow-up spread.
6. **Suppressed Marksman Penalty & Dutch/French HK417 Asymmetry:** Suppressors on Marksman rifles worsen `minDev` by **+49% to +58%** deployed (`nlrif_hk417supdeployed` `0.082` vs `0.055`, `usrif_mk12sprsupdeployed` `0.098` vs `0.062`). Furthermore, Dutch **`nlrif_hk417deployed`** includes `"marksman" "deployed" "standard"` (`minDev = 0.062`, `0.25 s` fire reset) while French **`frrif_hk417deployed`** includes `"marksman" "deployed" "battle"` (`minDev = 0.055`, `0.33 s` reset).
7. **Undeployed `mouseSpeedMod` Oddities:** `insrg_rpk` (undeployed) carries `mouseSpeedMod = 0.6` (`1.67×` turnDev amp), and `usrif_m14_wood` (undeployed) carries `mouseSpeedMod = 0.4` (`2.5×` turnDev amp).
8. **HAT Hipfire vs. LAT ADS:** Heavy AT (`NLAW`, `Eryx`, `Spike`, `Predator`) has `devModZoom = 1.00` and `minDev = 0.080` — hipfire (`0.107`) is **identical to ADS** and `31×` tighter than LAT hipfire (`3.333`). Conversely, LAT/SMAW (`Z = 0.10`) shrinks `10×` in ADS, and MANPADS (`Z = 0.01`, `devModLie = 40.0`) shrinks `100×` in ADS and blows out `40×` if prone.
9. **Mounted / Vehicle Weapons (`SimpleDeviationComp`):** Driven by `PlayerControlObject::handlePlayerInput` (`movementState = false`), ignoring movement, turning, pose, and zoom entirely (`m_deviation = minDev + fireDev`). Examples: Mounted/RWS `.50 cal M2HB` / `Kord` / `KPVT` (`minDev = 0.024`, `fMax = 0.048`, `fAdd = 0.006`, `fSub = 0.012`), `M240B`/`MG3` coaxial/RWS (`minDev = 0.036`, `fMax = 0.072`), `25mm M242 AP` (`minDev = 0.017`), `30mm 2A42 AP` (`minDev = 0.035`), `120/125mm tank shells` (`minDev = 0.03–0.04`).

### 5.3 Cross-Nation Weapon Asymmetries (All 32 PR Factions) & Live Non-US Proofs

Cross-joining all 32 factions in `factions_server.zip` + `objects_common_server.zip` against `objects_weapons_server.zip` reveals major nation-by-nation asymmetries in deviation archetypes, `turnDev`, `zoomDelay`, `delayToUse` (server switch desync), and recoil:

- **WW2 SMG 4.4× Faction Reset Split (`WW2GER` vs. `WW2RUS`/`WW2USA`/`GB82`/`ARG82`/`VNNVA`):** German **`gerrif_mp40`** includes `smg standard mp5a3` (`adsS = 0.192`, **`0.44 s`** single-shot reset), whereas Allied/Insurgent **`insrg_ppsh41`**, **`rurif_ppd40`**, **`usrif_thompson`**, **`usrif_greasegun`**, **`gbrif_sterling`**, **`argrif_ml63`**, and **`vnrif_mat49`** all pay **`1.93 s`** reset (`fireDevAdd = fireDevMax = 1.100`). Meanwhile, sawed-off bolt-action **`vnrif_nagant_obrez`** (`chinsurgent` Officer) runs the **Skorpion PDW** profile (`adsS = 0.240`, `1.32 s` reset)!
- **Same MG3 Gun, Two Opposite `turnDev` Models (`MEC Support` vs. `GER`/`MEC MG`):** MEC's Support MG3 (**`meclmg_mg3elcandeployed`**) uses `lmg deployed longbarrel` (`tPitch = 0.396`, `tYaw = 0.088`, `4.5×` ratio, `fR = 0.15 s`), whereas GER/MEC's GPMG MG3 (**`germmg_mg3`**, **`mecmmg_mg3elcan`**) uses `gpmg mg3` (`tPitch = 0.594`, `tYaw = 0.0101`, `58.8×` ratio, `fR = 0.21 s`). Result: GPMG MG3 enjoys **`8.7×` cheaper (virtually free) horizontal sweeping** but `1.5×` harsher vertical turn bloom! Similarly, WW2 **`gerlmg_mg34`** (`WW2GER`) and **`ushmg_m1919a6`** (`WW2USA`) use `lmg deployed longbarrel`, while **`germmg_mg42`** and **`vnmmg_dp27`** (`WW2RUS`) use `gpmg`.
- **Eastern Long-Barrel LMG vs. Western Medium-Barrel LMG:** **`RU`** (`RPK-74M`), **`CH`** (`QBB-95`), **`GB82`** (`L4 Bren`), **`ARG82`** (`FMAP`), and Insurgent/NVA **`RPK`** use `lmg longbarrel` (**`0.0739`** deployed stand, **`0.40 s`** undeployed `zoomDelay`), beating Western `lmg mediumbarrel` (**`M249`/`C9`/`Minimi`/`MG4`/`Negev`**: **`0.0816`** deployed stand = `+10.4%` wider, **`0.60 s`** undeployed `zoomDelay`).
- **Marksman Tiering Across Nations:** Deployed Standing ADS spans nearly **`1.8×`** across factions:
  1. **Battle DMR (`0.0273`, `fR = 0.33 s`):** `USA` (`M14 EBR`), `FR` (`HK417`), `CF` (`AR-10T`), `MEC` (`G3SG1`). *(Quirk: Canada's `cfrif_ar10telcan` uses `standard` undeployed `0.1151` but `battle` deployed `0.0273`!)*
  2. **Standard DMR (`0.0312`, `fR = 0.25 s`):** `RU`/`PL`/`SAF`/Insurgents (`SVD`), `US` (`Mk12`), `IDF` (`M16A2 DMR`), **`NL` & `GER` (`nlrif_hk417`)**.
  3. **Bullpup DMR (`0.0351`, `fR = 0.25 s`, `5.1×` vert turn):** `GB` (`L86A2`), `CH` (`QBU-88`), `IDF` (`TAR-21S`).
  4. **Carbine / Suppressed DMR (`0.0410–0.0490`):** `HAMAS` (`idfrif_m4acog` `0.0410`), `NL` (`nlrif_hk417sup` `0.0410`), `US` (`usrif_mk12sprsup` `0.0490`). `GB82` Marksman (`gbrif_l1a1suit`) has **no deployed bipod mode** (`0.1085` battle AR).
- **Sniper Split Across Nations & Eras:**
  - **Modern `<= 0.01f` Zero-Dev Prone Club (`0.0080`–`0.0090`, `zD = 1.50 s`, `ms = 0.20`):** `USA`/`IDF` (`M24`), `US` (`M40A3`), `GB` (`L115A3`), `NL` (`AWM`), `RU`/`CH`/`SAF` (`SV-98`), `CF` (`C14`), `FR` (`FR-F2`), `GER` (`G22`), `MEC`/`CHinsurgent` (`SSG-P1`), `PL` (`TRG-22` & `Alex`). Notice **`delayToUse` server switch desync** varies wildly: **`PL plsni_alex`** (`5.83 s` → **`0.00 s` post-draw desync**, `15×` vert turn!), `SV-98`/`L115A3`/`AWM`/`G22`/`C14` (`3.85–3.90 s` → `1.10 s` desync), `FR-F2` (`3.00 s` → `2.00 s`), `M24`/`M40A3`/`SSG-P1`/`TRG-22` (`2.30 s` → **`2.70 s` desync**!).
  - **Falklands `GB82 gbsni_l42a1`:** Fast `0.40 s` `zoomDelay` + `ms = 0.40` + `10×` vert turn, prone `0.0120 > 0.01f` (never zero-dev).
  - **WW2 / Historical (`K98 ZF39`, `Enfield No.4`, `Mosin M91/30 PU`):** Fast `0.40 s` ADS, `ms = 0.40`, **`1.0×` turn ratio** (no vertical explosion!), but wide prone `0.0240` (`3×` wider than modern snipers). Vietnam **`usrif_m14_wood_vn`** is widest at `0.0360` prone with `4.82 s` sniper reset.
- **Fast-ADS & Divergent-Draw Sidearms:** **`insrg_browninghipower`** (`ARG82`, `ARF`, `SAF`, `MEInsurgent`) has **`zoomDelay = 0.05 s`** (`5×` faster ADS than modern pistols' `0.25 s`), and WW2 **`gerpis_p38`** has **`0.10 s`** (`2.5×` faster). Meanwhile, WW2 **`rupis_tt33`** (`WW2RUS`) and **`uspis_colt1911`** (`WW2USA`/`VN`) have `delayToUse = 3.25 s` (`1.75 s` server switch desync), while Insurgent **`vnpis_tt33`** and **`uspis_colt1911_twohands_idx3`** draw in `1.20 s` (`3.80 s` hidden server desync!).
- **Zero-Desync Heavy Weapons & Rapid-Fire GPMGs:** Vietnam **`usmmg_m60`** (`5.35 s`), WW2 **`uslmg_m1918` BAR** (`5.65 s`), and WW2 **`gerlmg_fg42`** (`6.50 s`) outlast the `5.00 s` server `DeviationOnSwitch` timer (`0.00 s` post-draw desync). Poland's **`plmg_ukm2000`** fires at **`900 RPM`** (like `MG3`/`MG42`, vs `600 RPM` on `PKM`/`PKP`/`M240B`) with `4.50 s` draw (`0.50 s` desync).

#### Live Multi-Nation Telemetry Verification (`test_bootcamp` Patched Map Config)

| Nation & Kit | Weapon Tested | Live Measured Proof (`deviation_shots.csv` + `deviation_trace.csv` @ 40.2 m) |
|---|---|---|
| **`GB` (`gb_specialist_alt`)** | `gbsht_l128a1slug` | Stand ADS **`0.1080`** → Crouch ADS **`0.0720` (tightest!)** → Prone ADS **`0.0840` (`+16.7%` worse!)**; follow-up `fireDev = 0.098` |
| **`PL` (`pl_sniper`)** | `plsni_alex` | Stand `0.0156`, Crouch `0.0127`, **Prone `0.0090 <= 0.01f` → exact `(+0.00, +0.00) cm`!** Turn test: horiz `0.000` vs vert `0.800` MAX |
| **`GB82` (`gb82_sniper`)** | `gbsni_l42a1` | Stand `0.0208`, Crouch `0.0169`, **Prone `0.0120 > 0.01f` → `(-0.57, +0.44) cm` (retains Gaussian spread!)** |
| **`WW2RUS` (`ww2rus_riflemanat`)** | `rurif_ptrs41` | Forced prone (`pose=2`), yet `poseMod = 1.1667` (`shotgun semiauto buck`) → **`dev = 0.1680`** (`21×` wider than prone sniper!) |
| **`MEC` (`mec_support`)** | `meclmg_mg3elcandeployed` | `lmg deployed longbarrel`: `1.5°/t` horiz sweep pegs **`turnDev = 2.280 MAX`** (`yawAdd = 0.088`), Shot #2 post-vert `dev = 0.1425` |
| **`GER` (`ger_mg`)** | `germmg_mg3` | `gpmg mg3`: same `1.5°/t` horiz sweep = **`0.0000` FREE** (`yawAdd = 0.0101`), vert sweep = `2.280 MAX`, Shot #2 post-vert `dev = 0.2466` |
| **`WW2GER` (`ww2ger_officer`)** | `gerrif_mp40` | Paced `1.07 s` 1-taps: `fireDevPre = [0, 0, 0, 0]` (`dev = 0.1920`); full post-spam decay = **`1.00 s`** |
| **`WW2RUS` (`ww2rus_assault`)** | `insrg_ppsh41` | Same `1.07 s` 1-taps: `fireDevPre = [0, 0.549, 0.549, 0.549]` (**`dev = 0.4944`, `2.58×` wider!**); full decay = **`2.00 s`** |

---

## 6. Recoil × Deviation Interaction

While `RecoilComp` is often treated as cosmetic compared to deviation, four verified engine interactions directly affect shooting accuracy:

### 6.1 Exact Tick Execution Order (`GameClient.cpp:604`, `GameServer.cpp:3592`)
Every 30 Hz tick $T$ executes in strict sequence:
1. **Step 1 (`checkPlayerTriggers`):** Shot #1 (and all semi-auto taps) launches from the **pre-recoil** camera → **`m_deviationComp->postFire()`** applies tick $T-1$'s `m_deviation` and increments `m_fireDeviation` → **`m_recoilComp->postFire()`** samples `(m_pitchRecoil, m_yawRecoil)` and stamps `m_recoilTicks[idx] = T`. **Shot #1 has zero recoil before bullet spawn.**
2. **Step 2 (`Soldier::handlePlayerInput`):** Applies `getPitchRecoil()` / `getYawRecoil()` (`elapsed = 0`, peak kick!) to the soldier's true camera aim (`m_lookUpDownAngle` / `m_lookLeftRightAngle`), then calls `iw->updateDeviation(filtered, ...)` with the **unmodified** `filtered` player input.
3. **Step 3 (`GenericFireArm::handleUpdate`):** Full-auto and burst **Shot #2+** fire here from the **already-recoiled** camera with the updated `m_deviation`.

### 6.2 Three Engine Revelations & Shipped `SoldierBasedRecoilComp` Bugs
1. **Myth Busted — Recoil NEVER feeds into `turnDev`:** `Soldier::handlePlayerInput` adds recoil to local `lookX`/`lookY` *without* mutating `filtered`. Only your own manual mouse counter-pull adds `turnDev`.
   - **Critical GPMG / Deployed LMG Consequence:** All 20 GPMGs (`zMod = 0.025`, `40×` smaller ADS recoil!) and all 28 Deployed LMGs (`zMod = 0.03`, `33×` smaller!) use symmetric oscillating recoil (`up = ±1.85`, `goBackOnRecoil = 1`). **Pulling your mouse down vertically to "control recoil" on an ADS GPMG or deployed LMG triggers the `5× mouseSpeedMod × 4.5–59× pitchAdd` vertical `turnDev` explosion for virtually zero recoil benefit** — keep your vertical hand motionless and let `goBackOnRecoil` work!
2. **Shipped Bug #1 — `goBackOnRecoil` Off-by-One (`SoldierBasedRecoilComp.cpp:253`):** `if (elapsed >= vec.size() - 1) return 0.0f;` skips vector index `0`, which is the **single largest positive recovery frame** of `m_recoilGraphGoBack`! Even single shots with `goBackOnRecoil = 1` never fully return to their pre-shot pitch. Furthermore, firing Shot #2 before Shot #1 finishes overwrites the single `(m_pitchRecoil, m_yawRecoil)` slot and aborts Shot #1's recovery completely.
3. **Shipped Bug #2 — Full-Auto & Burst Shot #2+ Skip Peak Kick (`elapsed = 0`):** Because Shot #2+ fires in Step 3 (*after* Step 2 already ran on tick $T$), when Step 2 next reads `getRecoil()` on tick $T+1$, `elapsed` is already `1` (`vec[size - 2]`). **Every follow-up round of a burst or full-auto spray skips `vec[size - 1]`, the strongest kick tick of the recoil curve**, whereas manual semi-auto taps (Step 1) always pay `elapsed = 0`!
4. **Directional Recoil Biases & Cross-Nation Recoil Quirks (`weapons/common/recoil/handheld/assaultrifle.tweak`):**
   - **Lowest AR Recoil in PR — Russian `AK-74M` (`ru ak74m`):** Vertical kick `1.35..1.65` (`opticugl`: `1.305..1.595`), beating `M16A4`/`C7` (`1.53..1.87`), `M4A1`/`G36`/`Beryl` (`1.62..1.98`), and bullpups `L85A2`/`FAMAS`/`QBZ-95`/`TAR-21` (`1.80..2.20`, **`+33%` higher**).
   - **Sign-Flipped Bullpup Ironsight Bug (`ch qbz95`, `fr famasf1`, `idf tar21`):** All three non-UK bullpups pull **RIGHT (`-1.00..+1.50`) on their `ironsight` variant**, while their `optic`, `opticugl`, and `ironsightugl` variants all pull **LEFT (`-1.50..+1.00`)**! (`gb l85a2` pulls left on all four.)
   - **IDF vs. US AR Asymmetry & Symmetric AKM:** `idf m4` (`1.71..2.09`) and `idf m16` (`1.62..1.98`) have higher recoil than `us m4` (`1.62..1.98`) and `us m16a4` (`1.53..1.87`). `insrg akm` (`-1.20..+1.20`) and `ro md63` (`-1.15..+1.15`) have perfectly symmetric horizontal recoil, whereas `ak47`/`akms` (`2.43..2.97`, `-2.02..+1.35`) kicks harder and pulls left. UGL attachments grant a ~3% recoil reduction, and `insrg_scorpion` has `zoomModifier = 1.0` (zero ADS recoil reduction).

---

## 7. Mastery Playbook (Verified Server-Authoritative)

- **Post-Switch Settle Discipline (All Ranges):** Switching from bandage, grenade, shovel, knife, or primary→pistol injects `100%` `MiscDeviationMax` on the server *invisibly* (`client = 0.000`). Wait **`2.3 s`** after drawing an AR, **`3.2 s`** after switching to Bipod Deployed, and **`3.8 s`** after drawing a Pistol before expecting accurate mid-range server hitreg — **never** knife-swap to go prone on multiplayer servers!
- **Close Range (`0–25 m`):**
  - Keep primary out when rounding corners (avoiding the `2.3–3.8 s` switch desync).
  - Tap `Ctrl` (crouch) before engaging (`-25%` cone, `0` misc penalty) or use **pure `A/D` strafe** (never diagonal `W+A`, which blooms `2.24×` faster).
  - With **Buckshot Shotguns**, hipfire/jump-shooting keeps 8 of 9 pellets dead-centered (`subProjectileDev = 1.0`); with **Slugs**, crouch (`1.00×` beats prone `1.17×`) and fire rapidly (`fMax = 0.12`).
  - Never drop-shot (`+10.56` `miscDev` = `5.0 s` blowout on both client and server).
- **Mid Range (`25–120 m`):**
  - Always stop WASD (`1–2` ticks of pure strafe drain in `33–67 ms`; on **pistols**, NEVER tap WASD while aiming — even 1 tick triggers a `1.19 s` penalty!).
  - Tap `Ctrl` to crouch (`0.087` on M4A1), pace **1-taps every `0.45–0.72 s`** (carbines `0.72 s`, standard ARs `0.85 s`, battle rifles `0.92 s`, SKS `2.35 s`!), or fire controlled 2–3 rd bursts.
  - Keep tracking smooth & horizontal (under `turnDevSub`); if you flick hard and pin `turnDevMax`, stop the mouse dead for 1 tick to break the ceiling-pinning quirk.
- **Long Range (`120 m+`):**
  - Go prone with your primary **already equipped** (starts the `5.00 s` settle immediately without restarting it on swap), and always stand back up via **`Ctrl` (Prone → Crouch)** (`0.000` `miscDev` on both client & server) rather than `Z`!
  - On **Modern Bolt-Action Snipers**, going prone and settling drops `m_deviation` to `0.008–0.009 <= 0.01f` — literal **`0.000°` zero deviation** (prefer prone over crouch/stand at `300 m+`, and track targets horizontally, never vertically!).
  - On **GPMGs & Deployed LMGs**, sweep horizontally (`yawAdd = 0.0101` is virtually free), avoid vertical mouse corrections during bursts (let `zMod = 0.025–0.03` + `goBackOnRecoil = 1` settle), and exploit the blazing **`0.15–0.21 s`** `fireDev` reset with rhythmic 4–6 round bursts.

---

## 8. Companion Live 1080p60 Video & Multi-Nation Research Harness

All mechanics above are captured and verified live on retail `PRBF2_w32ded.exe` + `PRBF2.exe` (`test_bootcamp`) via:
- **3D ImGui Cone & `DeviationComp::postFire` Telemetry Hook:** [`bench/hook/src/deviation_showcase.cpp`](../../bench/hook/src/deviation_showcase.cpp)
- **Automated Capture & Multi-Nation Research Harness (Server + Client Probe):** [`bench/deviation_showcase.py`](../../bench/deviation_showcase.py)
  - Supports spawning **any of PR's 32 nations** and **any kit/weapon slot** on `test_bootcamp`'s 40.2 m range by patching `init.con` inside disposable, byte-identical copies of `server.zip` under `bench/runtime_dev_{ded,cli}` (never mutating retail files):
    ```bash
    python3 bench/deviation_showcase.py --list-factions
    python3 bench/deviation_showcase.py --list-kits pl
    python3 bench/deviation_showcase.py --team1 ru --team2 pl --kit-name pl_sniper --profile sniper --draw-wait-ms 6500
    python3 bench/deviation_showcase.py --faction gb --kit-name gb_specialist_alt --weapon-slot 4 --profile shotgun
    ```
- **1080p60 Zoom-Loupe & Slow-Mo Compositor:** [`bench/render_deviation_showcase.py`](../../bench/render_deviation_showcase.py)
