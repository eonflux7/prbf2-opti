# Input, Network & Latency QoL Audit (`PRBF2.exe` v1.9.0.1 + `RendDX9.dll`)

Forensic audit of client-side input responsiveness, network smoothness, and frame-to-photon latency across OpenBF2, retail **`PRBF2.exe` v1.9.0.1**, retail **`RendDX9.dll`**, and **`rhooks.dll`** (build `2026-03-09`).

Every RVA, instruction sequence, and struct offset below was verified directly in the retail PR binaries before designing the `pr_qol.dll` patches.

---

## 1. Executive Summary of Verified Findings

| # | Area | Retail PR Defect / Bottleneck | Verified Binary Site | `pr_qol.dll` Fix | Fairness / Netcode Safety |
|---|---|---|---|---|---|
| 1 | **Display Latency & Fence Spin** | `Renderer::m_renderAheadLimit` defaults to `2` (1-frame CPU/GPU overlap) while `queryWaitDone` runs a tight 100% CPU busy-spin with no pause/yield; no UI exists to request strict 0-queue sync (`1`) | `RendDX9.dll`: `0x1002DD4C`, `0x100314E9`, `0x10033580`, `0x100040C0` | Always replace `queryWaitDone` 100% CPU spin with `_mm_pause()` / `SwitchToThread()`, plus opt-in `render_ahead_limit = 1` (strict 0-queue GPU sync for lowest input-to-photon latency; default `0` keeps overlapped `2` for zero FPS regression) | 100% client-side display latency; uses engine's own `setRenderAheadLimit` API |
| 2 | **Input Taps** | At 30 Hz sim ticks (33.3 ms), rapid mouse clicks or key taps (`DOWN` + `UP` within one tick) overwrite `m_buttons` / `m_keys` back to `0` before `ControlMap` reads them — silently eating semi-auto shots, reloads, jumps, and weapon switches | `PRBF2.exe`: `0x006AE540` (`KeyboardDevice::updateCurrentState`), `0x006D8300` (`MouseDevice::updateSamples`) | `fix_dropped_taps = 1`: latch `0 -> 1 -> 0` sub-tick press for 1 standard 30 Hz tick and defer release to the next tick (preserving `keyPressed`, `keyReleased`, and back-to-back double-taps) | Strictly 1 standard 30 Hz tick (identical to holding the tap 15 ms longer) |
| 3 | **UDP Socket** | `UDPSocket::create` leaves Windows' default tiny UDP socket buffers (8–64 KB) and leaves `SIO_UDP_CONNRESET` enabled | `PRBF2.exe`: `0x006AD0C0` (`UDPSocket::create`) | `net_socket_tuning = 1`: set `SO_RCVBUF = 512 KB`, `SO_SNDBUF = 256 KB`, and `SIO_UDP_CONNRESET = FALSE` | Pure OS socket hygiene; zero wire protocol or send-rate change |
| 4 | **Long-Session Interp** | `BF2Engine::mainLoop` narrows both `double` `g_system->getExactTime()` and `tickCalculator->prevTickTime` to `float32` *before* subtracting them in `BF2FrameInterpolator::interpolate` | `PRBF2.exe`: `0x0040D35F–0x0040D385`, `0x0045C190` | `fix_interp_time_precision = 1`: subtract `exactTime - prevTickTime` in 64-bit `double` before narrowing to `float` | Pure client render interpolation; eliminates progressive micro-stutter after 2–5+ hours |
| 5 | **Remote Soldier Turning** | `SoldierNetworkable::predict` linearly lerps `facingDegrees` without 360° wrapping (358° spins across wrap seam), and `setPredictedState` immediately overwrites `m_facingDegrees`/`m_lookLeftRightAngle`/`m_lookUpDownAngle` with un-interpolated `hiRec` values and calls `updateTransformation()`, snapping remote players at 20 Hz | `PRBF2.exe`: `0x0062D3E9`, `0x0062CF90` (`setPredictedState`), `0x005A7410`, `0x005A8630` | `fix_remote_soldier_interp = 1`: shortest-arc interpolate `facingDegrees` and linearly lerp look angles in `setPredictedState`, then re-run `updateTransformation` / `updateCameraTransformation` | Purely visual smoothing on remote ghosts; zero hitbox/server impact |
| 6 | **Joystick Freeze** | `GameControllerDevice::update` runs an unbounded `while (m_device->Acquire() == DIERR_INPUTLOST) {}` loop that hard-freezes the game if a USB HOTAS/joystick disconnects or loses focus | `PRBF2.exe`: `0x006D6DE0–0x006D6DEF` (`74 F0`) | `fix_joystick_freeze = 1`: patch `74 F0 -> 90 90` so `Acquire()` retries twice and returns cleanly to retry next frame | Pure stability bugfix for pilots using joysticks/HOTAS |
| 7 | **Axis Quantization** | `PlayerAction::set` (`0x005BC890`) scales axes by `2048.0f` (`0x008E9474`) and truncates toward zero via `_ftol2` (`0x0083D84C`), dropping 20%–100% of slow micro-tracking deltas on high-DPI/low-sens/high-zoom optics while `peakXYAxis` renders unquantized deltas (33 ms snap-back) | `PRBF2.exe`: `0x005C0361` (`GameClient::sampleInput` → `call 0x005BC890`), `0x005BC5F0` | `fix_axis_quantization = 1`: round-to-nearest + delta-sigma `1/2048` residual carry-over on `PIMouseLookX/Y` (axes 4–5); immediately unpacked by `action.get(input)` at `0x005C0370` | 100% wire-compatible; local prediction and server packets stay bit-identical |
| 8 | **Remote Turret Interp** | `RotationalBundleNetworkable::predict` computes `(m_tail + m_count - 1) & 3` (always `== m_head`) at `0x00631D5B`/`0x00631DEC`, breaking remote turret extrapolation (`span == 0`, `rec - prev == 0`), wrongly applies 360° wrap to angular `speed`, and omits 360° wrap on extrapolated `rotation` | `PRBF2.exe`: `0x00631C80`, `0x00631D5B`, `0x00631DEC`, `0x0066CFF0` | `fix_remote_turret_interp = 1`: detour `predict` using `(m_head + 3) & 3` previous record with damped extrapolation, shortest-arc 360° wrap on `rotation`, and linear `speed` | Purely visual smoothing on remote vehicle turrets; zero gameplay impact |
| 9 | **Raw Input Latency & Polish** | `BF2::handleInGameWinMessages` (`PeekMessageA`) runs *before* `mainLoop`'s `frame_pacer` sleep (adding up to 1 frame of staleness when capped); `SC_KEYMENU` stalls borderless Alt taps; focus loss left `m_buttons` stuck under Raw Input; double `GetRawInputData` syscalls at 4–8 kHz | `PRBF2.exe`: `0x0058DF40`, `0x006D8200`, `0x006D8570` | Single-syscall `GetRawInputData`, focus-loss `m_buttons` reset, `SC_KEYMENU` suppression while focused, post-pacer & pre-render `WM_INPUT` drain | 100% client-side input hygiene & latency reduction |
| 10 | **UDP QoS Flow (Opt-In)** | Game UDP packets receive default Best-Effort WMM/DSCP treatment on congested home Wi-Fi/SQM routers | `PRBF2.exe`: `0x006AD5C0` (`UDPSocket::connect`) | `net_qos_priority = 0` *(opt-in)*: dynamically load `qwave.dll` and attach `QOSTrafficTypeAudioVideo` (`WMM AC_VI`) flow to the connected game-server UDP socket | 100% local OS QoS tagging; degrades cleanly on Wine/Proton |
| 11 | **High-Ping Recoil Replay & Snap Smoothing** | `SoldierBasedRecoilComp` stores `m_recoilTicks[0..9]` and `rhooks.dll`'s 32-tick cache indexed by raw `WorldPref::mTickCount` (which shifts across server-state replays under high ping/jitter), causing `±31%`/`±55%` skipped/doubled recoil kicks and jarring 1-frame crosshair snaps during `GhostManager::readControlObjectState` | `PRBF2.exe`: `0x006092B0`, `0x004D4B30`, `0x00609170`, `0x005B9860`, `0x0045C190` | `fix_recoil_replay = 1`: remap `m_recoilTicks[]` and `rhooks` replay cache onto server-clock-aligned `ActionBuffer` input ticks during replay; `recoil_snap_smooth_ms = 35`: exponentially smooth residual on-foot aim corrections purely on the render camera via `BF2FrameInterpolator::m_entries` | 100% client-side; zero recoil magnitude, physics, or wire-protocol change |
| 12 | **Curb & Stair Replay Sweep (Opt-In)** | `GameClient::handleControlObjectState` replays unacknowledged ticks via `performMobileCollisionUpdate` without updating `SoldierPhysicsNode::m_prevTransformation` between ticks, so `checkSoldierVsMesh` sweeps multi-tick chords that catch curb lips/stair risers and trigger backward rollback in `solveImpulse` | `PRBF2.exe`: `0x004D4B30` (call site `0x004D4CF2` → `0x005B3130`), `0x006EE4D0`, `0x006EF3E0` (`0x006EF82D–0x006EF88F`), `0x006EA310` | `fix_replay_prev_transform = 0` *(opt-in / experimental)*: advance `m_prevTransformation` via `IPhysicsNode::setPrevTransformation` (vtable `+0x50`) after each replayed collision tick (mirroring `postFrameUpdate`) | 100% client-side prediction parity; aligns local replay sweep segments with single-tick server simulation |
| 13 | **Soldier-vs-Soldier Ghost Collision Desync (Opt-In)** | `SoldierResponsePhysics::checkSoldierVsSoldier` tests local prediction against remote soldiers' 100 ms-delayed interpolated ghosts and lets `updateAllObjects` (`internalImpulseOn`) shove the local soldier from stale visual ghost positions | `PRBF2.exe`: `0x006ED4C0`, `0x006ED190`, `0x009A7420` (`WorldPref::mWorldTime`) | `fix_soldier_collision_sync = 0` *(opt-in / experimental)*: evaluate local vs. remote soldier overlap against server-aligned network snapshots without altering visual interpolation | 100% client-side prediction parity; eliminates phantom pushes from 100 ms-lagged ghosts while keeping rendered positions untouched |

