# Multiplayer Vehicle Gameplay Bug Audit (`pr_opti.dll` / `pr_qol.dll` on Retail `PRBF2.exe` v1.9.0.1)

Forensic trace of player-reported gameplay regressions on retail **Project Reality: BF2 v1.9.0.1** when running the full client runtime stack (`d3d9.dll` loader + `pr_opti.dll` + `pr_qol.dll` + `Memory.dll`).

Every address, instruction sequence, vtable slot, and struct offset below was cross-checked directly against retail **`PRBF2.exe` v1.9.0.1**, **`rhooks.dll`**, **`Reality.BF2.dll`**, PR vehicle/HUD archives (`mods/pr/content/`), and the **OpenBF2** source reference.

---

## 1. Reported Bugs & Current Status

| # | Player Report | Status | Proven Root Cause |
|---|---|---|---|
| **1** | **Vehicle zoom:** Pressing zoom jumps uncontrollably through multiple zoom levels at once instead of advancing one level per press. | **Fixed** | `pr_opti.dll` (`runtime/pr_opti/src/sim_phys_nodes.cpp`) cached `HotUpdateEntry::freqType` once on registration, causing local-player vehicles & children to run `handleUpdate()` **twice per 30 Hz tick** on multiplayer servers (`FireButtonState::m_count` drained `2 → 1 → 0` inside one tick). Fixed by reading live `m_updateFrequencyType` (`+0x128`) on both non-`EffectBundle` and `EffectBundle` paths. |
| **2** | **CAS HUD:** Unlike Vanilla PR, holding afterburner while looking around does not keep the jet CAS HUD on screen. | **Fixed** | **Same single bug** in `sim_phys_nodes.cpp`. Double-ticking `PlayerControlObject::handleUpdate()` reset `SprintState::m_isSprinting` back to `false` inside the same tick, breaking the vanilla `HudVehicleInformation::m_field244` soldier-vs-jet ping-pong that restores `GuiIndex` over `setMouseLook(true)` every frame. Fixed alongside Bug 1. |
| **3** | **Vehicle camera:** Camera doesn't follow the car on vertical slopes/inclines; stays "free" requiring manual mouse adjustment. | **Fixed** | **Same single bug** in `sim_phys_nodes.cpp`. PR's 603 ground-vehicle driver cameras use `ObjectTemplate.regulatePitch 0.1/-0.1` (`maxSpeed 90–100`, `acceleration 5000`, `automaticReset 0`, no `NetworkableInfo`). Double-updating `Camera::handleUpdate()` with un-cleared `m_rotationInput.y` doubled the vanilla counter-pitch damping from **-31.4% / -34.9%** to **-62.8% / -69.8%**, leaving the camera following only **37.2% / 30.2%** of the slope and ratcheting permanently offset ("free"). Fixed alongside Bug 1. |
| **4** | **Emplacements / fixed weapons:** Players on fixed weapons move in a jittery/stuttery way compared to Vanilla PR. | **Fixed** | **Local gunner (online MP):** Same `sim_phys_nodes.cpp` bug double-updated both networked child `RotationalBundle`s (2x client traverse speed) while 20 Hz server snapshots snapped them back to 1x (fixed alongside Bug 1).<br>**Remote gunners (vanilla retail PR):** 134/135 manned PR fixed weapons set `hasMobilePhysics 0` on the root PCO (`m_flags & 0x8 == 0`), so retail `BF2FrameInterpolator` (`ObjectFlagPredicator(0x0100000A)`) excluded all remote fixed weapons (raw 30 Hz steps), compounded by retail `RotationalBundleNetworkable::predict`'s `(m_tail + m_count - 1) & 3 == m_head` extrapolation bug (20 Hz freeze-snap on jitter). Fixed via `fix_remote_turret_interp = 1` default + v2 config migration, remote occupied stationary PCO snapshotting/interpolation in `BF2FrameInterpolator` (`sim_interp_snap.cpp` & `frame_pacer.cpp`), and IK-active seated gunner exemption (`< 150m`) in `object_drawer_opt.cpp` & `anim_lod_opt.cpp`. |

---

## 2. Why Local / Co-op Testing Did Not Reproduce Bugs 1 & 2

Independent reproduction attempts in **local singleplayer / local co-op** (with the full default stack enabled) did **not** reproduce Bugs 1 or 2. This is directly explained by the server-side guard at the top of `hookUpdateObjects()` in `runtime/pr_opti/src/sim_phys_nodes.cpp` (lines 455–464):

```cpp
// Server path: always delegate verbatim to retail
void* gameLogic = g_gameLogicPtr ? *g_gameLogicPtr : nullptr;
if (gameLogic) {
    using FnIsServer = uint8_t (__attribute__((thiscall)) *)(void*);
    if (reinterpret_cast<FnIsServer>(vtblOf(gameLogic)[0x13C / 4])(gameLogic) != 0) {
        g_origUpdateObjects(objMgr, dt, type, flags);
        return;
    }
}
```

* **Local / Local Co-op (`GameServer` / listen host):** `gameLogic->isServer()` returns `1`, so `hookUpdateObjects()` immediately delegates to retail `ObjectManager::updateObjects` (`0x00725E50`) and the stale-cache bug **never executes**.
* **Online Dedicated Server (`GameClient`):** `gameLogic->isServer()` returns `0`, activating the flat-array `hookUpdateObjects()` loop and immediately triggering the double-update defect whenever the local player enters a vehicle.

---

## 3. Root Cause: Stale `freqType` Cache in `sim_phys_nodes.cpp`

