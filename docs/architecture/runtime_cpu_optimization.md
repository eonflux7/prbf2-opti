# Runtime CPU Optimization & Targeted Multithreading (`pr_opti.dll` & OpenBF2)

Evidence-based architecture for boosting real-battle CPU frame rates in **Project Reality: BF2** (`PRBF2.exe` + `RendDX9.dll`, Refractor 2) — shipped today as client-side `runtime/pr_opti/pr_opti.dll` + thread-safe `runtime/memory_dll/Memory.dll`, with direct 1:1 portability to **OpenBF2** (`runtime/openbf2/`).

Every priority, cost estimate, and threading boundary below is grounded in live per-subsystem CPU hook profiles from retail `PRBF2.exe` + `RendDX9.dll` (`bench/hook/src/cpu_profiler.cpp`) and direct OpenBF2 source inspection.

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
- **Measured retail impact (Wave 5, 1440p High, 8 real 100-player battle maps):**
  - **`pr_opti.dll` alone (unmodified retail maps & servers):** **+86% to +202% Avg FPS** (1.9×–3.0×) on CPU-bound maps (e.g. `omaha_beach` `63.5 → 157.7 FPS`, `fallujah_west` `82.5 → 204.7 FPS`, `donbas` `118.7 → 358.9 FPS`), with zero map or netcode changes. Full table in [benchmark_results.md](../benchmarks/benchmark_results.md).

---

## 2. Measured Real-Battle CPU Baseline

Measured with `bench/prbench.py timedemo --no-overlay --cpu-profile` (1280×720 windowed, GE-Proton10-34, `< 0.1%` profiler overhead: `78.8` vs `78.9 FPS` on Omaha Opti):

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
│       ├─ g_bfSound->update(...)
│       └─ transmit(...)
├─ pythonHost()->update() / frameEventManager->processEvents(dt)
├─ objectManager->updateObjectsInGrid()
├─ g_ragDollTemplate->updateInstances(...)
├─ objectManager->handleFrameUpdates(dt) / players[i]->handleFrameUpdate(dt)
├─ frameInterpolator->interpolate(...)
└─ BF2Render::render() -> Renderer::renderFrame()
    ├─ [PRE-BeginScene — PURE CPU]
    │   ├─ ObjectDrawer::updateVisible() + ObjectDrawer::draw()   (cullPrep)
    │   ├─ SkyDome / Weather / Rain / Undergrowth / LightManager::update
    │   ├─ ParticleSystemManager::update(dt) / DecalManager / HudManager / EnvMapManager
    ├─ BeginScene()
    ├─ LightManager::renderShadowMaps()
    ├─ ObjectDrawer::slot_0x18()                                  (enqueue — PURE CPU)
    │   └─ StaticMesh::drawVanilla / BundledMesh::draw / SkinnedMesh::draw -> RenderQueues
    ├─ Terrain::worldBegin() -> OverGrowth::render()
    ├─ RenderQueues::flushWorldPass()                             (D3D9 submit)
    ├─ Undergrowth::render() / Terrain::worldEnd() / Roads / SkyDome / Decals
    ├─ Transparent Queues + ParticleSystemManager::onPathDraw()
    ├─ PostProduction / HUD / Nametags
    └─ EndScene() -> Present()
