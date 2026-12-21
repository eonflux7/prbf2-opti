# OpenBF2 CPU Optimization & Targeted Multithreading Plan

Evidence-based plan for boosting real-battle CPU frame rates in **OpenBF2** (targeting PR:BF2 100-player battles) without a full engine or renderer rewrite. Every priority, cost estimate, and threading boundary below is grounded in live per-subsystem CPU hook profiles from retail `PRBF2.exe` + `RendDX9.dll` (`bench/hook/src/cpu_profiler.cpp`) and direct source inspection of `/home/eon/Projects/OpenBF2`.

---

## 1. Executive Summary

- **Primary finding:** In real 100-player PR battles, **CPU renderer work—not gameplay simulation—dominates frame time**.
  - On **Omaha Beach** (64p layer, 100-player battle demo): `RenderDraw + RenderPrep` accounts for **68.6%** (`12.45 ms / 18.15 ms`) on retail baseline and **61.9%** (`7.85 ms / 12.69 ms`) even after offline static-batching + HLOD (`staging_battle`).
  - On **Donbas** (forested, OverGrowth-heavy battle demo, optimized): `RenderDraw + RenderPrep` accounts for **52.0%** (`5.09 ms / 9.79 ms`, plus `~0.93 ms` in uninstrumented transparent/alpha-foliage queues).
  - In live multiplayer at 80–120 FPS (where 30 Hz `GameClient::update` ticks only run every 3–4 frames instead of every rendered frame as in `syncCameraAndDemo 1` timedemos), **renderer CPU work is ~70–78% of total CPU time**.
- **Top 3 CPU hotspots** across both urban and forested battles:
  1. `ObjectDrawer::enqueue` (`StaticMesh::drawVanilla`, `BundledMesh::draw`, `SkinnedMesh::draw`) — **0.97–3.27 ms** *(pure CPU math + queue insertion, zero D3D9 draw calls)*.
  2. `RenderQueues::flushWorld` (`RaShader::applyParameterSet` + `ID3DXEffect` binders + `DrawIndexedPrimitive`) — **1.38–4.85 ms**.
  3. `ObjectDrawer::cullPrep` (frustum query, virtual-call sort, `O(N²)` occluder culling, distance update) — **0.69–2.58 ms** *(runs inside `Renderer::renderFrame()` before `BeginScene()`, zero D3D9 draw calls)*.
- **Key architectural takeaway:** A **two-tier approach**—(1) surgical single-threaded algorithmic fixes in `ObjectDrawer`, mesh submission, and `RaShader`, followed by (2) targeted worker-thread parallelization of pure-CPU culling, mesh queue preparation, and disjoint pre-`BeginScene` updates—can cut CPU frame times by **~35–45% (+45–75% FPS)** **without** multithreading D3D9 or rewriting gameplay/physics simulation.

---

## 2. Measured Real-Battle CPU Baseline

Measured with `bench/prbench.py timedemo --no-overlay --cpu-profile` (1280×720 windowed, GE-Proton10-34, 42 hierarchical hooks across `PRBF2.exe` + `RendDX9.dll`, verified `< 0.1%` overhead: `78.8` vs `78.9 FPS` on Omaha Opti).

### 2.1 Category Rollup (Self-Time per Frame)

| Category | Omaha Base *(1200f, 4,122 DC)* | Omaha Opti *(3136f, 1,779 DC)* | Donbas Opti *(1200f, 1,464 DC)* |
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
| `Game::updateWorldCollision` | Sim | 0.296 ms | 0.264 ms *(0.69)* | < 0.08 ms | `Game/Main/Game.cpp`, `Physics/ResponsePhysicsManager.cpp` |
| `ObjectMgr::frameUpdates` | World | 0.236 ms | 0.209 ms *(0.51)* | 0.212 ms *(0.32)* | `Scene/Object/ObjectManager.cpp` |

### 2.3 Timedemo vs. Live Multiplayer Scaling
In `syncCameraAndDemo 1` timedemos (`demo.renderFps 30`), `ticks = 1` on **every rendered frame** (`calls/f = 1.00` for `GameClient::update`, `ObjectMgr::updateObjects`, `BF2Sound::update`, `Game::updateWorldCollision`). In live multiplayer at 90–120 FPS, 30 Hz simulation ticks fire only once every 3–4 frames (`calls/f ≈ 0.25–0.33`), so `Sim + Audio` averages `~0.6–0.8 ms/frame` rather than `~2.25 ms/frame`. Optimizing the per-frame renderer path therefore delivers an even larger real-world FPS multiplier in live play.

