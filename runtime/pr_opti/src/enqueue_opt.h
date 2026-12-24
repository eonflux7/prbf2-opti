#pragma once

#include <windows.h>

#include "config.h"
#include "thread_pool.h"

namespace propti {

using LogFn = void (*)(const char* fmt, ...);

// Install Phase 2B parallel ObjectDrawer::enqueue hook (vtable slot 6 / +0x18).
// Returns true if patched successfully.
bool installEnqueueHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, ThreadPool* pool, LogFn logFn);

// Enqueue an external batch of StaticMesh* instances (e.g. from OverGrowth::render)
// through the parallel StaticMesh fast-path. Returns true if handled, false if caller
// should fall back to sequential geometry->draw(view, 0, 1).
bool enqueueStaticMeshBatch(void* const* geometries, uint32_t count, void* renderView);

// Invalidate cached shader lookups, height probe cache, and frame snapshot.
void resetEnqueueCaches();

// Emit Phase 2B telemetry summary to pr_opti.log.
void logEnqueueStats(LogFn logFn);

} // namespace propti