```

---

## 4. Implemented Architecture (`runtime/`)

### Phase 0 — Thread-Safe Allocator (`runtime/memory_dll/Memory.dll`)
- Retail `Memory.dll` allocates main-thread blocks from unsynchronized `ChunkPools` (`pooled = 1`) and **fatally aborts** if any worker thread ever calls `bf_free` on main-thread memory.
- `runtime/memory_dll/` replaces `Memory.dll` with a clean 32-export ABI-compatible thread-safe allocator, unblocking all Tier 2 worker-thread optimizations with zero STL-ABI risk.

### Tier 1 — Single-Threaded Algorithmic Fixes (`runtime/pr_opti/`)
1. **Phase 1A (`object_drawer_opt.cpp` — `ObjectDrawer::cullPrep`):**
   - Replaces `O(N²)` occluder vector erasure with single-pass `O(N)` compaction.
   - Replaces virtual-call `std::sort` comparisons with pre-extracted `uint32_t` key sorting.
   - Flattens per-frame occluder plane storage into reused contiguous buffers and hoists view-matrix lookups out of distance loops.
2. **Phase 1B (`light_mgr_opt.cpp` — `LightManager` & Mesh Enqueue Fast Paths):**
   - Short-circuits `gatherLightsForGeometry` when `visibleLights` is empty.
   - Adds 4-way height-probe caching, fast `SimpleShadowMap` sampling, and fast `BundledMesh` enqueue.
3. **Phase 1C / 1E / 1F (`ra_shader_opt.cpp` — Direct D3D9 `RaShader` Bypass):**
   - Resolves `ID3DXEffect` parameter handles to VS/PS constant registers and sampler stages via `ID3DXConstantTable`.
   - Bypasses `ID3DXEffect` per-draw parameter binders (`SetVector`/`SetMatrix`/`CommitChanges`) for StaticMesh, OverGrowth, BundledMesh, SkinnedMesh, and Road shaders using direct `IDirect3DDevice9::SetVertexShaderConstantF` / `SetPixelShaderConstantF` / `SetTexture` with dirty-shadow tracking and `O(N)` `RenderQueue::drawWalkNear` / coalesced `drawWalkDefault`.

### Tier 2 — Targeted Worker-Thread Parallelization (`runtime/common/thread_pool.cpp`, `frame_arena.h`)
**All Direct3D 9 device calls remain strictly on the main thread.**
1. **Phase 2A (`object_drawer_opt.cpp`):** Parallel grid culling and occluder sphere/box testing across worker threads with deterministic main-thread compaction.
2. **Phase 2B (`enqueue_opt.cpp`):** Parallel `ObjectDrawer::enqueue` across `StaticMesh`, `BundledMesh`, and `SkinnedMesh` using thread-local `FrameArena` bump pools, per-worker queue append buffers, active `WindAffector` sphere snapshots, and deterministic main-thread queue merge before `flushWorldPass()`.
3. **Phase 2C (`overlap_opt.cpp`):** Overlaps independent pre-`BeginScene` `ParticleSystemManager::update` and `BfSound::update` work asynchronously with main-thread culling.
4. **Phase 2D (`overgrowth_opt.cpp`):** Parallel `OverGrowth::render` cell culling, distance fading, and `StaticMesh` queueing reusing the Phase 2B thread-local queue merge.

### Waves 3–5 — Frametime Stability & Secondary Hotspots (`frame_opt.cpp`, `sim_opt.cpp`)
- **Wave 3:** `FlatBinTree` spatial index acceleration, `SpriteParticlePrep` fast path, distance-adaptive 3P soldier animation throttling, `Skeleton::executeAnimations`, sleeping-ragdoll skipping, `gasClouds` / `geomStreamTick` optimization.
- **Wave 4:** RagDoll LOD/throttle, fast `SimpleShadowMap`, fast `BundledMesh` enqueue.
- **Wave 5 (`optSimOpt`):** Flat `ObjectMgr::updateObjects` + dormant `EffectBundle` skip, height-probe cap, flat `PhysicsNodeMgr` iteration, fast `FrameInterp::update`, and `optDeferredShaders = false` default (eliminating 10–25 ms first-encounter `flushWorld` compile hitches).

```text
Main Thread:   [Sim/World] -> [ObjectDrawer::cullPrep] -> [Barrier] -> [BeginScene + ShadowMaps] -> [Merge Queues] -> [Direct RaShader flushWorld] -> [Present]
Worker 1..N:                  [cullPrep slices]           [Join]       [Parallel enqueue + OverGrowth prep]           [idle]
Worker Aux:                   [Async ParticleMgr::update + BfSound::update]
```

---

## 5. Explicit Non-Goals (What *Not* to Multithread)

| Subsystem | Why Not Multithread |
|---|---|
| `GameClient::stepWorld` / `ObjectMgr::updateObjects` | Deep cross-object mutation, weak pointers, deferred destroy lists, deterministic network prediction order. Attacked via single-threaded Wave 5 flat iteration (`sim_opt.cpp`) instead. |
| `Game::updateWorldCollision` / `PhysicsNodeMgr` | Shared spatial grid & collision response caches; too small on the client to justify synchronization overhead. |
| D3D9 device calls in `RenderQueues::flushWorld` | `IDirect3DDevice9` is inherently single-threaded (`D3DCREATE_MULTITHREADED` adds a global lock and hurts FPS). Attacked via direct `RaShader` D3D9 register binding + offline `static-batch` instead. |

---

## 6. Configuration (`pr_opti.ini`) & OpenBF2 Porting

All passes are individually toggleable via `pr_opti.ini` (matching `runtime/common/config.h`) or `PR_OPTI_FLAGS` (e.g. `cull=1,mt_cull=1,mt_enqueue=1,threads=4`). For direct C++ source integration into OpenBF2, see [`runtime/openbf2/README.md`](../../runtime/openbf2/README.md).
