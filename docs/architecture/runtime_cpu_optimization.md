# Runtime CPU Optimization & Targeted Multithreading (`pr_opti.dll` v1.2.1 & OpenBF2)

Evidence-based architecture for boosting real-battle CPU frame rates and frametime smoothness in **Project Reality: BF2** (`PRBF2.exe` + `RendDX9.dll`, Refractor 2) — shipped today as client-side `runtime/pr_opti/pr_opti.dll` + thread-safe `runtime/memory_dll/Memory.dll`, with direct 1:1 portability to **OpenBF2** (`runtime/openbf2/`).

Every priority, cost estimate, and threading boundary below is grounded in live per-subsystem CPU hook profiles from retail `PRBF2.exe` + `RendDX9.dll` (`bench/hook/src/cpu_profiler.cpp`), disassembly verification, and direct OpenBF2 source inspection.

---

## 1. Executive Summary

- **Primary finding:** In real 100-player PR battles, **CPU renderer work — not gameplay simulation — dominates frame time**.
  - On **Omaha Beach** (64p layer, 100-player battle demo): `RenderDraw + RenderPrep` accounts for **68.6%** (`12.45 ms / 18.15 ms`) on retail baseline and **61.9%** (`7.85 ms / 12.69 ms`) even after offline static-batching + HLOD.
  - On **Donbas** (forested, OverGrowth-heavy battle demo, optimized): `RenderDraw + RenderPrep` accounts for **52.0%** (`5.09 ms / 9.79 ms`, plus `~0.93 ms` in uninstrumented transparent/alpha-foliage queues).
  - In live multiplayer at 80–120+ FPS (where 30 Hz `GameClient::update` ticks only run every 3–4 frames instead of every rendered frame as in `syncCameraAndDemo 1` timedemos), **renderer CPU work is ~70–78% of total CPU time**.
- **Top 3 CPU hotspots** across urban and forested battles:
  1. `ObjectDrawer::enqueue` (`StaticMesh::drawVanilla`, `BundledMesh::draw`, `SkinnedMesh::draw`) — **0.97–3.27 ms** *(pure CPU math + queue insertion, zero D3D9 draw calls)*.
  2. `RenderQueues::flushWorld` (`RaShader::applyParameterSet` + `ID3DXEffect` binders + `DrawIndexedPrimitive`) — **1.38–4.85 ms**.
  3. `ObjectDrawer::cullPrep` (frustum query, virtual-call sort, `O(N²)` occluder culling, distance update) — **0.69–2.58 ms** *(runs inside `Renderer::renderFrame()` before `BeginScene()`, zero D3D9 draw calls)*.
