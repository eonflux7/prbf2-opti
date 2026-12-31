#pragma once

#include <cstdint>

namespace propti {

struct Config {
    bool enabled = true;
    bool logEnabled = true;
    bool profileEnabled = false; // opt-in per-call hot-path QPC/stat profiling (0 = off for max FPS)
    bool shaderDiag = false;     // opt-in SkinnedMesh shader-map diagnostic hooks (0 = off)
    bool crashDumps = true;      // write pr_opti_crash.log + compact pr_opti_crash.dmp on unhandled crash
    bool allowUnverified = false;// allow hooking non-1.9.0.1 PRBF2.exe / RendDX9.dll binaries
    int statusOverlay = 1;       // 0 = off, 1 = menu + console (default), 2 = always
    bool checkUpdates = true;    // 1 = cached 24h async GitHub manifest check in d3d9.dll loader

    // Tier 1 (Single-threaded algorithmic fixes)
    bool optCullPrep = true;     // Phase 1A: O(N) occluder compaction, key-cached sort, flat plane arena
    bool optSimOpt = true;       // Wave 5: flat ObjectMgr::updateObjects + dormant EffectBundle skip + flat PhysicsNodeMgr + fast FrameInterp::update
    bool optLightFast = true;    // Phase 1B: skip gatherLightsForGeometry when visibleLights empty
    bool optRaShader = true;     // Phase 1C: direct D3D9 constant binding bypassing ID3DXEffect
    bool optInstancing = true;   // Phase 1F: D3D9 SM 3.0 hardware instancing for static/overgrowth buckets
    bool optTerrain = true;      // Wave 8B: Terrain drawDetailPass fast path + Effect::setTechnique cache + param dedup
    bool optFastHudRender = true;// Wave 8C: H1-H4 per-frame Ref2/HudManager/SplitNode/CullNode optimizations

    // Tier 2 (Targeted worker-thread parallelization; requires thread-safe Memory.dll)
    bool mtCullPrep = true;      // Phase 2A: parallel occluder culling
    bool mtEnqueue = true;       // Phase 2B: parallel ObjectDrawer::enqueue + thread-local queue merge
    bool mtOverlap = true;       // Phase 2C: overlap ParticleMgr / BfSound asynchronously
    bool mtOverGrowth = true;    // Phase 2D: parallel OverGrowth culling + StaticMesh enqueue

    // Load-time optimizations (100% client-side, zero gameplay/template-ID drift)
    bool optFastGameSpy = true;           // L1: bypass dead GameSpy availability check timeout (~32s)
    bool optSkipFirstShaderReload = true; // L2a: skip redundant first-load shader wipe (~3.2s)
    bool optSingleReadCfx = true;         // L2b: fix shipped .cfx cache double-read bug
    bool optDeferredShaders = false;      // L2c: opt-in lazy shader build (disabled by default to eliminate 10-25ms flushWorld compile hitches)
    bool optFastArchiveIndex = true;      // L5: unified O(1) archive hash index + negative loose-file cache
    bool optFastConsole = true;           // L6: zero-alloc OldConsole::executeLine + O(1) ConsoleObjects cache
    bool optTexPrefetch = true;           // L7: parallel ZIP DDS inflate prefetch during TextureMgr::sweep(postLoad)
    bool optFastHudInit = true;           // L8: O(1) BFMeme::NameTreeContainer + Ref2System::loadTexture cache
    bool optFastCpuProbe = true;          // L9: shorten RendDX9 CPU MHz probe Sleep(1000) -> 20ms
    bool optShaderFxCache = true;         // L10: persistent binary FX cache for ShaderManager/DiceEffect .fx compiles
    bool optFastUiTexLoad = true;         // L11: fast Swiff/UI D3DXCreateTextureFromFileInMemoryEx (skip CPU mipgen/dither)
    bool optThrottleShaderLoadUi = true;  // L12: throttle unthrottled shaderLoadingEvent() UI redraws (~30 Hz)

    // Disconnect, frame-tail & 32-bit VA optimizations (100% client-side)
    bool optFastDisconnect = true;        // D1/D2/D4: O(N) ObjectTemplateManager::deleteAll(true), 20ms select wakeup, no-op unmount skip
    bool optSkipGeomPreload = true;       // Skip legacy AGP Renderer::geomStreamTick PreLoad() stutter (keeps render-end overlap barrier)
    bool optSoundObstructionCache = true; // Spatial obstruction cache + per-tick raycast budget on BfSound::evaluate
    bool optReclaimMemory = true;         // Empty-slab VirtualFree reclamation + psmPreLoadLevel map-change leak guard
    int optDefaultPoolTextures = 1;       // Selective D3DPOOL_DEFAULT 2D .dds (0=off, 1=auto: borderless/windowed/Wine, 2=force incl. Windows FSE)

    // Visual polish prototypes (100% client-side, opt-in / neutral by default)
    bool optSmoothLod = false;            // Complementary IGN screen-door dithered LOD & cull-in transitions on StaticMesh & opaque BundledMesh
    int smoothLodMs = 250;                // Transition duration in ms [50, 2000]
    bool optTerrainDetailLod = false;     // Raise TerrainCuller lod0 floor to 320m to match 300m FullDetail fade (dGPU recommended)
    float lodScale = 1.0f;                // Optional StaticMesh/BundledMesh LOD distance multiplier [0.5, 4.0] (1.0 = retail)

    int workerThreads = 0;       // 0 = auto (physical-core-aware, max 4)
};

struct CpuTopology {
    int physicalCores = 1;
    int logicalCores = 1;
};

// Detect CPU physical and logical core counts (cached per process).
CpuTopology detectCpuTopology();

// Resolve worker count for per-frame ThreadPool (0 = auto -> clamp(physical - 1, 0, 4)).
// Main thread participates as worker 0, so 1-core CPUs run inline with 0 extra workers.
int resolvePoolWorkerThreads(int configured, const CpuTopology& topo);

// Resolve worker count for L7v2 load-time ZIP prefetch (0 = auto -> clamp(physical, 1, 4)).
int resolvePrefetchWorkerThreads(int configured, const CpuTopology& topo);

// Parse config from optional pr_opti.ini (next to DLL) overlaid with PR_OPTI_FLAGS env var.
// Example PR_OPTI_FLAGS: "cull=1,mt_cull=1,light_fast=1,threads=0,log=1"
Config loadConfig(const char* iniPath = nullptr);

} // namespace propti