### 3.1 How Retail `GameClient` Prevents Double-Updating the Local Player's Vehicle

1. Vehicles spawn empty with `Object::m_updateFrequencyType == 0` (`UpdateFrequencyNormal`, stored at `IObject + 0x128`) and are registered in `ObjectManager::m_updateObjects`.
2. When the local human player enters a vehicle, `GameClient::enterVehicle()` (OpenBF2 `GameClient.cpp:1384–1386`) calls `disablePhysics(player->getVehicle(), false)` (`PhysicsUtil.cpp:168–195`), which recursively walks the vehicle and all non-PCO child objects (`zoomGun_*`, `Camera`, `RotationalBundle`, `Engine`, child `EffectBundle`s, etc.) and mutates `m_updateFrequencyType` **in place** to `10` via `object->setUpdateFrequencyType(10)` (`PRBF2.exe 0x0063F8F0`: `mov [ecx+0x128], eax`).
   * **Critical engine invariant:** `disablePhysics` / `reenablePhysics` **never** call `ObjectManager::removeObjectFromUpdate` or `addObjectToUpdate`. The object stays in `m_updateObjects`; only its live `m_updateFrequencyType` field changes.
3. Every 30 Hz simulation tick, `GameClient::stepWorld()` (`PRBF2.exe 0x005C0460`, OpenBF2 `GameClient.cpp:799–800`) executes two calls back-to-back:
   ```asm
   ; PRBF2.exe 0x005C059F..0x005C05B7
   5c05a2: call 0x5c0260              ; GameClient::sampleLocalInput(dt)
                                      ;   -> checkPlayerTriggers()
                                      ;   -> local->handleInput()
                                      ;   -> performHandleUpdate(dt, local->getVehicle(), 0, false)  [UPDATE #1]
   5c05a7: mov ecx, ds:0xa08f58       ; world::objectManager
   5c05af: push 0x3                   ; flags = 3
   5c05b1: push 0x0                   ; type  = 0 (UpdateFrequencyNormal)
   5c05b3: push ebx                   ; dt
   5c05b4: call dword ptr [edx+0x28]  ; ObjectManager::updateObjects(dt, 0, 3)
   ```
4. Inside retail `ObjectManager::updateObjects` (`PRBF2.exe 0x00725FE0–0x00725FED`, OpenBF2 `ObjectManager.cpp:2633`), every object's frequency type is queried **live every tick**:
   ```asm
   725fe0: mov edx, dword ptr [esi]
   725fe2: mov ecx, esi
   725fe4: call dword ptr [edx+0xbc]  ; Object::getUpdateFrequencyType() -> 0x005C1670: mov eax, [ecx+0x128]; ret
   725fea: cmp eax, dword ptr [ebp+0xc] ; compare against type (0)
   725fed: jne 0x726091               ; skip local vehicle & children (10 != 0)
   ```
5. When the local player exits, `GameClient::exitVehicleForPlayer()` calls `reenablePhysics(vehicle, false)` (`PhysicsUtil.cpp:200`), resetting `m_updateFrequencyType` back to `0` in place.

### 3.2 What `sim_phys_nodes.cpp` Gets Wrong

* **`buildFlatEntry()` (`runtime/pr_opti/src/sim_phys_nodes.cpp:118–180`):**
  * For non-`EffectBundle` objects (lines 174–177), calls `oVt[0xBC / 4](obj)` **once** at insertion/rebuild time and caches the value forever in `HotUpdateEntry::freqType`.
  * For `EffectBundle` objects (line 140), hardcodes `e.freqType = 0u` under the false assumption that `EffectBundle::getUpdateFrequencyType()` is always `0` — ignoring that `disablePhysics(vehicle, false)` also sets `m_updateFrequencyType = 10` on vehicle child `EffectBundle`s (such as jet afterburner exhaust flames, smoke, and wheel dust).
* **`hookUpdateObjects()` (`runtime/pr_opti/src/sim_phys_nodes.cpp:508–518`, `555–567`):**
  * `processNonEb()` tests the stale cached `e.freqType != type` instead of reading live `m_updateFrequencyType`.
  * The `type == 0` `EffectBundle` fast path performs no `freqType` check at all.

### 3.3 Resulting Failure Modes on Multiplayer Clients

1. **Double-update while occupied (the primary bug):** Vehicles registered while empty have cached `e.freqType == 0`. After `enterVehicle()` sets live `m_updateFrequencyType = 10`, `sampleLocalInput()` runs `handleUpdate()` #1 on the local vehicle and all its children, and microseconds later `hookUpdateObjects()` sees stale `e.freqType == 0` and runs `handleUpdate()` **#2** on the exact same local vehicle and all its children every 30 Hz tick.
2. **Stalled update after exit (symmetric reverse bug):** If `rebuildFlatUpdate()` happens to run while the local player is seated in a vehicle, `e.freqType` is cached as `10`. After the player exits and `reenablePhysics()` restores `m_updateFrequencyType = 0`, `hookUpdateObjects()` skips the exited vehicle permanently until the next full rebuild.

---

## 4. Bug 1 Trace — Vehicle Multi-Level Zoom Jumping