---

## 2. Detailed Forensic Analysis

### 2.1 GPU Render-Ahead Queue & Busy-Spin Fence (`RendDX9.dll`)

In OpenBF2 (`Code/BF2/RendDX9/BF2Render.cpp:1327, 3023–3029`) and verified in retail `RendDX9.dll`:

* **`Renderer::Renderer()` (`0x1002DD4C`):**
  ```asm
  1002dd4c: c7 86 b8 05 00 00 02 00 00 00   mov DWORD PTR [esi+0x5b8], 0x2
  ```
* **`Renderer::renderFrame()` (`0x100314E9–0x1003152E`):**
  Issues a `D3DQUERYTYPE_EVENT` fence at `m_frameFences[m_fenceCursor % m_renderAheadLimit]` (`0x10004000`), increments `m_fenceCursor`, and blocks on the fence from `m_renderAheadLimit` frames earlier via `queryWaitDone` (`0x100040C0`).
* **`Renderer::setRenderAheadLimit(uint32_t)` (`0x10033580`):**
  Clamps `limit <= 5` and stores `[ecx+0x5B8] = limit`. Global pointer `g_Renderer` lives at `RendDX9.dll + 0x23D098`.
* **`queryWaitDone(Query*)` (`0x100040C0–0x100040E9`):**
  ```asm
  100040d0: mov eax, DWORD PTR [esi+0x8]    ; IDirect3DQuery9*
  100040d3: mov ecx, DWORD PTR [eax]
  100040d5: push 0x1                        ; D3DGETDATA_FLUSH
  100040d7: push 0x0
  100040d9: push 0x0
  100040db: push eax
  100040dc: call DWORD PTR [ecx+0x1c]       ; GetData()
  100040df: cmp eax, 0x1                    ; S_FALSE
  100040e2: je 0x100040d0                   ; 100% CPU busy-spin!
  ```