---

## 3. Frame Pipeline Map (OpenBF2)

```text
BF2Engine::mainLoop()  [Code/BF2/Game/Main/BF2Engine.cpp:2172]
├─ if (ticks > 0):
│   ├─ frameInterpolator->update(ticks)
│   └─ GameClient::update(ticks, 1/30)  [Game/GameClient/GameClient.cpp:386]
│       ├─ receive(dt)
│       ├─ stepWorld(dt) -> events, triggers, gameLogic, objectMgr->updateObjects,
│       │                   physicsNodeMgr->update, predictRemote, updateWorldCollision
│       ├─ g_bfSound->update(...)       [Sound/BfSound.cpp:333]
│       └─ transmit(...)
├─ pythonHost()->update()
├─ frameEventManager->processEvents(dt)
├─ objectManager->updateObjectsInGrid()
├─ g_ragDollTemplate->updateInstances(...)   [Animation/BoneAnimation/RagDollTemplate.cpp:151]
├─ objectManager->handleFrameUpdates(dt)
├─ players[i]->handleFrameUpdate(dt)
├─ frameInterpolator->interpolate(...)
└─ BF2Render::render() -> Renderer::renderFrame()  [RendDX9/BF2Render.cpp:2329]
    ├─ [PRE-BeginScene — PURE CPU]
    │   ├─ ObjectDrawer::updateVisible() + ObjectDrawer::draw()   (cullPrep: 1.55–2.58 ms)
    │   ├─ SkyDome / Weather / Rain / Undergrowth / LightManager::update
    │   ├─ ParticleSystemManager::update(dt)                      (0.28–0.47 ms, peak 1.62 ms)
    │   ├─ DecalManager::update / HudManager::framePrep / EnvMapManager::update
    ├─ BeginScene()
    ├─ LightManager::renderShadowMaps()                           (0.20–0.43 ms)
    ├─ ObjectDrawer::slot_0x18()                                  (enqueue: 0.97–3.27 ms — PURE CPU)
    │   └─ StaticMesh::drawVanilla / BundledMesh::draw / SkinnedMesh::draw -> RenderQueues
    ├─ Terrain::worldBegin()
    ├─ OverGrowth::render()                                       (0.26–0.83 ms, peak 1.94 ms)
    ├─ RenderQueues::flushWorldPass()                             (1.38–4.85 ms — D3D9 submit)
    ├─ Undergrowth::render() / Terrain::worldEnd() / Roads / SkyDome / Decals
    ├─ Transparent Queues + ParticleSystemManager::onPathDraw()   (0.19–0.30 ms, peak 1.47 ms)
    ├─ PostProduction / HUD / Nametags
    └─ EndScene() -> Present()                                    (0.01 ms)
```

---

## 4. Prerequisite: Thread-Safe Allocator (`Memory.dll`)

**Blocker located in:** `OpenBF2/Code/BF2/Memory/Memory.cpp` (`bf_malloc` lines 215–257, `bf_free` lines 273–302).

- On the main thread, `bf_malloc` allocates from unsynchronized `ChunkPools` and sets `header.pool.pooled = 1`.
- On any other thread, `bf_malloc` falls back to `std::malloc` (`pooled = 0`), **and if a worker thread calls `bf_free` on any block originally allocated on the main thread** (e.g., `std::vector` growth/shrink on a mesh, particle emitter, or ragdoll), `bf_free` triggers a **fatal error**:
  ```cpp
  if (thread != s_mainThreadId) {
      std::sprintf(message, "memory.dll: thread %d is deallocating main thread memory", ...);
      memoryError(false, message);
  }
  ```
- **Fix (1-file change):** Replace `ChunkPools` in `Memory.cpp` with a modern lock-free / thread-local slab allocator (`mimalloc` or `rpmalloc`, or `BF2_MEMORY_PASSTHROUGH` backed by a fast thread-safe CRT allocator). Keep `Memory.dll` ABI exports unchanged.
- **Benefit:** Eliminates all cross-thread allocation/free crashes before introducing any worker threads, and improves main-thread allocation speed as a bonus.

---

## 5. Phase 1 (Tier 1) — Zero-Rewrite Single-Threaded Algorithmic Fixes

Implement and benchmark Phase 1 **before** introducing threads. Every item is localized to 1–2 files, preserves 100% single-threaded determinism, and attacks the exact code measured as hottest.

