#pragma once

#include <windows.h>

#include "config.h"

namespace propti {

using LogFn = void (*)(const char* fmt, ...);

// Configure Phase 1B LightManager::gatherLightsForGeometry empty-visible-lights fast path
// and Phase 4C inline bilinear SimpleShadowMap samplers.
// Because g_LightManager is constructed after Direct3DCreate9, tryAttachLightManagerHook()
// verifies expected retail RVAs and installs the vtable patches lazily once *g_LightManager != nullptr.
void initLightManagerOpt(HMODULE rendMod, const Config& cfg, LogFn logFn);
void tryAttachLightManagerHook();
void logLightManagerStats(LogFn logFn);

extern bool g_lightMgrAttached;

} // namespace propti