* **Impact:** With `m_renderAheadLimit = 2` (vanilla), Frame `N` waits on Frame `N-1`'s fence (1 frame of overlapped CPU/GPU pipelining — best FPS on GPU-bound hardware, ~1 frame of queue latency). With `m_renderAheadLimit = 1`, `(cursor - 1) % 1 == 0`, so Frame `N` waits on Frame `N`'s own fence before starting Frame `N+1` (strict 0-queue sync / lowest possible input-to-photon latency, at the cost of serializing CPU+GPU if GPU-bound). Regardless of the limit, `queryWaitDone` (`0x100040C0`) burns 100% CPU while polling `GetData`, competing with `NetClientThread` and audio. Therefore `pr_qol.dll` **always** replaces `queryWaitDone`'s spin loop with polite `_mm_pause()` / `SwitchToThread()` (when `frame_pacer = 1` or `render_ahead_limit > 0`), defaults `render_ahead_limit = 0` (preserving vanilla `2` for zero FPS regression), and offers `render_ahead_limit = 1` as an opt-in low-latency sync toggle.

### 2.2 Sub-Tick Click & Key-Tap Swallowing at 30 Hz (`PRBF2.exe`)

In `BF2Engine::mainLoop`, `InputManager::update(renderTicks, renderDt)` (`InputManager.cpp:319–322`) calls `deviceManager()->update(10.0f)` on the final simulation pass (`renderDt = 1/30 s = 33.33 ms`). Both `MouseDevice::updateSamples` (`0x006D8300`) and `KeyboardDevice::updateCurrentState` (`0x006AE540`) drain every buffered event up to `10,000 ms` in one sequential loop:

```cpp
// Retail KeyboardDevice::updateCurrentState (0x006AE540):
memcpy(m_previousKeys, m_keys, 256);
while (!m_events.empty()) {
    // if (event.dwTimeStamp >= boundary) break;
    m_keys[event.dwOfs] = (event.dwData >> 7) & 1;
    m_events.pop_front();
}
```

If a player executes a brisk semi-auto click (LMB), quick ADS click (RMB), or fast key tap (`Q`, `R`, `E`, `G`, `1–9`, `Space`, `X`) lasting `< 33.3 ms` (or `< 66.7 ms` on a 2-tick catch-up frame), both `DOWN` and `UP` land in the same drain loop:
1. `DOWN` sets `m_keys[k] = 1` (or `m_buttons |= mask`).
2. `UP` immediately overwrites `m_keys[k] = 0` (or `m_buttons &= ~mask`).
3. `ControlMap` queries `keyDown`/`keyPressed` (`!m_previousKeys[k] && m_keys[k]`) or `buttonDown`/`buttonPressed` and gets **`false`**.

**Fix (`fix_dropped_taps = 1`):**
* Track any button/key that started the tick `UP` (`prev == 0`), received a `DOWN` event during this tick, and also received an `UP` event in the same tick.
* Latch it `DOWN` for that single 30 Hz tick and record it in a deferred-release bitmask/array.
* On the following tick:
  * If no new `DOWN` arrives, clear the bit after `prev` has captured `1` (so `keyReleased`/`buttonReleased` fires cleanly).
  * If a new `DOWN` arrives (rapid double-tap), clear the corresponding `prev` bit so `keyPressed`/`buttonPressed` fires again on the second tap.
* For `KeyboardDevice`, we read the VC7.1 `std::list<DIDEVICEOBJECTDATA>` (`head = [self+0x10]`, `node->next = [node+0]`, `dwOfs = [node+8]`, `dwData = [node+0xC]`, `dwTimeStamp = [node+0x10]`) **read-only** before letting original `KeyboardDevice::update(dt)` drain and free nodes via its own allocator, then apply the 1-tick latch cleanly on `m_keys` (`self+0x18`) and `m_previousKeys` (`self+0x118`).

### 2.3 UDP Socket Kernel Buffers & `SIO_UDP_CONNRESET` (`PRBF2.exe`)

Verified in retail `UDPSocket::create(bool blocking)` (`0x006AD0C0`, prologue `55 8B EC 81 EC 08 01 00 00`):
* Calls `socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP)` (`0x006AD101`), stores the handle at `[this + 0x04]`, calls `bind()` (`0x006AD192`) and `setBlockingMode()` (`0x006AD1B9`), and returns.
* Never calls `setsockopt` for `SO_RCVBUF` or `SO_SNDBUF`, leaving Windows' small default UDP receive buffer (8–64 KB). During 100-player bursts, map loads, or main-thread mutex contention with `NetClientThread` (`NetClient.cpp:987`), kernel receive overflows silently drop incoming UDP packets before `SWConnection::m_recvBuffer` (256 slots) ever receives them.
* Never disables `SIO_UDP_CONNRESET` (`0x9800000C`), so an ICMP Port Unreachable error causes Windows `recv()` to return `WSAECONNRESET`, which `UDPSocket::receive` maps to `0`, prematurely breaking `NetClient::_update`'s packet-drain loop.