### Retail PR Vehicle Zoom Architecture
* Audited across all 64+ multi-zoom vehicle tweaks in `mods/pr/content/objects_vehicles_server.zip`.
* PR multi-zoom vehicles implement variable optics via a child `GenericFireArm` (`zoomGun_*`) attached to the vehicle PCO, using `DefaultZoomComp` (`zoomDelay 0`, `zoomInput PIFlareFire` (`X`) or `PIAltFire` (`RMB`)).
* `DefaultZoomComp::toggle(TemplateMessage tm)` (OpenBF2 `DefaultZoomComp.cpp`) advances **1 zoom level** strictly on **`TM = 7`** (rising edge), ignoring `TM = 8` (held) and `TM = 9` (released).
* `GenericFireArm` tracks button edge state via `FireButtonState` (`PRBF2.exe 0x0066E790` / `0x0066E7B0`):
  ```asm
  ; FireButtonState::translateMessage(int msg) @ 0x0066E790
  ; if (msg == 6): was = (m_count > 0); m_count = 2; return was ? 8 : 7;
  66e79d: cmp dword ptr [ecx], eax   ; m_count > 0?
  66e79f: mov dword ptr [ecx], 0x2   ; m_count = 2
  66e7a5: setg al
  66e7a8: add eax, 0x7               ; 7 (rising edge) if m_count was 0; 8 (held) if > 0

  ; FireButtonState::handleUpdate() @ 0x0066E7B0
  ; --m_count; return (m_count == 0) ? 9 : 71;
  66e7b0: add dword ptr [ecx], -1    ; --m_count
  66e7b3: mov eax, dword ptr [ecx]
  66e7b5: neg eax
  66e7b7: sbb eax, eax               ; 0 if m_count == 0, -1 otherwise
  66e7b9: and eax, 0x3e
  66e7bc: add eax, 0x9               ; 9 (release) if m_count hit 0, else 71 (no-op)
  ```

### Tick-by-Tick Comparison (Normal 70–150 ms Key/Button Press = 2–5 Sim Ticks)

| Tick | Vanilla PR (Online & Local) | With `sim_phys_nodes.cpp` Bug (Online MP Only) |
|---|---|---|
| **Tick 1** (`sampleLocalInput`) | `sendFireMessages` sends `TM=6` → `m_count: 0 → 2`, returns **`TM=7`** (zoom +1). `performHandleUpdate` calls `zoomGun->handleUpdate()` **#1** → `m_count: 2 → 1` (returns `71`). | Same: `m_count: 0 → 2` → **`TM=7`** (zoom +1). `performHandleUpdate` calls `zoomGun->handleUpdate()` **#1** → `m_count: 2 → 1`. |
| **Tick 1** (`updateObjects(0)`) | Skipped (`live freqType == 10 != 0`). `m_count` stays **`1`**. | **Stale `e.freqType == 0`!** Calls `zoomGun->handleUpdate()` **#2** → **`m_count: 1 → 0`** (even emits spurious **`TM=9`** release inside Tick 1!). |
| **Tick 2** (+33 ms, button still held) | `translateMessage(6)` sees `m_count == 1 > 0` → `m_count = 2`, returns **`TM=8`** (held — **no zoom change**). | `translateMessage(6)` sees **`m_count == 0`** → `m_count = 2`, returns **`TM=7` AGAIN** (zoom +2!). Then `handleUpdate()` runs twice again (`2 → 1 → 0`). |
| **Tick 3..N** | Remains at zoom level +1 until released. | Advances another zoom level **every single 33 ms tick (30 levels/sec)** for the entire duration of the press. |

---

## 5. Bug 2 Trace — CAS HUD Vanishing During Afterburner + Freelook

### 5.1 How Vanilla PR Keeps the CAS HUD Visible While Using Afterburner + Looking Around

Verified byte-for-byte in retail `PRBF2.exe` (`0x00752FD6`, `0x0078A790`, `0x0078AC52`, `0x0078D043`) and OpenBF2:

1. Every jet pilot camera (`us_jet_f16_PilotCamera`, `us_jet_a10a_PilotCamera`, etc. in `objects_vehicles_server.zip`) sets `ObjectTemplate.toggleMouseLook 1`.
2. When the pilot holds freelook (`LeftCtrl` = `PIMouseLook`, input `11`), `BF2HudManager::filterPlayerInput()` (`PRBF2.exe 0x00752FD6`, OpenBF2 `BF2HudManagerPlayerFilter.cpp:78`) calls `HudVehicleInformation::setMouseLook(true)` (`PRBF2.exe 0x0078A790`, `HudVehicleInformation.cpp:712–723`):
   ```asm
   ; PRBF2.exe 0x0078A7D1..0x0078A7EE
   mov eax, [esi+0xa0]        ; eax = m_guiIndex
   test eax, eax
   je done
   mov [esi+0xa4], eax        ; m_field0a4 = m_guiIndex (save)
   mov dword ptr [esi+0xa0], 0 ; m_guiIndex = 0 (HIDE CAS HUD!)
   ```
3. However, on every render frame right before drawing the HUD, `HudVehicleInformation::update()` (`PRBF2.exe 0x0078D1C7..0x0078D23A`, `HudVehicleInformation.cpp:435–445`) runs two functions that **share the same cached sprint boolean `m_field244` (`[esi+0x244]`)**:
   * **First:** `updatePlayerInformation(player->getDefaultVehicle())` (`PRBF2.exe 0x0078AC52–0x0078ACA1`, `HudVehicleFrontiers.cpp:266–273`) compares `m_field244` against the seated **soldier's** `getIsSprinting()` (which is **`false`**). If different, it updates `m_field244` and synchronously calls `eventManager->postEvent(ECHud, 0x1F, 0, 0.0f)`.
   * **Second:** `updateVehicleInformation(player->getVehicle())` (`PRBF2.exe 0x0078D043–0x0078D075`, `HudVehicleFrontiers.cpp:467–472`) compares the **same `m_field244`** against the **jet PCO's** `getIsSprinting()` (which is **`true`** while afterburner is active). If different, it updates `m_field244` and synchronously calls `eventManager->postEvent(ECHud, 0x1F, 0, 0.0f)`.