### 1A. `ObjectDrawer` Culling, Sorting & Occluder Arena (`1.55–2.58 ms` target)
**File:** `OpenBF2/Code/BF2/Geom/ObjectDrawer.cpp`
1. **Fix `O(N²)` occluder culling erasure** (`objectDrawerCullObjects`, lines 1127–1205):
   - Retail code calls `set.erase(set.begin() + index)` inside a `while` loop over `m_visibleSet` and `m_drawSet`, shifting thousands of pointers on every occluded object.
   - Replace with a single-pass in-place compaction (`size_t write = 0; if (!hidden) set[write++] = object; ... set.resize(write);`) — preserves exact survivor order in `O(N)`.
2. **Eliminate `O(N log N)` virtual calls in `objectDrawerSort`** (lines 299–337):
   - Retail `ObjectDrawerGeometrySortKey` invokes virtual `geometry->vtable[0x38/4]()` twice per `std::sort` comparison and violates strict weak ordering when geometry is null.
   - Pre-extract a reusable `std::vector<std::pair<uint32_t, world::IObject*>>` (key `0` or `UINT32_MAX` for null geometry), sort by `uint32_t` key (or 2-pass radix sort when `N > 256`), and write pointers back.
3. **Flatten per-frame occluder plane storage** (`objectDrawerBuildOccluders`, lines 1009–1122):
   - Retail constructs a local `std::vector<Plane3> planes` and pushes it into `std::vector<std::vector<Plane3>> m_vector50` for every occluder every frame (heap alloc + double indirection during inner test loops).
   - Replace with two reused flat arrays: `std::vector<Plane3> m_occluderPlanes` and `std::vector<std::pair<uint32_t, uint32_t>> m_occluderRanges` (start, count). Clear with `.clear()` (retaining capacity).
4. **Vectorize / early-out inner plane tests & distance update:**
   - In `objectDrawerVisualDistanceUpdate` (lines 257–295), hoist `view->getViewMatrixPtr()` out of the loop (currently fetched via virtual call on every object!).

**Expected Phase 1A saving:** **~0.5–1.0 ms** on Omaha Opti (`~1.0–1.5 ms` on Omaha Base).

### 1B. Mesh Enqueue Fast-Paths (`0.97–3.27 ms` target)
**Files:** `OpenBF2/Code/BF2/Geom/StaticMesh.cpp`, `BundledMeshDraw.cpp`, `SkinnedMesh.cpp`, `XpLightManager.cpp`
1. **Cache inverse world transform on `StaticMesh`** (`StaticMesh.cpp` `prepareView()` / `drawVanilla()`, lines 2138–2206):
   - Static map props never move, yet `StaticMesh` recomputes `fullInvert(*m_transform)` every frame. Cache `m_invTransform` with a dirty bit invalidated only by `setGeometryTransformation`.
2. **Fast-path empty dynamic light list** (`StaticMesh.cpp:2144`, `BundledMeshDraw.cpp:261`, `SkinnedMesh.cpp:1647`, `XpLightManager.cpp:6289`):
   - When `g_LightManager->visibleLights.empty()` (true for most outdoor daylight frames), skip `gatherLightsForGeometry()` virtual dispatch + bounding-sphere queries entirely (`m_lights.clear()` is already a 1-instruction no-op when empty).
3. **Avoid redundant COM `AddRef`/`Release` churn in `RenderQueueEntry`:**
   - Every frame, `StaticMesh::drawVanilla` calls `staticMeshSwapD3DTexture` (`AddRef`/`Release`) on lightmap/texture pointers that are already owned for the duration of the frame by `StaticMesh` / `StaticMeshMaterial`. Using non-owning raw pointers inside the transient per-frame `RenderQueueEntry` (cleared at frame end) removes thousands of atomic refcount ops per frame.

**Expected Phase 1B saving:** **~0.4–0.8 ms** on Omaha Opti (`~0.7–1.2 ms` on Omaha Base).