**Fix (`net_socket_tuning = 1`):** Detour `UDPSocket::create` (`0x006AD0C0`); upon success, configure `SO_RCVBUF = 524288` (512 KB), `SO_SNDBUF = 262144` (256 KB), and `WSAIoctl(s, SIO_UDP_CONNRESET, &FALSE, ...)` via dynamically resolved `ws2_32.dll` exports (zero new static DLL import dependencies).

### 2.4 Long-Session Frame Interpolation Time Precision (`PRBF2.exe`)

Verified in retail `BF2Engine::mainLoop` (`0x0040D35F–0x0040D385`):
```asm
  40d35f: mov ecx, DWORD PTR ds:0x99e2b8     ; g_system
  40d365: mov eax, DWORD PTR [ecx]
  40d367: call DWORD PTR [eax+0x14]          ; double getExactTime()
  40d36a: fstp DWORD PTR [ebp-0x14]          ; narrowed to float32!
  40d36d: mov ecx, DWORD PTR [esi+0x9c]      ; tickCalculator
  40d373: fld QWORD PTR [ecx+0x10]           ; double prevTickTime
  ...
  40d37d: fstp DWORD PTR [esp]               ; narrowed to float32!
  40d380: push edx
  40d381: call 0x45c190                      ; BF2FrameInterpolator::interpolate(float, float)
```
Inside `BF2FrameInterpolator::interpolate` (`0x0045C1DC`), `exactTime` and `prevTickTime` are ONLY used for `exactTime - prevTickTime`:
```asm
  45c1dc: fld DWORD PTR [ebp+0x8]
  45c1df: fsub DWORD PTR [ebp+0xc]
  45c1e2: fild DWORD PTR [ebp-0x8]           ; m_ticks
  45c1e5: fmul DWORD PTR ds:0x89d7c8         ; 1/30 s
  45c1eb: fdivp st(1), st
```
Because `System::resetExactTime()` runs only at process startup, `exactTime` grows continuously across map changes:
* At 2.3 hours (`8,192 s`), `float32` ULP is `0.977 ms` (~3% of a 33.3 ms sim tick).
* At 4.5 hours (`16,384 s`), `float32` ULP is `1.953 ms` (~6% of a sim tick).

**Fix (`fix_interp_time_precision = 1`):** Detour `BF2FrameInterpolator::interpolate` (`0x0045C190`, prologue `55 8B EC 83 EC 70`), read `double exactTime = g_system->getExactTime()` (`ds:0x99E2B8`, vslot `+0x14`) and `double prevTickTime = tickCalculator->prevTickTime` (`[*(bf2Engine ds:0x986F48) + 0x9C] + 0x10`), subtract in 64-bit `double`, and forward `(static_cast<float>(exactTime - prevTickTime), 0.0f)` to the original function.

### 2.5 Remote Soldier Rotation Interpolation & 360° Seam Fix (`PRBF2.exe`)

Verified in retail `SoldierNetworkable::predict` (`0x0062D3E9`) and `SoldierNetworkable::setPredictedState` (`0x0062CF90`):
1. `predict` computes `facing = (hiRec->facingDegrees - loRec->facingDegrees) * fraction + loRec->facingDegrees` with no ±180° wraparound.
2. Immediately afterward (`0x0062D468`), `setPredictedState(soldier, loRec, hiRec, fraction)` executes:
   ```asm
   62cfc5: mov eax, DWORD PTR [edi+0x44]     ; update2->facingDegrees (UN-INTERPOLATED)
   62cfc8: mov DWORD PTR [esi+0x224], eax    ; soldier->m_facingDegrees
   62cfce: mov edx, DWORD PTR [edi+0x48]     ; update2->lookLeftRightAngle
   62cfd1: mov DWORD PTR [esi+0x240], edx    ; soldier->m_lookLeftRightAngle
   62cfe0: mov edx, DWORD PTR [edi+0x50]     ; update2->lookUpDownAngle
   62cfe3: mov DWORD PTR [esi+0x238], edx    ; soldier->m_lookUpDownAngle
   ...
   62d115: call 0x5a7410                     ; Soldier::updateTransformation()
   62d11c: call 0x5a8630                     ; Soldier::updateCameraTransformation()
   ```
   `Soldier::updateTransformation()` rebuilds the yaw matrix from `m_facingDegrees` while preserving the interpolated translation `getAbsolutePosition()`, completely discarding the interpolated yaw from `predict` and snapping remote soldiers' aim/facing at the 20 Hz server update rate!

