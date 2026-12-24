#pragma once

#include <windows.h>

#include "config.h"
#include "thread_pool.h"

namespace propti {

using LogFn = void (*)(const char* fmt, ...);

// Install Phase 2D OverGrowth::render hook (parallel culling + hoisted shadow check +
// parallel StaticMesh enqueue). Returns true if patched successfully.
bool installOverGrowthHooks(HMODULE rendMod, const Config& cfg, ThreadPool* pool, LogFn logFn);

// Invalidate cached OverGrowth cell visibility metadata.
void resetOverGrowthCaches();

// Emit Phase 2D OverGrowth telemetry to pr_opti.log.
void logOverGrowthStats(LogFn logFn);

} // namespace propti