### 1C. Bypass `ID3DXEffect` Per-Draw Parameter Binders (`1.38–4.85 ms` target)
**Files:** `OpenBF2/Code/BF2/RendDX9/Ra/RaShader.cpp` (lines 1220–1346), `RenderQueues.cpp` (lines 1571–1640)
- **Root cause:** On every draw call inside `RenderQueue::drawWalkDefault()`, `RaShader::applyInstanceParameters` and `applyTemplateParameters` walk 5 `RaBoundParameter` vectors, dispatching a virtual binder (`raBindVec4`, `raBindTexture`, `raBindFloat`, `raBindVec3`, etc.) per parameter into `ID3DXEffect::SetVector` / `SetFloatArray` / `SetTexture`, followed by `CommitChanges()` / `DrawIndexedPrimitive()`.
- **Fix (self-contained inside `RaShader`):**
  1. At shader-build time (when techniques are compiled/loaded), inspect each bound parameter's `D3DXHANDLE` via `ID3DXConstantTable` to resolve its exact VS/PS constant register (`RegisterIndex`, `RegisterCount`, `RegisterSet`: VS float, PS float, Sampler stage).
  2. During `drawWalkDefault()`, keep `ID3DXEffect::Begin` / `BeginPass` for shader + render-state setup on shader/technique switches, but for per-material and per-instance parameter updates write directly to `m_device->SetVertexShaderConstantF` / `SetPixelShaderConstantF` / `SetTexture` via a small **dirty-shadow register cache** (skipping redundant identical writes across consecutive draws).
  3. Cache `primitiveCount`, `startIndex`, `numVertices`, `minIndex`, `baseVertex`, `type` in a flat POD struct on `StaticMeshMaterial` instead of making **7 virtual getter calls per draw** inside `RaShader::draw()` (lines 1329–1341).

**Expected Phase 1C saving:** **~0.7–1.2 ms** on Omaha Opti (`~1.8–2.5 ms` on Omaha Base; `~0.5–0.8 ms` on Donbas Opti).

**Total Phase 1 (Single-Threaded) Expected Gain:** **~1.6–3.0 ms saved** on Omaha Opti (**+15–28% FPS**), **~3.5–5.0 ms saved** on retail unoptimized Omaha (**+24–38% FPS**), zero multithreading complexity.

---

## 6. Phase 2 (Tier 2) — Targeted Multithreading (No D3D9 Threading Required)

Introduce a lightweight persistent worker pool (e.g., 4–6 threads pinned to physical cores, low-latency futex/condvar + spin wake) using the thread-safe `Memory.dll` from Section 4. **All Direct3D 9 device calls remain strictly on the main thread.**

### 2A. Parallel `ObjectDrawer::cullPrep` (Occluder Testing)
**File:** `OpenBF2/Code/BF2/Geom/ObjectDrawer.cpp`
- After `objectDrawerQueryGrid` + `objectDrawerBuildOccluders` (which builds the read-only flat `m_occluderPlanes` buffer), partition `m_visibleSet` (and `m_drawSet`) into chunks of 128–256 objects across worker threads.
- Each worker evaluates sphere + 8-corner `BoxCorners` tests against the read-only occluder planes and writes `uint8_t hidden[i]`.
- Main thread performs the single `O(N)` compaction pass.
- **Safety notes:** Make sure `occlusionGeometryLocalBounds` / `meshBoundsFinalize` has no lazy dirty-bit write race (finalize bounds at load/transform-update time or pre-finalize in a cheap check).

### 2B. Parallel `ObjectDrawer::enqueue` (`StaticMesh` / `BundledMesh` / `SkinnedMesh`)
**Files:** `ObjectDrawer.cpp`, `StaticMesh.cpp`, `BundledMeshDraw.cpp`, `SkinnedMesh.cpp`, `RenderQueues.cpp`
- **Why this is the highest-value MT target:** `ObjectDrawer::slot_0x18` (`2.50 ms` on Omaha Opti, peak `4.26 ms`) runs 100% pure CPU work (LOD selection, matrix math, `SkinnedMesh::updateBonePalettes()`, `BundledMesh` height/shadow sampling, light gathering, per-material frustum culling, `RenderQueueEntry` population) and makes **zero D3D9 draw calls**.
- **Design (lock-free hot loop):**
  1. **Main-thread pre-pass (cheap):** Scan visible objects for the rare first-time lazy resource init (`!m_dword26C && !m_byte35A` -> `loadLightmap()` on `StaticMesh`, or first-time `m_heightFrame` terrain query if `HeightmapCluster` has mutable scratch). Virtually 0 objects trigger `loadLightmap()` after the first few seconds on a map.
  2. **Parallel worker pass:** Partition `m_visibleSet` + `m_drawSet` across workers (`k` threads). Each worker receives:
     - A thread-local bump arena for `RenderQueueEntry` allocations (`ThreadRenderEntryPool`, reset every frame in `O(1)`).
     - A thread-local array of per-queue `std::vector<RenderQueueEntry*>` append buffers (indexed by `queueId`, 0..N).
     - Thread-local counters (`m_culledMaterials`, stats) summed after the barrier.
  3. **Main-thread merge (trivial):** Concatenate each worker's per-queue pointer vectors into the canonical `RenderQueue::entries` in deterministic worker order (`worker 0, 1, ..., k-1`), then run `RenderQueues::flushWorldPass()` on the main thread as usual.
