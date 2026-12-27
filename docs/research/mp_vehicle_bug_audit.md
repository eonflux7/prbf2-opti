# Multiplayer Vehicle Gameplay Bug Audit (`pr_opti.dll` / `pr_qol.dll` on Retail `PRBF2.exe` v1.9.0.1)

Forensic trace of player-reported gameplay regressions on retail **Project Reality: BF2 v1.9.0.1** when running the full client runtime stack (`d3d9.dll` loader + `pr_opti.dll` + `pr_qol.dll` + `Memory.dll`).

Every address, instruction sequence, vtable slot, and struct offset below was cross-checked directly against retail **`PRBF2.exe` v1.9.0.1**, **`rhooks.dll`**, **`Reality.BF2.dll`**, PR vehicle/HUD archives (`mods/pr/content/`), and the **OpenBF2** source reference.

---

## 1. Reported Bugs & Current Status

| # | Player Report | Status | Proven Root Cause |
|---|---|---|---|
| **1** | **Vehicle zoom:** Pressing zoom jumps uncontrollably through multiple zoom levels at once instead of advancing one level per press. | **100% Proven** | `pr_opti.dll` (`runtime/pr_opti/src/sim_phys_nodes.cpp`) caches `HotUpdateEntry::freqType` once on registration, causing local-player vehicles & children to run `handleUpdate()` **twice per 30 Hz tick** on multiplayer servers (`FireButtonState::m_count` drains `2 → 1 → 0` inside one tick). |
| **2** | **CAS HUD:** Unlike Vanilla PR, holding afterburner while looking around does not keep the jet CAS HUD on screen. | **100% Proven** | **Same single bug** in `sim_phys_nodes.cpp`. Double-ticking `PlayerControlObject::handleUpdate()` resets `SprintState::m_isSprinting` back to `false` inside the same tick, breaking the vanilla `HudVehicleInformation::m_field244` soldier-vs-jet ping-pong that restores `GuiIndex` over `setMouseLook(true)` every frame. |
| **3** | **Vehicle camera:** Camera doesn't follow the car on vertical slopes/inclines; stays "free" requiring manual mouse adjustment. | **Queued (next session)** | Candidate: same double-update on local vehicle `Camera`/`RotationalBundle` (plus check `pr_opti` / `pr_qol` camera & interpolation paths independently). |
| **4** | **Emplacements / fixed weapons:** Players on fixed weapons move in a jittery/stuttery way compared to Vanilla PR. | **Queued (next session)** | Candidate: same double-update hits `PCO::handleUpdate()` → `isChildSoldierActive()` → `occupying->handleUpdate()` (plus check `pr_qol` `net_qol.cpp` remote soldier/turret interpolation and `pr_opti` `frame_interp`). |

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

## 6. Subsystems Audited & Ruled Out (for Bugs 1 & 2)

To avoid re-checking clean paths in follow-up work, the following were explicitly verified clean for Bugs 1 & 2:

* **`rhooks.dll` hook coexistence:** Zero address overlaps between all `VirtualProtect` patch sites in `rhooks.dll` and all patches in `runtime/` (`pr_opti.dll` / `pr_qol.dll`).
* **`Reality.BF2.dll` coexistence:** Zero conflicting patches (`T471` `mid=2942` inside `Ref2PreRenderHelper1` is called verbatim by `hud_opt.cpp`; no patches on `setMouseLook`, `updateGuiIndex`, `updateVehicleInformation`, or `filterPlayerInput`).
* **`pr_opti.dll` `hud_opt.cpp` (`H3` & `H4`):**
  * `H3` (`fastGetHudBool`) only touches `ShowRankUpIcon`, `ShowMedalIcon`, and `IngameHelpShow`.
  * `H4` (`hookSplitNodeRender` / `hookSplitNodeUpdate`) matches retail `ShowCond::getFloat` (`0x0082DEC0`) and `Bf2CullNode` vtable (`paint = 0x00835DF0`, `update = 0x007CDFF0`) semantically.
