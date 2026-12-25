#pragma once

#include <cstdint>

namespace propti {

struct Config {
    bool enabled = true;
    bool logEnabled = true;
    bool crashDumps = true;      // write pr_opti_crash.log + compact pr_opti_crash.dmp on unhandled crash
    bool allowUnverified = false;// allow hooking non-1.9.0.1 PRBF2.exe / RendDX9.dll binaries

    // Tier 1 (Single-threaded algorithmic fixes)
    bool optCullPrep = true;     // Phase 1A: O(N) occluder compaction, key-cached sort, flat plane arena
    bool optSimOpt = true;       // Wave 5: flat ObjectMgr::updateObjects + dormant EffectBundle skip + flat PhysicsNodeMgr + fast FrameInterp::update
    bool optLightFast = true;    // Phase 1B: skip gatherLightsForGeometry when visibleLights empty
    bool optRaShader = true;     // Phase 1C: direct D3D9 constant binding bypassing ID3DXEffect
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

    int workerThreads = 4;       // 0 = auto (clamped physical/logical cores, max 6)
};

// Parse config from optional pr_opti.ini (next to DLL) overlaid with PR_OPTI_FLAGS env var.
// Example PR_OPTI_FLAGS: "cull=1,mt_cull=1,light_fast=1,threads=4,log=1"
Config loadConfig(const char* iniPath = nullptr);

} // namespace propti