**Fix (`fix_remote_soldier_interp = 1`):** Detour `SoldierNetworkable::setPredictedState` (`0x0062CF90`, prologue `55 8B EC 83 EC 08`). After calling the original function, if `update1 != nullptr && update2 != nullptr && soldier != nullptr && fraction >= 0.0f && fraction <= 1.0f`:
* Shortest-arc interpolate `facingDegrees` (`+0x44`, wrapping `f1 - f0` into `[-180, 180]`) into `soldier + 0x224`.
* Linearly interpolate `lookLeftRightAngle` (`+0x48` -> `soldier + 0x240`) and `lookUpDownAngle` (`+0x50` -> `soldier + 0x238`).
* Re-invoke `Soldier::updateTransformation` (`0x005A7410`) and `Soldier::updateCameraTransformation` (`0x005A8630`).

### 2.6 Joystick / HOTAS Disconnect Freeze Fix (`PRBF2.exe`)

Verified in retail `GameControllerDevice::update` (`0x006D6DD0–0x006D6DF6`):
```asm
  6d6dd0: push eax
  6d6dd1: call DWORD PTR [edx+0x1c]     ; Acquire()
  6d6dd4: cmp eax, 0x8007001e           ; DIERR_INPUTLOST
  6d6dd9: jne 0x6d70fd
  6d6de0: mov eax, DWORD PTR [esi+0x3c]
  6d6de3: mov ecx, DWORD PTR [eax]
  6d6de5: push eax
  6d6de6: call DWORD PTR [ecx+0x1c]     ; Acquire()
  6d6de9: cmp eax, 0x8007001e           ; DIERR_INPUTLOST
  6d6dee: je 0x6d6de0                   ; infinite busy-loop!
```
**Fix (`fix_joystick_freeze = 1`):** Verify the 7 bytes `3D 1E 00 07 80 74 F0` at `0x006D6DE9` and patch `74 F0` → `90 90` at `0x006D6DEE` so failed re-acquires fall through to the clean `ret 4` right below (`0x006D6DF0`) and retry next frame.

### 2.7 Missing `m_prevTransformation` Update During Control-Object Replay (`PRBF2.exe`)

Verified in retail `GameClient::handleControlObjectState` (`0x004D4B30`):
* During server-state reconciliation, the replay loop invokes `performMobileCollisionUpdate` (`0x005B3130`) at call site `0x004D4CF2` for each unacknowledged tick, but never updates `SoldierPhysicsNode::m_prevTransformation` (`SoldierPhysicsNode::setPrevTransformation` at `0x006EA310`, vtable `+0x50`) between iterations.
* Consequently, `SoldierResponsePhysics::checkSoldierVsMesh` (`0x006EE4D0`) sweeps a multi-tick straight-line chord from the pre-replay transform to each subsequent replayed tick position. When stepping up curbs, stairs, or uneven terrain, that chord clips through step risers/curb lips that single-tick server stepping clears cleanly, triggering backward position rollback inside `SoldierResponsePhysics::solveImpulse` (`0x006EF3E0`, rollback path at `0x006EF82D–0x006EF88F`).

**Fix (`fix_replay_prev_transform = 0`, opt-in / experimental):** Patch the `0x004D4CF2` `performMobileCollisionUpdate` call site inside `GameClient::handleControlObjectState` to advance `m_prevTransformation` via `IPhysicsNode::setPrevTransformation` (`0x006EA310`, vtable `+0x50`) after each replayed collision tick (mirroring `ResponsePhysicsManager::postFrameUpdate`; unparented on-foot tick 0 is already pinned by `SoldierNetworkable::setNetUpdate`, while vehicles/ziplines/passengers advance starting after tick 0) so subsequent replay and live collision sweeps span one simulation tick, matching the server.