* **`pr_qol.dll` (`input_qol.cpp`, `window_hook.cpp`, `bugfixes_qol.cpp`, `ergonomics_qol.cpp`):** None of these alter `FireButtonState`, `DefaultZoomComp`, `SprintState`, `PIMouseLook`, or `HudVehicleInformation`.

---

## 7. Planned Fix Design (`sim_phys_nodes.cpp`)

Verified across all 72 `Object`-derived vtables in retail `PRBF2.exe` (including `EffectBundle` vtable `0x008FF488`): slot `+0xBC` (`Object::getUpdateFrequencyType`) points to `0x005C1670`:
```asm
005c1670: 8b 81 28 01 00 00   mov eax, dword ptr [ecx+0x128]
005c1676: c3                  ret
```

Clean, zero-overhead fix in `runtime/pr_opti/src/sim_phys_nodes.cpp`:
1. **Remove stale `HotUpdateEntry::freqType` caching** (replace the byte with a 1-bit flag `usesBaseFreqGetter` indicating `oVt[0xBC / 4] == g_fnObjGetUpdateFreqType`, or query directly).
2. **Read live `m_updateFrequencyType` every tick on BOTH paths:**
   * **Non-`EffectBundle` (`processNonEb`):** If `usesBaseFreqGetter`, compare `*reinterpret_cast<const uint32_t*>(objBytes + 0x128) != type` (single L1-cached load, zero vcall); otherwise call `oVt[0xBC / 4](obj) != type`.
   * **`EffectBundle` fast path (`type == 0`):** Check `*reinterpret_cast<const uint32_t*>(objBytes + 0x128) != 0u` before dormant check / `handleUpdate` dispatch so local-vehicle child `EffectBundle`s (`freqType == 10`) are also properly skipped.
3. Keep `type != 0` (`g_nonEbIndices`) safe (check whether any `EffectBundle` can ever have `freqType` `1` or `2`; retail `disablePhysics` only transitions `0 ↔ 10`, and `EffectBundle` templates default to `0`).

---

## 8. Next Session Plan — Bugs 3 & 4

Before applying and shipping the combined fix, trace Bugs 3 & 4 to confirm whether they are solely secondary symptoms of the `sim_phys_nodes.cpp` double-update or have independent causes:

1. **Bug 3 (Vehicle camera not following car on vertical slopes/inclines):**
   * Check how vanilla PR car cameras follow pitch/slopes (`Camera::handleUpdate` / `RotationalBundle::handleUpdate` / `Camera::handlePlayerInput` / `Camera` chase & `CVMInside` pitch behavior) under `sim_phys_nodes.cpp` double-updating (`PCO::handleUpdate` line 1581 calls `cameraObject->handleUpdate()` AND `Camera` is also in `ObjectManager::m_updateObjects`!).
   * Also audit `pr_qol.dll` (`input_qol.cpp`, `precision_qol.cpp`) and `pr_opti.dll` (`sim_opt` / `frame_interp`) to rule out any separate camera/pitch interaction.
2. **Bug 4 (Jittery/stuttery player animation on fixed weapons / emplacements):**
   * Check `PlayerControlObject::handleUpdate()` (`isChildSoldierActive()` → `occupying->handleUpdate()`, OpenBF2 `PlayerControlObject.cpp:1572–1576`) under double-updating for the local occupant.
   * For **remote** players on emplacements/fixed weapons (notice the player report says *"Players on fixed weapons are moving in a jittery/stuttery way"* — plural, which strongly points to remote players too!), audit `pr_qol.dll` **`net_qol.cpp`** (`fix_remote_soldier_interp` and `fix_remote_turret_interp`, plus `SoldierNetworkable` / `RotationalBundleNetworkable` interaction when a remote soldier occupies a PCO/turret!) and `pr_opti.dll` `frame_interp` (`parentSoldiers` path in `sim_opt`!).
3. Once Bugs 3 & 4 are proven, apply all fixes together, rebuild via `bash runtime/build.sh`, and verify cleanly.