4. `ECHud 0x1F` (`ECHudHEUpdateHud`) is dispatched **synchronously** (`delay == 0.0f`, `EventManager.cpp:198–202`) to `HudVehicleInformation::handleHudEvent(31)` → `updateGuiIndex()` (`PRBF2.exe 0x0078B340`), which calls `weaponHud->getGuiIndex(m_field244 || !m_field2ac)`. Because no PR air weapon sets `disableOnSprint 1`, `getGuiIndex(...)` returns the active CAS weapon's `GuiIndex` (e.g., `45102` A-10 / `45302` F-16).
5. **Result in Vanilla PR:** While afterburner is active (`jet->getIsSprinting() == true`) and the seated soldier is not sprinting (`soldier->getIsSprinting() == false`), `m_field244` ping-pongs `true → false → true` **on every render frame**, calling `updateGuiIndex()` twice per frame and **restoring the CAS HUD right before rendering** — overriding `setMouseLook(true)`'s `m_guiIndex = 0` so the pilot can look around with afterburner while keeping the CAS HUD on screen.

### 5.2 How `sim_phys_nodes.cpp` Breaks It on Multiplayer Servers

Inside `PlayerControlObject::handleUpdate()` (OpenBF2 `PlayerControlObject.cpp:1511–1516`), sprint / afterburner is driven by `SprintState::handleUpdate()` (`PlayerControlObject.cpp:1052–1085`):

```cpp
if (m_isSprinting) {
    // ... drain stamina ...
    if (!m_sprintRequested || !(stamina > 0.0f))
        m_isSprinting = false;
    if (!m_isSprinting) result = 43; // TM = 43 (afterburner OFF)
} else {
    // ... recover stamina ...
    if (m_sprintRequested && !(m_stamina < m_constant2) && !disabled) {
        m_isSprinting = true;
        result = 42;                 // TM = 42 (afterburner ON)
    }
}
m_sprintRequested = false;           // ALWAYS CLEARED AT END OF handleUpdate()!
```

On an online server with `sim_phys_nodes.cpp`'s stale `e.freqType == 0`:
1. **Call #1 (`sampleLocalInput` → `performHandleUpdate`):** `checkPlayerTriggers()` sent `TM = 41` (`m_sprintRequested = true`). `SprintState::handleUpdate()` sets `m_isSprinting = true`, emits `TM = 42`, and **clears `m_sprintRequested = false`**.
2. **Call #2 (`hookUpdateObjects`, immediately afterward in the same tick):** `SprintState::handleUpdate()` runs a second time with **`m_sprintRequested == false`**, immediately sets **`m_isSprinting = false`**, and emits **`TM = 43` (afterburner OFF)**!
3. **End of every 30 Hz sim tick:** `jetPco->getIsSprinting()` is **always `false`**.
   * When `HudVehicleInformation::update()` runs on every render frame, both `soldier->getIsSprinting()` (`false`) and `jet->getIsSprinting()` (`false`) agree → `m_field244` never flips → `ECHud 0x1F` (`updateGuiIndex()`) never fires → `setMouseLook(true)` holds `m_guiIndex == 0` → **the CAS HUD disappears whenever looking around with afterburner on.**
   * **Additional side effects:** `Engine::updatePhysics()` (called during `PhysicsNodeManager::update` *after* `updateObjects` in `GameClient::stepWorld`) also reads `pco->getIsSprinting()` (OpenBF2 `Engine.cpp:711, 721`) and sees `false`, suppressing client-predicted afterburner thrust/flame effects and double-draining vehicle stamina every tick.

---

## 6. Bug 3 Trace — Vehicle Camera Not Following Car on Vertical Slopes

### 6.1 Retail PR Vehicle Camera Architecture

Audited across all vehicle tweaks in `mods/pr/content/objects_vehicles_server.zip`:
* **705** `Camera` blocks across PR define non-zero `ObjectTemplate.regulatePitch`.
* **603** ground-vehicle driver cameras (cars, civilian vehicles, HMMWVs, technicals, Land Rovers, UAZs, trucks, Strykers, APCs/IFVs — **414** at `maxSpeed 90/90/0` and **189** at `maxSpeed 100/100/0`) share the identical configuration:
  ```text
  ObjectTemplate.setMinRotation -120/-25/0
  ObjectTemplate.setMaxRotation 140/25/0      ; (or 120/25/0)
  ObjectTemplate.setMaxSpeed 90/90/0          ; (or 100/100/0)
  ObjectTemplate.setAcceleration 5000/5000/0
  ObjectTemplate.setInputToYaw PIMouseLookX
  ObjectTemplate.setInputToPitch PIMouseLookY
  ObjectTemplate.regulatePitch 0.1/-0.1
  ```
  with `setAutomaticReset 0`, `toggleMouseLook 0`, and **no `NetworkableInfo`**.

