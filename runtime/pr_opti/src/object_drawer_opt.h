#pragma once

#include <windows.h>

#include "config.h"
#include "thread_pool.h"

namespace propti {

using LogFn = void (*)(const char* fmt, ...);

// Install Phase 1A (single-threaded algorithmic fixes) and optional Phase 2A (parallel
// occluder culling) hooks into retail RendDX9.dll's ObjectDrawer::cullPrep path.
// Composes cleanly with bench/hook/src/cpu_profiler.cpp.
bool installObjectDrawerHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, ThreadPool* pool, LogFn logFn);

// Log summary statistics at shutdown.
void logObjectDrawerStats(LogFn logFn);

} // namespace propti
