#pragma once

#include <windows.h>

#include "config.h"

namespace propti {

using LogFn = void (*)(const char* fmt, ...);

// Configure Phase 1B LightManager::gatherLightsForGeometry empty-visible-lights fast path.
// Because g_LightManager is constructed after Direct3DCreate9, tryAttachLightManagerHook()
// installs the vtable patch lazily on the first frame once *g_LightManager != nullptr.
void initLightManagerOpt(HMODULE rendMod, const Config& cfg, LogFn logFn);
void tryAttachLightManagerHook();
void logLightManagerStats(LogFn logFn);

} // namespace propti