Verified directly in retail `PRBF2.exe` (`RotationalBundle` vtable `0x00907848`):
* `Camera::handleUpdate` (`0x005A3EA0`) delegates to `RotationalBundle::handleUpdate` (`0x0066E4D0`), returning early on `flags & 4` when `!getNetworkable()` (so server reconciliation in `GameClient::handleControlObjectState` never corrects vehicle cameras).
* `PlayerControlObject::handleUpdate` (`0x005FAA10`, tail `0x005FBDD5..0x005FBE06`) calls `cameraObject->handleUpdate(deltaTime, flags)` whenever `m_entered` (`[esi+0x168] != 0`).
* `RotationalBundle::handlePlayerInput` (`0x0066DFA0`, OpenBF2 `RotationalBundle.cpp:950–1018`) calls `RotationalBundle::updateRegulate` (`0x0066D3E0`), which projects the vehicle root's angular velocity `PhysicsNode::m_rotationalSpeed` ($\omega$, in **rad/s**) onto the root axes and computes (verified at `PRBF2.exe 0x0066D6A0..0x0066D6CC`):
  $$\text{reg}_i = \operatorname{clamp}\!\left(\left(\frac{\omega_i}{\Delta t} \cdot \text{perSecond}_i + \omega_i\right)\cdot \text{scale}_i,\; -1,\; 1\right)$$
  When the player gives no mouse pitch input (`in[1] == 0`), `m_rotationInput.y` (`[ebx+0x174]`) is set to `reg[1]`.
* **`RotationalBundle::handleUpdate` never clears `m_rotationInput`**. Inside `calculateAndClipAngle` (`0x0066C860`), with `acceleration = 5000 deg/s²` (`166.7 deg/s` per 33.3 ms tick $> \text{maxSpeed}$), `m_currentRotationalSpeed.y` saturates instantaneously to `m_rotationInput.y * maxSpeed` in a single tick.

### 6.2 Exact Slope-Follow Math: Vanilla PR vs. `sim_phys_nodes.cpp` Double-Update

Verified against OpenBF2 `PhysicsNode.cpp:1819` (`degrees = w * dt * 57.295776f`) and `Mat4.cpp:450, 658, 701` (`setRotationZXY(-z, -y, -x)`):
* Positive $\omega_x$ pitches the vehicle nose **down** ($\text{fwd}.y < 0$), and positive `m_currentRotation.y` also pitches the camera **down** ($\text{fwd}.y < 0$).
* When a car drives **uphill** ($\Delta\theta_{\text{car}} > 0$), $\omega_x < 0$. With `regulatePitch 0.1/-0.1` and $\Delta t = 1/30\text{ s}$:
  $$\text{reg}_y = \operatorname{clamp}\!\big((30 \cdot (-0.1) + 1) \cdot 0.1 \cdot \omega_x,\; -1,\; 1\big) = \operatorname{clamp}(-0.2\,\omega_x,\; -1,\; 1) > 0$$
  so `regulatePitch` deliberately applies a small **nose-down counter-pitch** (head-damping inertia) as the car pitches up:
  $$\Delta\theta_{\text{cam\_local}} = -\,\frac{0.2 \cdot \text{maxSpeed}}{57.295776}\;\Delta\theta_{\text{car}} \quad\text{per `handleUpdate` call.}$$

| Vehicle Camera Class | Count in PR | Vanilla PR (`1x` `handleUpdate`/tick) | `sim_phys_nodes.cpp` Bug (`2x` `handleUpdate`/tick, MP Online) | Effect on a +20° Uphill Slope |
|---|---|---|---|---|
| Cars / HMMWVs / Trucks (`maxSpeed = 90`) | **414** | `-31.4%` counter-pitch → follows **68.6%** of slope | **`-62.8%`** counter-pitch → follows only **37.2%** of slope | Camera pitches **-12.6° down** into dashboard/hood (vanilla: -6.3°) |
| APCs / IFVs (`maxSpeed = 100`) | **189** | `-34.9%` counter-pitch → follows **65.1%** of slope | **`-69.8%`** counter-pitch → follows only **30.2%** of slope | Camera pitches **-14.0° down** (vanilla: -7.0°) |
| Stabilized Air Gunner Optics (`0.15/-0.1`, `0.4667/-0.0875`, `0.5766/-0.0875`, `-0.1/0.09`) | **102** | Mild–full stabilization (`47%–99%`) | **`94%–199%`** over-stabilization | Optics actively pitch **opposite** to aircraft attitude |

