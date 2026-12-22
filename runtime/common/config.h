#pragma once

#include <cstdint>

namespace propti {

struct Config {
    bool enabled = true;
    bool logEnabled = true;

    // Tier 1 (Single-threaded algorithmic fixes)
    bool optCullPrep = true;     // Phase 1A: O(N) occluder compaction, key-cached sort, flat plane arena
    bool optLightFast = true;    // Phase 1B: skip gatherLightsForGeometry when visibleLights empty
    bool optStaticInv = false;   // Phase 1B: cached static inverse transform
    bool optRaShader = true;     // Phase 1C: direct D3D9 constant binding bypassing ID3DXEffect

    // Tier 2 (Targeted worker-thread parallelization; requires thread-safe Memory.dll)
    bool mtCullPrep = false;     // Phase 2A: parallel occluder culling
    bool mtEnqueue = false;      // Phase 2B: parallel ObjectDrawer::enqueue + thread-local queue merge
    bool mtOverlap = false;      // Phase 2C: overlap ParticleMgr / RagDoll / BfSound pre-BeginScene
    bool mtOverGrowth = false;   // Phase 2D: parallel OverGrowth cell prep

    int workerThreads = 4;       // 0 = auto (clamped physical/logical cores, max 6)
};

// Parse config from optional pr_opti.ini (next to DLL) overlaid with PR_OPTI_FLAGS env var.
// Example PR_OPTI_FLAGS: "cull=1,mt_cull=1,light_fast=1,threads=4,log=1"
Config loadConfig(const char* iniPath = nullptr);

} // namespace propti