- **Shared-state checklist to verify before enabling:**
  - `g_LightManager->visibleLights` and `sampleSimpleShadowMap*`: read-only during `slot_0x18` (mutated only in `LightManager::update()` earlier in the frame).
  - `IRenderView` getters (`getViewMatrixPtr`, `getFrustumPtr`, `getInverseZoom`): read-only during `slot_0x18`.
  - `StaticMeshMaterial` / `BundledMesh` / `SkinnedMesh` instances: unique per `IObject*` in `m_visibleSet`/`m_drawSet` (verify no duplicate `IObject*` entries across `m_visibleSet` and `m_drawSet`, and isolate any shared template-level mutable fields such as `staticMeshMaterialShader(material)` on water meshes by moving that 1 pointer onto `RenderQueueEntry`).
  - `rendererFrameOrdinal()` / stats increments: switch stats counters to thread-local or skip in release.

### 2C. Overlap Disjoint Pre-`BeginScene` Subsystems (`~1.2 ms` pool)
**Files:** `BF2Engine.cpp`, `RendDX9/BF2Render.cpp`, `ParticleSystemManager.cpp`, `RagDollTemplate.cpp`, `BfSound.cpp`

While the main thread runs `ObjectDrawer::cullPrep` (and `LightManager::renderShadowMaps`), dispatch three completely independent CPU subsystems onto worker threads:
1. **`ParticleSystemManager::update(dt)`** (`0.47 ms`, spikes to `1.62 ms` in heavy smoke/explosions):
   - Reads `RenderView` (copied snapshot), `WindManager`, and `HeightmapCluster`; mutates only its own particle pools & `m_renderBuckets[0..9]`.
   - Join before `particleSystemManagerBeginFrame()` / `onPathDraw()`.
   - *(Bonus)* Within `psm_update`, the 10 independent render buckets / emitter instances can also be parallelized if smoke counts spike further.
2. **`RagDollTemplate::updateInstances(...)`** (`0.31 ms`, spikes to `0.96 ms`):
   - Only reads `viewerPos`/`viewerDir` and world static collision (read-only); updates each `RagDoll` instance's bone transforms.
   - Join before `ObjectDrawer::enqueue` (so `SkinnedMesh::updateBonePalettes()` sees fresh ragdoll bones).
3. **`BfSound::update(...)`** (`0.42 ms`, spikes to `1.31 ms`):
   - Snapshot `listener` matrix, `velocity`, `windActive`, and `steps` on the main thread in `GameClient::update`; push the sound-engine update (`engine()->update(steps)`) to a dedicated async audio update task (or worker job) guarded by a mutex around `ISoundEngine` creation/play calls.

```text
Main Thread:   [Sim/World] -> [ObjectDrawer::cullPrep] -> [Barrier] -> [BeginScene + ShadowMaps] -> [Parallel Enqueue Merge] -> [RenderQueues::flushWorld] -> [Present]
Worker 1..N:                  [cullPrep slices]           [Join]       [Parallel ObjectDrawer::enqueue + OverGrowth prep]       [idle / next async audio]
Worker Aux:                   [ParticleMgr::update + RagDoll::update + Sound::update]
```

### 2D. Parallel `OverGrowth::render` Prep (`0.83 ms` on Donbas, peak `1.94 ms`)
**File:** `OpenBF2/Code/BF2/Geom/Overgrowth/OverGrowthRender.cpp`
- On forested maps (`donbas`, `operation_falcon`, `fields_of_kassel`), `OverGrowth::render` is the #4 CPU hotspot.
- Cell-level frustum culling, distance fading, LOD selection, and `StaticMesh::draw` (`+0x18`) queueing across OverGrowth cells can run in parallel using the **exact same thread-local `RenderQueueEntry` bump pool + queue merge** built for Phase 2B.

---

## 7. Explicit Non-Goals (What *Not* to Multithread)

