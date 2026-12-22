#pragma once

#include <windows.h>

#include "config.h"
#include "thread_pool.h"

namespace propti {

using LogFn = void (*)(const char* fmt, ...);

// Install Phase 2B parallel ObjectDrawer::enqueue hook (vtable slot 6 / +0x18).
// Returns true if patched successfully.
bool installEnqueueHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, ThreadPool* pool, LogFn logFn);

// Emit Phase 2B telemetry summary to pr_opti.log.
void logEnqueueStats(LogFn logFn);

} // namespace propti