Because `PCO::handleUpdate()` runs in `sampleLocalInput()` **and again** in `hookUpdateObjects()` microseconds later with the exact same un-cleared `m_rotationInput.y`:
1. Every slope change counter-pitches the camera **2x as hard** (nearly canceling out the car's incline so the horizon stays flat / pitches downward into the floor instead of climbing with the car).
2. Because `setAutomaticReset 0`, there is no server reconciliation (`!getNetworkable()`), and steep hills/crests hit the `±25°` pitch clamp and **ratchet** asymmetrically on undulations, the camera ends up permanently detached from the vehicle's pitch ("free") and forces constant manual mouse pitch adjustments.
3. **Additional side effect:** Vehicle camera mouse-look sensitivity is also **2x** on online servers (same un-cleared `m_rotationInput` integrated twice per tick).

### 6.3 Other Camera & Stabilization Paths Audited and Ruled Out
* **`rhooks.dll` (`0x10003f70..0x10004050`, `0x100061a0..0x100062c0`):** Only hooks `0x0054FD1C` (PCO ctor to add 3 custom float fields `stabyawspeed`, `stabpitchspeed`, `hasfocus`) and `0x0065E15E` (`StrategicObject.iconsize`), plus tank FCS console variables (`fcs_*`). Does not alter standard car `Camera::handleUpdate` / `RotationalBundle::updateRegulate`.
* **`pr_qol.dll` (`input_qol.cpp`, `precision_qol.cpp`):** `input_qol.cpp` only touches infantry `Soldier` look scaling/deadzone (`hookSampleInputActionSet` passes zero deltas through untouched); `precision_qol.cpp` only computes camera-relative double-precision WVP matrices without modifying camera orientation.
* **`pr_opti.dll` (`frame_interp_opt.cpp`, `sim_interp_snap.cpp`, `hookPhysUpdate`):** `hookPhysUpdate` matches retail `PhysicsNodeManager::update` (`0x006FEDC0`) vtable slots (`+0x28`, `+0x100`, `+0x18`, `+0xB8`) verbatim.

---

## 7. Bug 4 Trace — Fixed-Weapon / Emplacement Player Jitter

Forensic analysis of all **135** manned stationary and deployable fixed weapons in `mods/pr/content/objects_{common,weapons}_server.zip` (excluding non-weapon command posts and placement dummies) reveals **two distinct causes** — one introduced by `pr_opti.dll` for the **local** gunner online, and two pre-existing **vanilla retail PR engine bugs** for **remote** gunners (confirming player suspicion that remote emplacement jitter also exists in retail PR).

### 7.1 PR Fixed-Weapon Template Census

| Property across 135 Manned Fixed Weapons (Deployables + Stationaries) | Count | Examples |
|---|---|---|
| Root PCO has **`ObjectTemplate.hasMobilePhysics 0`** | **134 / 135** (99.3%) | All `deployable_50cal_tripod_*`, `deployable_dshk`, `deployable_tow`, `deployable_kornet`, `deployable_milan*`, `deployable_hj8`, `deployable_mortar_*`, `deployable_spg9`, `deployable_zu232`, `deployable_stinger`, `deployable_mistral`, `deployable_djigit`, `50cal_tripod`, `ats_tow`, `2cm_flak38`, `zu232`, `zpu4`, `aa_m167`, `pak36/40`, `zis3`, all `bipod_*` (only `tripod_hmg_dshk` has `1`). |
| Root PCO has `setNetworkableInfo BasicInfo` (`PMLinear`) | **135 / 135** | `common/networkables.con`: `BasicInfo` sets `PredictionMode PMLinear` (`1`). |
| Child yaw/pitch `RotationalBundle`s have `setNetworkableInfo BasicInfo` | **109 / 135** | E.g. `deployable_50cal_tripod_m2_mount` (`maxSpeed 30`, `accel 800`), `_mount_vert2` (`maxSpeed 25`, `accel 5000`), `50cal_tripod_Pintle` / `_Bolt`, `ATS_TOW_barrelBase` / `_barrel`. |
| `seatInformation` attaches seated `Soldier` to **static root PCO** | **80 / 135** | `.50 cal` tripods, DShK, Kord, Type 85, AGL, TOW, Kornet, Milan, HJ-8, bipods — gunner body stays on root PCO while 3P hand IK (`m_ikObject`) tracks the gun and `LookAroundTrigger` (`useSpeedAsTime 1`) blends torso `.baf` animations from `getRotationalBundleRotation(parent)`. |
| `seatInformation` attaches seated `Soldier` to **rotating yaw `RotationalBundle`** | **50 / 135** | ZU-23-2, 2cm Flak 38, ZPU-4, AA M167, Rh 202, PaK 36/40, ZiS-3, SPG-9, mortars, Stinger/Mistral/Djigit/Tigercat — the **entire soldier body** rotates as a child of the yaw `RotationalBundle`. |

### 7.2 Part A — Local Player on a Fixed Weapon Online (`pr_opti.dll` `v1.4.3` Regression)

1. When the local player enters a fixed weapon on an online server, `GameClient::enterVehicle()` calls `disablePhysics(weapon, false)`, mutating live `m_updateFrequencyType` (`+0x128`) from `0` to `10` on the root PCO **and** on every child yaw/pitch `RotationalBundle` (plus `Soldier` / `Camera` / `GenericFireArm`).
2. With `sim_phys_nodes.cpp`'s stale `HotUpdateEntry::freqType == 0`:
   * Both child `RotationalBundle`s execute `handleUpdate()` **twice per 30 Hz tick** (`sampleLocalInput` + `hookUpdateObjects`) with un-cleared `m_rotationInput`, predicting **2x traverse speed** (e.g., `60 deg/s` yaw instead of `30 deg/s`, `50 deg/s` pitch instead of `25 deg/s`).
   * `PCO::handleUpdate()` (`PRBF2.exe 0x005FBD99..0x005FBDC4`) also executes `isChildSoldierActive()` → `occupying->handleUpdate()` twice per tick.
3. Because fixed-weapon `RotationalBundle`s carry `setNetworkableInfo BasicInfo`, every **20 Hz** server ghost update (`RotationalBundleNetworkable::setNetUpdate` + `GameClient::handleControlObjectState`) overwrites the turret back to the server's 1x angle — producing continuous **20 Hz ↔ 30 Hz rubber-band sawtooth stutter** whenever aiming a fixed weapon online.

### 7.3 Part B — Remote Players on Fixed Weapons (Pre-Existing Vanilla Retail PR Bugs)

Even on **100% unmodified vanilla retail `PRBF2.exe`**, remote players on fixed weapons suffer two compounding engine bugs that do **not** affect remote players in vehicles (`hasMobilePhysics 1`):

1. **Complete exclusion from `BF2FrameInterpolator` (`PRBF2.exe 0x0045BC0D` & `0x0045C246`):**
   * Both `BF2FrameInterpolator::update` (`0x0045BBB0`) and `BF2FrameInterpolator::interpolate` (`0x0045C190`) query the spatial grid with:
     ```asm
     ; PRBF2.exe 0x0045BC0D (update) & 0x0045C246 (interpolate)
     push 0x0100000a   ; OFIsRootParent (0x01000000) | OFHasMobilePhysics (0x8) | OFIsVisible (0x2)
     ```
   * Verified in retail `PRBF2.exe` `SimpleObjectTemplate::buildPhysicsNode` (`0x00625064..0x0062507F`):
     ```asm
     625064: test byte ptr [edi+0xdc], 0x2  ; ObjectTemplate.hasMobilePhysics
     62506b: jne 0x625077
     62506d: cmp byte ptr [ebp-0x1], 0x0    ; isSoldier
     625071: je 0x6251b2                    ; skips updateFlags(0x8, 0) when hasMobilePhysics == 0
     625079: push 0x0
     62507b: push 0x8                       ; OFHasMobilePhysics
     62507f: call dword ptr [edx+0x5c]      ; Object::updateFlags(0x8, 0)
     ```
   * Although child `RotationalBundle`s set `0x8` on themselves in their constructor (`PRBF2.exe 0x0066D292`), `PlayerControlObject` never sets `0x8` and `Object::addChild` (`Object.cpp:1608`) never propagates `0x8` upward. Meanwhile, `Object::addChild` removes the seated `Soldier` from the spatial grid and clears `OFIsRootParent`.
   * **Result:** On **134 / 135** PR fixed weapons (`hasMobilePhysics 0` on root), **neither the emplacement root, nor its yaw/pitch `RotationalBundle`s, nor the remote seated `Soldier` is ever snapshotted or interpolated by `BF2FrameInterpolator`!** (Only the *local* player's own fixed weapon bypasses the `0x0100000A` predicator via the explicit `localVehicleRoot` tail at `0x0045BDDB` / `0x0045C391`.)
   * Consequently, while vehicles (`hasMobilePhysics 1` on root) interpolate their turrets smoothly at full monitor refresh rate, **every remote fixed-weapon gunner steps at raw 30 Hz** (33.3 ms discrete jumps — whole-body rotation jumps on the 50 `RotationalBundle`-seated emplacements, and gun barrel + 3P hand IK + `LookAroundTrigger` torso jumps on the 80 root-PCO-seated emplacements). Higher framerates achieved by `pr_opti.dll` (120–240+ FPS) make these 30 Hz stair-steps noticeably sharper relative to surrounding smoothly interpolated infantry and vehicles.
2. **Broken retail `RotationalBundleNetworkable::predict` extrapolation (`PRBF2.exe 0x00631D5B` & `0x00631DEC`):**
   * Verified directly in retail `PRBF2.exe` (`0x00631C80`, `PMLinear` mode used by `BasicInfo`):
     ```asm
     ; PRBF2.exe 0x00631D58..0x00631D6E (and identical bug at 0x00631DE9..0x00631DF0)
     631d58: mov eax, dword ptr [esi-0x10]     ; m_tail
     631d5b: lea eax, [eax+ecx*1-0x1]          ; (m_tail + m_count - 1) -> ALWAYS == m_head!
     631d5f: and eax, 0x3
     631d65: fld dword ptr [ebx+edx*1]         ; m_records[m_head].time
     631d6e: fsub dword ptr [eax+edx*1]        ; - m_records[m_head].time == 0.0f!
     ```
   * Whenever any network jitter pushes `predictTime > newestTime`, retail computes `lastSpan == 0` and `rec - prev == 0`, **completely freezing the remote turret in place** until the next **20 Hz** server packet arrives and then **snapping** it forward. Because `pr_qol.ini` ships `fix_remote_turret_interp = 0` by default, this vanilla retail bug remains active.

### 7.4 Part C — Secondary `pr_opti.dll` Distance Animation/IK Throttle (`>= 45m / >= 60m`)

* At `< 45m`, both `anim_lod_opt.cpp` (`hookSoldierUpdateAnimSystems`) and `object_drawer_opt.cpp` (`hookVisualDistanceUpdate`) run at `stride = 1` (zero throttling).
* Beyond **`>= 45m`** (`anim_lod_opt.cpp:212`, `stride = 2..4` on `Soldier::updateAnimationSystems`) and **`>= 60m`** (`object_drawer_opt.cpp:270`, `stride = 2..4` on `Soldier::handleVisualUpdate` / `applyAnimationsOnSkeleton` for seated `rej == 3` soldiers), skipping skeletal + 3P hand IK evaluation for 1–3 frames causes a distant remote gunner's hands and torso to **lag 1–3 frames behind** the gun barrel on frames where the turret steps (and drops IK update rate below 30 Hz at 60–90 FPS).

### 7.5 Subsystems Audited & Ruled Out for Bug 4
* **`pr_qol.dll` `net_qol.cpp` (`fix_remote_soldier_interp = 1`, default ON):** Verified `hookSoldierPredict` (`0x0062D130`) and `hookSoldierSetPredState` (`0x0062CF90`) against retail `PRBF2.exe`. Retail `Soldier::updateTransformation` (`0x005A74A8..0x005A7500`) computes `rotateY(m_facingDegrees) * pcoTmpl->getSeatTransformation()` when `m_usedVehicleWeak` is set; `hookSoldierSetPredState` early-returns unchanged when `f0 == f1 && lr0 == lr1 && ud0 == ud1` and smoothly interpolates when `seatLeft/RightRotationLimit` allows facing changes (e.g., mortars). `SoldierNetworkable::predict` skips absolute transform writes when `m_parent != nullptr` (`0x0062D43D`).
* **`pr_opti.dll` `frame_interp_opt.cpp` & `sim_interp_snap.cpp` (`fix_frame_interp_guards = 1`):** Parented-soldier snapshotting/interpolation cleanly skips identity transforms (`allSame`) and matches retail for vehicles.
* **`pr_opti.dll` `od_grid_cull.cpp` (`skipBinTree`) & `od_spatial_cache.cpp`:** Verified no root in `BinTree` ever gains `OFHasMobilePhysics` (`0x8`) after registration (`ObjectManager.cpp:2946`), and `Object::addChild` refreshes bounds (`setBoundRadiusIsDirty` → `refreshGridObject`).
* **`pr_opti.dll` `skel_anim_opt.cpp`, `enqueue_static_skinned.cpp`, `enqueue_bundled.cpp`:** Audited blended `LookAroundTrigger` (`animB != nullptr`) paths, `computeAnimFrame`, `decodeChannelPair`, and SkinnedMesh/BundledMesh submission — all match retail.

---

## 8. Subsystems Audited & Ruled Out (Summary Across Bugs 1–4)

To avoid re-checking clean paths in follow-up work, the following were explicitly verified clean:

* **`rhooks.dll` hook coexistence:** Zero address overlaps between all `VirtualProtect` patch sites in `rhooks.dll` and all patches in `runtime/` (`pr_opti.dll` / `pr_qol.dll`). `stabyawspeed`/`stabpitchspeed`/`fcs_*` do not touch standard car cameras.
* **`Reality.BF2.dll` coexistence:** Zero conflicting patches (`T471` `mid=2942` inside `Ref2PreRenderHelper1` is called verbatim by `hud_opt.cpp`; no patches on `setMouseLook`, `updateGuiIndex`, `updateVehicleInformation`, or `filterPlayerInput`).
* **`pr_opti.dll` `hud_opt.cpp` (`H3` & `H4`), `skel_anim_opt.cpp`, `frame_interp_opt.cpp`, `od_grid_cull.cpp`, `enqueue_*.cpp`:** All verified semantically faithful to retail.
* **`pr_qol.dll` (`input_qol.cpp`, `precision_qol.cpp`, `net_qol.cpp`, `window_hook.cpp`, `bugfixes_qol.cpp`, `ergonomics_qol.cpp`):** None introduce Bugs 1–4.

---

## 9. Combined Fix Plan

### 9.1 Mandatory Regression Fix (Resolves Bugs 1, 2, 3, and Bug 4 Part A)

In `runtime/pr_opti/src/sim_phys_nodes.cpp`:
Verified across all 72 `Object`-derived vtables in retail `PRBF2.exe` (including `EffectBundle` vtable `0x008FF488`): slot `+0xBC` (`Object::getUpdateFrequencyType`) points to `0x005C1670`:
```asm
005c1670: 8b 81 28 01 00 00   mov eax, dword ptr [ecx+0x128]
005c1676: c3                  ret
```

1. **Remove stale `HotUpdateEntry::freqType` caching** (replace with a 1-bit flag `usesBaseFreqGetter` checking `oVt[0xBC / 4] == g_fnObjGetUpdateFreqType`, or query directly).
2. **Read live `m_updateFrequencyType` every tick on BOTH paths:**
   * **Non-`EffectBundle` (`processNonEb`):** Compare live `*reinterpret_cast<const uint32_t*>(objBytes + 0x128) != type` when `usesBaseFreqGetter` (zero vcall, single L1 load; fallback to `oVt[0xBC / 4](obj) != type`).
   * **`EffectBundle` fast path (`type == 0`):** Check `*reinterpret_cast<const uint32_t*>(objBytes + 0x128) != 0u` before dormant check / `handleUpdate` dispatch so local-vehicle child `EffectBundle`s (`freqType == 10`, e.g., afterburner exhaust/smoke/dust) are also properly skipped.
3. Keep `type != 0` (`g_nonEbIndices`) safe (`disablePhysics` only transitions `0 ↔ 10`, and `EffectBundle` templates default to `0`).

### 9.2 Optional QoL & Visual-Smoothness Fixes (Resolves Bug 4 Part B & C — Smoother Than Vanilla PR)

1. **Enable `fix_remote_turret_interp = 1` in `pr_qol.ini`** (already implemented in `runtime/pr_qol/src/net_qol.cpp:hookRotBundlePredict`): fixes the vanilla `PRBF2.exe 0x00631D5B`/`0x00631DEC` broken extrapolation causing 20 Hz freeze-snaps on remote emplacements and vehicle turrets.
2. **Interpolate remote stationary emplacements (`hasMobilePhysics 0` PCOs with child `RotationalBundle`s) in `BF2FrameInterpolator`:** When `fix_remote_turret_interp = 1` (or `fix_frame_interp_guards = 1`), include visible root PCOs in `m_quadTreeCuller` (which holds all spawned deployables and `ObjectSpawner` fixed weapons) that have child `RotationalBundle`s / active occupants even when `OFHasMobilePhysics` (`0x8`) is `0`, eliminating the vanilla retail 30 Hz stair-stepping on remote fixed weapons.
3. **Avoid IK hand lag on distant seated gunners (`object_drawer_opt.cpp` & `anim_lod_opt.cpp`):** Exempt seated soldiers with active 3P hand IK (`m_ikObject` at `Soldier + 0x298` and `m_ikTemplateComponent` at `+0x29C`, verified at `PRBF2.exe 0x0061E6C4..0x0061E6D2`) from animation-stride throttling (or raise the seated threshold beyond 120 m) so remote emplacement gunners' hands never detach or lag behind the gun barrel at 45–120 m.