| Subsystem | Timedemo Cost | Live 90 FPS Cost | Why Not Multithread |
|---|---:|---:|---|
| `GameClient::stepWorld` / `ObjectMgr::updateObjects` | 1.03 ms | ~0.34 ms | Deep cross-object mutation, weak pointers, deferred destroy lists, deterministic network prediction order. Huge rewrite risk for `< 4%` live FPS gain. |
| `Game::updateWorldCollision` / `PhysicsNodeMgr` | 0.43 ms | ~0.14 ms | Shared spatial grid & collision response caches; too small on the client to justify synchronization cost. |
| D3D9 device calls in `RenderQueues::flushWorld` | 2.15 ms | 2.15 ms | D3D9 `IDirect3DDevice9` is inherently single-threaded (multithreaded D3D9 device flag adds a global lock and *hurts* FPS). Attack via Phase 1C (`ID3DXEffect` bypass) + offline `static-batch` instead. |

---

## 8. Projected Impact Summary

Conservative estimates combining Phase 1 (algorithmic) + Phase 2 (targeted MT on a 4+ core CPU):

| Scenario | Current Measured | After Phase 1 *(1T fixes)* | After Phase 1 + 2 *(+ targeted MT)* | Net Speedup |
|---|---:|---:|---:|---:|
| **Omaha Beach — Opti (`staging_battle`)** | 12.69 ms (78.8 FPS) | ~10.3–10.8 ms (93–97 FPS) | **~7.5–8.5 ms (118–133 FPS)** | **+50% to +68%** |
| **Donbas — Opti (`staging_battle`)** | 9.79 ms (102.1 FPS) | ~8.2–8.6 ms (116–122 FPS) | **~6.0–6.8 ms (147–166 FPS)** | **+44% to +62%** |
| **Omaha Beach — Retail Baseline** | 18.15 ms (55.1 FPS) | ~13.5–14.5 ms (69–74 FPS) | **~10.0–11.0 ms (91–100 FPS)** | **+65% to +80%** |
| **Live 100p Multiplayer (90–120+ FPS)** | *(Sim ~3× rarer)* | +20–30% FPS | **+55% to +85% FPS** | Higher ceiling & much cleaner 1% lows |

---

## 9. Implementation Order & Verification Protocol

1. **Step 0 — Complete 4-map CPU baseline (optional):** Run `prbench.py timedemo --cpu-profile` on `burning_sands` and `operation_falcon` to verify no additional map-specific hotspots (`Terrain`, `Undergrowth`, `Particles`).
2. **Step 1 — Allocator (`Memory.cpp`):** Swap `ChunkPools` to thread-safe allocator; verify zero regression on OpenBF2 unit/runtime tests and stress test cross-thread alloc/free.
3. **Step 2 — Phase 1A (`ObjectDrawer.cpp`):** Implement linear occluder compaction, key-cached sort, flat occluder plane arena, and hoisted view matrix lookup. Verify identical visible-set output and A/B screenshots.
4. **Step 3 — Phase 1B (Mesh Enqueue) & 1C (`RaShader` fast path):** Cache static `invWorld`, empty-light fast path, and direct D3D9 constant/texture binding bypassing `ID3DXEffect` per-draw binders. Verify pixel-identical frame output across static, bundled, skinned, water, and shadow shaders.
5. **Step 4 — Phase 2A + 2B (Parallel `ObjectDrawer` + thread-local `RenderQueueEntry` merge):** Build worker pool + per-thread bump pools + deterministic merge order. Validate under ThreadSanitizer (Linux/macOS native OpenBF2 build) and verify zero visual flicker or missing lightmaps.
6. **Step 5 — Phase 2C + 2D (Overlap `ParticleMgr` / `RagDoll` / `BfSound` + parallel `OverGrowth`):** Overlap disjoint pre-`BeginScene` jobs with `ObjectDrawer::cullPrep` and verify 1% low / max-frame spike reductions during heavy smoke/artillery windows.

### Reproducing CPU Profiles in This Repo
```bash
# Single battle profile
python3 bench/prbench.py timedemo \
  --hotzone bench/demos/battle/omaha_beach_battle_gpm_cq_64_hotzone.json \
  --staging staging_battle \
  --label cpuprof_omaha_opti \
  --no-overlay --cpu-profile

# Side-by-side subsystem comparison
python3 bench/prbench.py compare \
  bench/results/cpuprof_omaha_base/prbench_summary.json \
  bench/results/cpuprof_omaha_opti/prbench_summary.json
```