- **Measured retail impact (Wave 5 & Wave 6, real 100-player battle maps):**
  - **Wave 5 baseline (`pr_opti.dll` alone, 1440p60 High, 8 maps):** **+86% to +202% Avg FPS** (1.9×–3.0×) on CPU-bound maps (e.g. `omaha_beach` `63.5 → 157.7 FPS`, `fallujah_west` `82.5 → 204.7 FPS`, `donbas` `118.7 → 358.9 FPS`), with zero map or netcode changes. Full table in [benchmark_results.md](../benchmarks/benchmark_results.md).
  - **Wave 6 (`v1.1.0`, frametime smoothness, slim `RaShader` hot path & zero-rebuild `sim_opt`):** On back-to-back Wine 11.23 + DXVK 3.2.1 1080p60 benchmarks vs pre-Wave 6 (`pr_opti.dll` alone), delivers **+3.2% to +3.4% Avg FPS** and **+8.5% to +16.9% 1% low FPS** (`omaha_beach` `148.8/98.5 → 153.8/115.1 FPS`, `p99 10.15 → 8.69 ms`; `donbas` `291.0/173.4 → 300.4/188.1 FPS`, `0.1% low 153.8 → 172.9 FPS`), **-96.4% to -99.996% `ID3DXEffect` fallback ops**, **-99.97% `ObjectMgr` tree rebuilds** (`3,463 → 1` Omaha, `2,330 → 1` Donbas), and **-20.4% to -24.0% `sim_opt` tick time**.
  - **Wave 7–8, Audit & Stutter Pass (`v1.2.0`):** Adds `PrQol_GetRaFastLoopBridge` interop, `FusedMat4Pair` + `UserData` direct upload (`0` remaining `effectFallbackOps`), flat `QuadTree` mirror, incremental `FlatBinTree`, SSE2 `enqueue_opt`, `OverGrowth::update` replacement with cached fast low-LOD builder, `terrain_opt`, `hud_render`, 4-stage lifecycle/concurrency/hook-guard hardening (`-1,250+` net LOC), and 3-stage tail-latency pass (**Wave 7:** `omaha_beach` `163.7/112.8 → 172.7/126.8 FPS`, `donbas` `310.3/191.1 → 347.4/210.2 FPS`; **stutter pass on Omaha:** 1% low `116.7 → 124.9 FPS` `+7.1%`, 0.1% low `77.3 → 109.8 FPS` `+42.0%`, max `15.71 → 11.85 ms` `-24.6%`). Full telemetry in [benchmark_results.md](../benchmarks/benchmark_results.md).
  - **Phases A–E Refactor & Modularization (`f3b0449` → `430ee2c`):** Trimmed `pr_opti.dll` **`1.1M → 804K (-22.7%)`** (`.data 134.5→3.3 KB`, `.tls 14.5 KB→28 B`, `.eh_frame 95.7→55.6 KB`, `cmpxchg8b 83→44`, `and $-8,%esp 69→3`, `0` raw `VirtualProtect`), disabled exceptions/RTTI/async unwind tables with `-ffunction-sections`/`--gc-sections`, scoped `PR_HOOK_ALIGN` to 147 external entrypoints with `-mincoming-stack-boundary=4`, shrank `DirectOp` `88 → 32 B` (out-of-line `DirectOpMeta`, `drawWalkNear` `13.5 → 7.1 KB`), replaced 14.5 KB static `.tls` with Win32 `TlsAlloc`, batched per-bone `SkelLocalStats`, unified shared ABI/SSE/patch headers (`pr_engine_abi.h`, `pr_math_sse.h`, `pr_patch.h`, `pr_vc71.h`), and split all 5 monoliths into **29 focused `.cpp` TUs** (max `1,360` LoC). Same-clock-state 3-map A/B (`fallujah_west`, `vadso_city`, `ascheberg`): **+0.5% to +1.1% Avg FPS** and **-1.3% to -1.7% CPU Submit ms** across all 3 maps (full table in [benchmark_results.md](../benchmarks/benchmark_results.md#11-phases-ae-runtime-refactor--3-map-ab-19201080-wine-1123--dxvk-321-1800-frames)).

---

## 2. Measured Real-Battle CPU Baseline

Measured with `bench/prbench.py timedemo --no-overlay --cpu-profile` (1280×720 windowed, `< 0.1%` profiler overhead: `78.8` vs `78.9 FPS` on Omaha Opti):

### 2.1 Category Rollup (Self-Time per Frame)

| Category | Omaha Base *(4,122 DC)* | Omaha Offline Opti *(1,779 DC)* | Donbas Offline Opti *(1,464 DC)* |
|---|---:|---:|---:|
| **Avg Frame / FPS** | **18.15 ms (55.1 FPS)** | **12.69 ms (78.8 FPS)** | **9.79 ms (102.1 FPS)** |
| **GPU Time** | 6.21 ms | 3.42 ms | 2.51 ms |
| **RenderDraw** *(in `BeginScene`)* | **9.35 ms (51.5%)** | **5.75 ms (45.3%)** | **4.03 ms (41.2%)** |
| **RenderPrep** *(pre-`BeginScene`)* | **3.10 ms (17.1%)** | **2.11 ms (16.6%)** | **1.05 ms (10.8%)** |
| **Sim** (`GameClient::update`, 1 tick/f) | 1.93 ms (10.6%) | 1.84 ms (14.5%) | 1.59 ms (16.2%) |
| **World** (`RagDoll`, `Interp`, `ObjFrame`) | 1.26 ms (7.0%) | 0.94 ms (7.4%) | 0.89 ms (9.1%) |
| **Audio** (`BF2Sound::update`) | 0.52 ms (2.9%) | 0.42 ms (3.3%) | 0.36 ms (3.6%) |
| **Present** (`D3D9::Present`) | 0.01 ms (0.1%) | 0.01 ms (0.1%) | 0.01 ms (0.1%) |
| **Unattributed** *(transp. queues + mainLoop)* | 1.98 ms (10.9%) | 1.64 ms (12.9%) | 1.86 ms (19.0%) |

### 2.2 Top Subsystems (Self-Time & Peak Single-Frame Spike)

| Subsystem | Category | Omaha Base | Omaha Opti *(max)* | Donbas Opti *(max)* | OpenBF2 Source |
|---|---|---:|---:|---:|---|
| `ObjectDrawer::enqueue` | RenderDraw | 3.271 ms | **2.496 ms** *(4.26)* | 0.965 ms *(1.47)* | `Geom/ObjectDrawer.cpp`, `StaticMesh.cpp`, `BundledMeshDraw.cpp`, `SkinnedMesh.cpp` |
| `RenderQueues::flushWorld` | RenderDraw | **4.847 ms** | **2.146 ms** *(3.99)* | **1.380 ms** *(2.32)* | `RendDX9/RenderQueues.cpp`, `RendDX9/Ra/RaShader.cpp` |
| `ObjectDrawer::cullPrep` | RenderPrep | 2.580 ms | **1.550 ms** *(2.55)* | 0.689 ms *(1.04)* | `Geom/ObjectDrawer.cpp` (`updateVisible` + `draw`) |
| `ObjectMgr::updateObjects` | Sim | 1.041 ms | 1.029 ms *(1.86)* | 0.871 ms *(1.77)* | `Scene/Object/ObjectManager.cpp` |
| `OverGrowth::render` | RenderDraw | 0.351 ms | 0.263 ms *(1.59)* | **0.832 ms** *(1.94)* | `Geom/Overgrowth/OverGrowthRender.cpp` |
| `ParticleMgr::update` | RenderPrep | 0.432 ms | 0.470 ms *(1.62)* | 0.281 ms *(0.60)* | `Geom/ParticleSystem/ParticleSystemManager.cpp` |
| `LightMgr::shadowMaps` | RenderDraw | 0.259 ms | 0.204 ms *(0.53)* | 0.429 ms *(0.87)* | `Geom/XpLightManager.cpp` |
| `BF2Sound::update` | Audio | 0.524 ms | 0.420 ms *(1.31)* | 0.357 ms *(1.69)* | `Sound/BfSound.cpp` |
| `RagDoll::update` | World | 0.315 ms | 0.314 ms *(0.96)* | 0.275 ms *(0.82)* | `Animation/BoneAnimation/RagDollTemplate.cpp` |
| `ParticleMgr::draw` | RenderDraw | 0.232 ms | 0.302 ms *(1.47)* | 0.188 ms *(0.39)* | `Geom/ParticleSystem/ParticleSystemManager.cpp` |

---

## 3. Frame Pipeline Map (Refractor 2)

```text
BF2Engine::mainLoop()  [Code/BF2/Game/Main/BF2Engine.cpp]
├─ if (ticks > 0):
│   ├─ frameInterpolator->update(ticks)
│   └─ GameClient::update(ticks, 1/30)
│       ├─ receive(dt) -> stepWorld(dt) (objectMgr->updateObjects, physicsNodeMgr->update, ...)
│       ├─ g_bfSound->update(...)                                  (dispatched to AsyncLane)
│       └─ transmit(...)
├─ pythonHost()->update() / frameEventManager->processEvents(dt)
├─ objectManager->updateObjectsInGrid()
├─ g_ragDollTemplate->updateInstances(...)
├─ objectManager->handleFrameUpdates(dt) / players[i]->handleFrameUpdate(dt)
├─ frameInterpolator->interpolate(...)
└─ BF2Render::render() -> Renderer::renderFrame()
    ├─ [PRE-BeginScene — PURE CPU]
    │   ├─ ObjectDrawer::updateVisible() + ObjectDrawer::draw()   (cullPrep — parallel)
    │   ├─ SkyDome / Weather / Rain / Undergrowth / LightManager::update
    │   ├─ ParticleSystemManager::update(dt)                      (dispatched to AsyncLane)
    │   └─ DecalManager / HudManager / EnvMapManager
    ├─ BeginScene()
    ├─ LightManager::renderShadowMaps()
    ├─ ObjectDrawer::slot_0x18()                                  (enqueue — parallel + merge)
    │   └─ StaticMesh::drawVanilla / BundledMesh::draw / SkinnedMesh::draw -> RenderQueues
    ├─ Terrain::worldBegin() -> OverGrowth::render()              (SSE2 parallel cull + merge)
    ├─ RenderQueues::flushWorldPass()                             (fused direct RaShader submit)
    ├─ Undergrowth::render() / Terrain::worldEnd() / Roads / SkyDome / Decals
    ├─ Transparent Queues + [Join ParticleMgr] -> ParticleSystemManager::onPathDraw()
    ├─ PostProduction / HUD / Nametags
    ├─ EndScene() -> Present()
    └─ GeometryStreamTick -> [Join BfSound AsyncLane]
```

---

## 4. Implemented Architecture (`runtime/`)

### Phase 0 — Thread-Safe Allocator (`runtime/pr_opti/src/memory_opt.cpp` & standalone `runtime/memory_dll/`)
- Retail `Memory.dll` allocates main-thread blocks from unsynchronized `ChunkPools` (`pooled = 1`) and **fatally aborts** if any worker thread ever calls `bf_free` on main-thread memory.
- `pr_opti.dll` integrates a thread-safe per-thread TLS slab + Win32 LFH allocator directly into unmodified stock retail `Memory.dll` at runtime (`memory_opt.cpp`) via atomic 8-byte inline detours on `bf_free`, `getSizeOfAllocation`, and `bf_malloc`, discriminating post-hook allocations via bit 0 of the 4-byte header at `ptr - 4` (unconditionally cleared by stock `Memory.dll`) and safely deferring any rare worker-thread frees of pre-hook `ChunkPools` blocks back to the main thread. This leaves stock `Memory.dll` 100% untouched on disk (preserving PRLauncher file hash checks) while unblocking all Tier 2 worker-thread optimizations. A standalone drop-in `Memory.dll` reference remains in `runtime/memory_dll/` for A/B benchmarking.

### Tier 1 — Single-Threaded Algorithmic Fixes & Direct D3D9 Binding (`runtime/pr_opti/`)
1. **Object Culling & Visibility (`object_drawer_opt.cpp`):**
   - Replaces `O(N²)` occluder vector erasure with single-pass `O(N)` compaction and flattens per-frame occluder plane storage into reused contiguous buffers.
   - Replaces virtual-call `std::sort` comparisons with pre-extracted `uint32_t` key sorting and accelerates spatial queries via `FlatBinTree`.
   - Optimizes `hookVisualDistanceUpdate`: hoists view-matrix lookups, defers `std::sqrt(distSq)` until `objectHandleVisualUpdate` is actually invoked, prefetches `cur[4]`, and avoids per-object `qpcNow()` overhead.
2. **LightManager & Fast Enqueue Paths (`light_mgr_opt.cpp`, `enqueue_opt.cpp`):**
   - Short-circuits `gatherLightsForGeometry` when `visibleLights` is empty.
   - Adds 4-way height-probe caching with per-frame cap, fast `SimpleShadowMap` sampling, fast `BundledMesh` enqueue, and `_mm_prefetch` lookahead in `classifySet`.
3. **Direct D3D9 `RaShader` Bypass & Fused Draw Walk (`ra_shader_opt.cpp`):**
   - Resolves `ID3DXEffect` parameter handles to VS/PS constant registers and sampler stages via `ID3DXConstantTable`, bypassing `ID3DXEffect` per-draw parameter binders (`SetVector`/`SetMatrix`/`CommitChanges`) for StaticMesh, OverGrowth (including shadowed/pointlight `#define` wrappers), BundledMesh, SkinnedMesh, Road, and 3D Water (`RaShaderWaterBase.fx`) shaders.
   - **Slim `executeDirectOps` & SSE Matrix Transpose (Wave 6):** Uses SSE `transpose4x4` / `transpose4x3`, out-of-line cold `MatrixPointerArray` / fallback helpers with static bone scratch storage (cutting the hot `executeDirectOps` stack frame from >2 KB to <192 B), and expands direct bypass to water/shadow shaders (eliminating `-96.4%` to `-99.996%` of `effectFallbackOps`). Direct `SetVertexShaderConstantF` calls intentionally avoid stack coalescing buffers, which proved net slower on DXVK's in-process CS stream (`drawWalkNear` `3,772 → 3,625 ms` on Omaha, `1,252 → 1,236 ms` on Donbas).
   - **Compact Fused `RenderQueue::drawWalkNear` (Wave 6):** Hoists 6 material DIP fields once per material bucket, eliminates per-entry virtual `ApplyInstance`/`Draw` dispatch and redundant `items[idx] = nullptr` writes (reconstructing remaining buckets only if stream-bind fails), and delegates rare `instanceFallbackOps` buckets to the fallback path to keep the inner loop compact in L1 I-cache.
   - **D3D9 SM 3.0 Hardware Instancing (`ra_instancing.{h,cpp}`, `ra_shader_opt.cpp`, Phase 1F):** Dynamically rewrites retail `vs_3_0` bytecode (`stm*`, `leaf`, `trunkstmdetail`, `trunkstmbase`, non-pointlight/non-shadowed) to read per-instance `WorldViewProjection`, `World`, `LightMapOffset`, `WindSpeed`, and `Lights` from a single per-`drawWalkNear` `D3DUSAGE_DYNAMIC` ring-buffer vertex stream (`SetStreamSourceFreq`), with **zero pixel-shader modification** (`PS_StaticMesh` `World = Identity` + `Lights.dir = WorldSunDir` cancels retail `inv(World)*World`, and `PS_Leaf` only reads `Lights.color`). Hooked `StateManager::onLostDevice` (`0x1DFE98`) alongside `onResetDevice` for clean `D3DPOOL_DEFAULT` resource release. Cuts total frame draw calls **`-61.8%` to `-72.2%`** (`omaha_beach` `4,176 → 1,162`, `fallujah_west` `3,030 → 932`, `donbas` `1,856 → 710`) with **`MAE = 0.000`** pixel-exact parity, adding **`+8.6%` to `+11.8%` Avg FPS** / **`+9.2%` to `+11.3%` 1% Low** and **`-15.6%` to `-24.3%` GPU time** on DXVK (and higher on native Windows D3D9).
4. **Zero-Rebuild Simulation & Frame Stability (`sim_opt.cpp`, `frame_opt.cpp`):**
   - **Flat `ObjectMgr::updateObjects` + Deferred Mid-Adds (Wave 5 & 6):** Mirrors the RB-tree into a flat cache-friendly array with incremental add/remove. Defers mid-tick smaller-ID `hookAddObjectToUpdate` inserts via `g_pendingMidAdds` until right after the tick completes, eliminating full 2,300-node tree rebuilds (`rebuilds: 3,569 → 1` Omaha, `2,461 → 1` Donbas).
   - **Dormant `EffectBundle` & Dry-Land Water-Check Skip (Wave 5 & 6):** Skips dormant `EffectBundle` ticks and verified dry-land water checks (`ebCanBeDormant == 2` when `tmpl[0x3F0] == 0`) with position caching and live reparent metadata refresh — cutting `ebActiveCall` `-42.6%` on Omaha and `-62.0%` on Donbas (`sim_opt` `-12.8%` to `-18.7%`).
   - **Flat `PhysicsNodeMgr`, Fast `FrameInterp::update` & Wave 3/4 Frame Passes:** Accelerates `SpriteParticlePrep`, distance-adaptive 3P soldier animation throttling, `Skeleton::executeAnimations`, sleeping-ragdoll skipping, `gasClouds` / `geomStreamTick`, and defaults `optDeferredShaders = false` (eliminating 10–25 ms first-encounter `flushWorld` compile hitches).

### Tier 2 — Targeted Worker-Thread Parallelization (`runtime/common/thread_pool.cpp`, `frame_arena.h`)
**All Direct3D 9 device calls remain strictly on the main thread.**
1. **Lock-Free Hybrid-Spin `ThreadPool` & `AsyncLane` (Wave 6):** Replaces condition-variable wakeups with atomic generation counters and a short `THREAD_PRIORITY_NORMAL` `_mm_pause()` spin (~30 µs on `ThreadPool` workers between tight intra-frame dispatches, ~35–50 µs on main-thread join, and zero idle spin on once-per-frame `AsyncLane` workers so they never contend with `flushWorld` on SMT siblings) — cutting OS wake jitter and slashing `ParticleMgr::draw` peak spikes (`5.27 → 0.80 ms`) without hurting main-thread throughput.
2. **Parallel `ObjectDrawer::cullPrep` (`object_drawer_opt.cpp`):** Parallel grid culling and occluder sphere/box testing across worker threads with deterministic main-thread compaction.
3. **Parallel `ObjectDrawer::enqueue` (`enqueue_opt.cpp`):** Parallel `StaticMesh`, `BundledMesh`, and `SkinnedMesh` queue preparation using thread-local `FrameArena` bump pools, per-worker queue append buffers, active `WindAffector` sphere snapshots, optional 64-bit camera-relative double-precision WVP (cooperating with `pr_qol.dll` for 4km–8km maps), and deterministic main-thread queue merge before `flushWorldPass()`.
4. **Parallel `OverGrowth::render` (`overgrowth_opt.cpp`):** 6-plane SSE2 `frustumContainsSphereSSE`, pre-`fdiv` distance rejection, worker-offloaded LOD `ratio`/`sqrt`/`lodFadeState` updates, `closeDistFade == 0` full-3D mesh fix, and parallel `StaticMesh` queueing reusing the thread-local queue merge.
5. **Async `ParticleMgr` & End-of-Frame `BfSound` Overlap (`overlap_opt.cpp`, `frame_opt.cpp`):** Runs `ParticleSystemManager::update` asynchronously until `ParticleMgr::draw`, and runs `BfSound::update` on an `AsyncLane` whose join is deferred all the way to `hookGeomStreamTick` right after `Present()`, giving audio the entire render + present budget to finish off-thread.

```text
Main Thread:   [Sim/World] -> [cullPrep] -> [BeginScene+Shadows] -> [Merge] -> [Fused RaShader flushWorld] -> [Join PSM + Draw] -> [Present] -> [Join Audio]
Worker 1..N:                  [cullPrep]    [Parallel enqueue + OverGrowth SSE cull/fade]                     [idle]
AsyncLane:     [BfSound::update -----------------------------------------------------------------------------------------------------------------> complete]
               [ParticleMgr::update ------------------------------------------------------------------------> complete]
```

---

## 5. Explicit Non-Goals (What *Not* to Multithread)

| Subsystem | Why Not Multithread |
|---|---|
| `GameClient::stepWorld` / `ObjectMgr::updateObjects` | Deep cross-object mutation, weak pointers, deferred destroy lists, deterministic network prediction order. Attacked via single-threaded flat zero-rebuild iteration + dormant skips (`sim_opt.cpp`) instead. |
| `Game::updateWorldCollision` / `PhysicsNodeMgr` | Shared spatial grid & collision response caches; too small on the client to justify synchronization overhead. |
| D3D9 device calls in `RenderQueues::flushWorld` | `IDirect3DDevice9` is inherently single-threaded (`D3DCREATE_MULTITHREADED` adds a global lock and hurts FPS). Attacked via direct `RaShader` bypass + compact fused `drawWalkNear` + offline `static-batch` instead. |

---

## 6. Tracks 1–4 Refactor, Untouched Hot-Paths & Modular TU Layout

Following Phase E (`24acdfa`), Tracks 1–4 landed correctness fixes, untouched runtime FPS wins, culling/enqueue/OverGrowth SSE2 polish, load-time wins, and clean TU modularization (`ad7f66f`, `d92e41a`, `b9ebb7d`, `a446a09`, plus Phase 4C):
- **Track 1 (Correctness & Footprint):** `d3d9.dll` shrunk **`288 KB → 52 KB`** (dropped `libstdc++`, explicit default visibility on `.def` exports); fixed `ra_instancing.cpp` fallback-RS state & `InstanceBufferRing::map` order; pointer-stable flat `PassPlanCache` + 1-slot MRU; `ThreadPool` worker TID array (no static TLS) & `needed`-capped wakeups; complete map-transition resets; `pr_vc71.h` region-cached `walkVc71Tree`; `pr_patch.h` `ScopedProtect` + `writeRel32Instr`; `sim_opt` O(1) LIFO flat physics nodes; `interp_skel` 1-`sin` slerp & SSE2 compare; tear-free atomic `overlap_opt` shutdown stats.
- **Track 2 (Zero-Light `soundLane` Gate & `gatherLightsForSphere` Short-Circuit):** Verified against retail `RendDX9.dll` (`0x100f3ff0`, vtable `0x21AAF0` slot 7) that `PSM::onPathDraw` has zero `ObjectManager` references outside `gatherLightsForSphere`, which exits immediately when `visibleLights` (`+0x1D4 == +0x1D8`) is empty. Bypassing the `soundLane` wait and short-circuiting empty-light sphere queries slashed **`ParticleMgr::draw` by `-30%` to `-42%`** across all 3 hotzone maps (`drawBypass=6087–6405`, `sphereSkips=37.8K–66.1K`).
- **Track 3 (Culling, Enqueue, OverGrowth & Instancing):** Parallelized `cullerB` (`od_grid_cull.cpp`, 128-entry chunks), `_mm_prefetch` on `FlatBinLeaf` & `enqueueStaticMeshBatchImpl`, 4-wide SoA SSE2 occluders (`OccluderPlaneSoA4`, kept naturally aligned for 32-bit `std::vector` with `_mm_loadu_ps` + exact NaN-preserving `_mm_cmpnle_ps`), 64 B-aligned `g_hiddenFlags`, `FlatPtrMap` replacing `std::unordered_map`, dual-grain SkinnedMesh/StaticMesh enqueue, hoisted object-space frustum planes, fused `OverGrowth` cell loops with 96 B dual-cache-line prefetch & SSE2 `packFastRebuildJob`, and growable power-of-2 `RaShader` material hash table (kept singleton instancing active to avoid extra shader switches).
- **Track 4C (Shared Helpers & Modular Splits):** Consolidated `nextPow2(n, minCap)`, `fnv1a64`, `ieqLit` into `pr_vc71.h`; `LightManager` offsets into `pr_offsets.h`; `InterpEntryRaw`, `FrameInterpRaw`, `fieldAt`/`cfieldAt`, `getRootParentInline`, `getObjAbsPosFast` into `pr_engine_abi.h`; `<d3d9.h>` `D3DRS_*` enums in `ra_shader_opt.cpp`/`ra_ctab_plan.cpp`; `ThrottleCache` in `anim_lod_opt.cpp`; and split oversized TUs cleanly:
  - `sim_opt.cpp` → `sim_opt_internal.h`, `sim_phys_nodes.cpp`, `sim_interp_snap.cpp`
  - `interp_skel_opt.cpp` → `interp_skel_internal.h`, `frame_interp_opt.cpp`, `skel_anim_opt.cpp`
  - `load_opt.cpp` → `fx_cache.{h,cpp}` + `load_opt.cpp`
  - `tex_prefetch_opt.cpp` → `prefetch_mem_stream.{h,cpp}`, `prefetch_zip.{h,cpp}` + `tex_prefetch_opt.cpp`

---

## 7. Configuration (`pr_opti.ini`) & OpenBF2 Porting

All passes are individually toggleable via `pr_opti.ini` (matching [`runtime/common/config.h`](../../runtime/common/config.h)) or `PR_OPTI_FLAGS` (e.g. `cull=1,sim=1,rashader=1,mt_cull=1,mt_enq=1,mt_ovl=1,mt_og=1,threads=4`), and `L1`–`L11` load-time optimizations are documented in [load_time_optimization.md](load_time_optimization.md). Opt-in visual polish flags (all off / neutral by default to preserve `MAE = 0.000` parity and protect fillrate-limited iGPUs):

- `smooth_lod=0` / `smooth_lod_ms=250` (`lod_fade_opt.{h,cpp}`): complementary Interleaved Gradient Noise (IGN) screen-door `ps_3_0` cross-fades for `StaticMesh` and opaque `BundledMesh` LOD transitions plus single-pass `0% -> 100%` cull-distance fade-in for distant `StaticMesh` objects/trees (`StaticObjects.con`). Negligible GPU impact (non-transitioning meshes stay on the hardware-instanced fast path).
- `terrain_detail_lod=0` (`terrain_opt.cpp`): raises `TerrainCuller::param14` (`lod 0` floor) from ~75 m to 320 m (`param18 = 430`) to match `TerrainShader_Hi.fxh`'s hardcoded 300 m `FullDetail -> LowDetail` fade boundary with zero shader edits (recommended for dedicated GPUs; heavier midground terrain fillrate on iGPUs).
- `lod_scale=1.0` (`enqueue_opt.cpp`): optional RAII-scoped LOD distance multiplier (`[0.5, 4.0]`) for `StaticMesh` (`Renderer+0x8B0`) and `BundledMesh` (`Renderer+0x8B4`), leaving `SkinnedMesh` untouched.

For direct C++ source integration into OpenBF2, see [`runtime/openbf2/README.md`](../../runtime/openbf2/README.md).