### 2.8 Soldier-vs-Soldier Collision Against 100 ms-Delayed Visual Ghosts (`PRBF2.exe`)

Verified in retail `SoldierResponsePhysics::checkSoldierVsSoldier` (`0x006ED4C0`) and `SoldierResponsePhysics::internalImpulseOn` (`0x006ED190`):
* On the client, remote soldiers are positioned at `WorldPref::mWorldTime - interpTime` (`WorldPref::mWorldTime` at `0x009A7420`, typically `100 ms` behind server time) for smooth visual rendering.
* Retail `checkSoldierVsSoldier` (`0x006ED4C0`) tests the local predicted soldier directly against those delayed remote ghost transforms, and `updateAllObjects` feeds the resulting overlap into `internalImpulseOn` (`0x006ED190`), shoving the local soldier away from where a teammate/enemy *was* 100 ms ago (most noticeable in tight doorways, stairwells, and squad formations) and causing repeated server reconciliation rubber-banding.

**Fix (`fix_soldier_collision_sync = 0`, opt-in / experimental):** Evaluate local-vs-remote soldier overlap against server-aligned network snapshots (referenced to `WorldPref::mWorldTime` `0x009A7420`) rather than 100 ms-delayed interpolated ghosts, while leaving remote soldiers' rendered interpolation transforms completely untouched.

---

## 3. Candidates Evaluated & Intentionally Rejected (or Verified Already Good in Retail)

* **`NetClientThread` sleep / priority (`0x006BE130`) & `NetClient::elapsedMs` (`0x006B73D0`):** Verified in OpenBF2 and retail `PRBF2.exe` — `NetClientThread` already sets `THREAD_PRIORITY_ABOVE_NORMAL` and blocks on `select()` (`SocketManager::sleep`), NOT `Sleep(N)`, and `elapsedMs()` already uses `QueryPerformanceCounter`, NOT `GetTickCount()`.
* **`GhostManager` / `GameClient::predictRemoteObjects` `float32` timestamps:** Verified — `worldTimeMs = WorldPref::getWorldTime() * 1000.0` resets every round (never accumulates server uptime), staying well below `float32`'s `16.77M ms` (`4.66 h`) 1 ms ULP ceiling.
* **`NetClient::_update` (`0x006BE5B0`) receive drain cap:** Verified — already loops `for (;;)` draining the nonblocking UDP socket until `WSAEWOULDBLOCK` with no artificial per-tick packet cap.
* **Altering 30 Hz client→server send rate or `PlayerActionManager` 3-action resend window:** Server ticks at 30 Hz and `PlayerActionManager::m_recvActions[6]` assumes vanilla framing; modifying wire cadence risks disconnects/kicks.
* **Enabling `ClientConnection::m_useAutoPingAdjust` (`0x005B2298`):** Dynamically overwrites `m_interpolationTime`/`m_extrapolationTime` every ~256 packets, fighting PR's Advanced Latency Compensation and our fixed `interp_ms`.
* **Enabling `phy-latencyComp-useRenderAhead = 1`:** Inflates reported latency to compensate for queued GPU frames; eliminating the queued frame directly via `render_ahead_limit = 1` is strictly better.
* **Sub-frame `peakXYAxis` or zoom scaling on vehicle turrets (`RotationalBundle`):** Velocity/acceleration-driven turrets would desync from server `RotationalBundle::maxSpeed` / acceleration dynamics.
* **Changing `NetClient` post-join 3,000 ms keepalive ping cadence:** Modifies server-visible packet rate for minimal client-side benefit.

---

## 4. Wave 2 Forensic Audit & Hardening (OpenBF2 + Retail `PRBF2.exe` Verification)

Live verification against OpenBF2 source and retail `PRBF2.exe` confirmed the following additional items:

* **`ControlMap::getYawFactor` / `getPitchFactor` vtable slots:** Verified at `0x00910E40` in retail `PRBF2.exe` — slots are **`+0xA8` (`0x006B0D10`)** and **`+0xAC` (`0x006B0D20`)**, matching `input_qol.cpp` (fixed stale `+0xB8`/`+0xC0` typo in `mouse_sensitivity_and_optics.md`).
* **`Demo::shouldLockFps()` (`0x00444E70`):** Returns `1` during normal gameplay and `0` only during timedemo playback / uncapped demo mode — confirming `frame_pacer.cpp`'s gating is exact.
* **`Quat::Slerp` (`0x006D9290`):** Already handles quaternion double-cover sign flips (`dot < 0`).
* **`ClientConnection::m_playerInterpolationTime` (`ClientConnection.cpp:321`):** Reads live `io::networkManager->getInterpolationTime()` (`netMgr + 0x50`), confirming client visual interpolation and server-reported lag-comp remain locked together.
* **`NetClient::send()` (`NetClient.cpp:251–257`):** Calls `m_connection->send(m_socket)` synchronously on the main thread under the mutex — no `NetClientThread` `select()` wakeup socket is required.
* **Sibling `Networkable::predict` classes:** Only `RotationalBundleNetworkable::predict` contained the `(m_tail + m_count - 1) & 3 == m_head` extrapolation bug; `SoldierNetworkable::predict` already uses `(m_head + 3) & 3`.
* **`MouseDevice::peakXYAxis` (`MouseDevice.cpp:215–228`):** Intentionally drains `m_peakSamples` on every call because `Soldier::increaseSoldierCameraTransformation` accumulates deltas incrementally; `g_peakQueue.clear()` must be preserved.

**Wave A/B hardening implemented in `pr_qol.dll` / `pr_opti.dll`:**
1. **`runtime/build.sh`:** Added `-mstackrealign` to all 32-bit x86 `-msse2 -mfpmath=sse` builds for safe interop with MSVC 7.1's 4-byte stack alignment.
2. **`patch_util.h`:** Fixed `isReadable()` overflow check and updated `installDetour()` to publish `*outOrigTramp` with release ordering *before* patching `target`.
3. **`window_hook.cpp` / `input_qol.cpp`:** Upgraded to WOW64-safe `GetRawInputBuffer` batching (cap-2048 `PeekMessageA` fallback), fast-path `WM_INPUT` `DefWindowProcA` return, unified `WM_ACTIVATEAPP`/`WM_ACTIVATE`/`WM_SETFOCUS`/`WM_KILLFOCUS` state machine, pure-motion coalescing (eliminating button-UP loss), `WHEEL_DELTA` fractional accumulator, `MOUSE_MOVE_ABSOLUTE` click/wheel preservation, short-`GetRawInputData` guard, `m_active 0 → 1` flush, `axes[3]` zeroing, `DIERR_NOTACQUIRED` recovery, wrap-safe keyboard tap timestamps, and saturation residual reset.
4. **`net_qol.cpp`:** Replaced `while` angle-wrap loops with O(1) finite-guarded `std::remainderf`, guarded all `RotationalBundleNetworkable` record reads, clamped `predictTime < oldest` to ring tail, added reversal protection on extrapolated speed, skipped redundant soldier double-transforms, fixed `interp_ms = 0`/`extrap_ms = 0` preserve modes, added `SIO_UDP_NETRESET` (`0x9800000F`) + `getsockopt` buffer telemetry, locked `qwave.dll` lifecycle (`DestAddr = nullptr`, `QOSRemoveSocketFromFlow`, loader-lock safe detach), and added `IP_TOS` (`0x88` DSCP AF41) fallback for Wine/Linux.
5. **`frame_pacer.cpp` / `overlap_opt.cpp`:** Fixed >100 ms unfocused busy-spin, replaced `queryWaitDone`'s repeated `D3DGETDATA_FLUSH` + `SwitchToThread` storm with single-`FLUSH` calibrated spin + progressive yield + 2.0 s safety escape, demoted `g_psmLane`/`g_soundLane` to `THREAD_PRIORITY_NORMAL` (fixing priority inversion), added Win11 `ProcessPowerThrottling` opt-out + focused `timeBeginPeriod(1)` + hybrid Intel P-core `CpuSet` hint, and added opt-in `pacer_mode` (`0 = fixed`, `1 = reflex`, `2 = latent_vsync`).

