#pragma once

#include <windows.h>

#include "config.h"
#include "pr_patch.h"
#include "thread_pool.h"

namespace propti {

// Install Phase 1A (single-threaded algorithmic fixes) and optional Phase 2A (parallel
// occluder culling) hooks into retail RendDX9.dll's ObjectDrawer::cullPrep path.
// Composes cleanly with bench/hook/src/cpu_profiler.cpp.
bool installObjectDrawerHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, ThreadPool* pool, LogFn logFn);

// Lock-free read-only occluder queries (safe from worker threads during OverGrowth::render).
bool objectDrawerHasOccluders(void* renderView = nullptr);
bool objectDrawerIsSphereBoxOccluded(const float worldMat[16], const float boxMin[3], const float boxMax[3], float radius);
bool objectDrawerIsAabbOccluded(const float minPt[3], const float maxPt[3], float radius);

// Lightweight visibility & camera queries shared with frame_opt (main-thread only).
void objectDrawerGetLastCamera(float& x, float& y, float& z, uint32_t& visFrame);
bool objectDrawerWasSoldierVisibleRecently(void* soldier);

// Invalidate per-soldier animation and ragdoll visibility caches.
void resetObjectDrawerCaches();

// Log summary statistics at shutdown.
void logObjectDrawerStats(LogFn logFn);

} // namespace propti
