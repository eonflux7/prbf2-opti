#pragma once

#include <windows.h>

#include "config.h"

namespace propti {

using LogFn = void (*)(const char* fmt, ...);

// Install Phase 1C RaShader direct D3D9 constant/texture binding hooks, bypassing
// ID3DXEffect::Set* reflection and dirty-tracking per draw call for single-pass shaders
// whose parameters all resolve cleanly in VS/PS CTAB.
bool installRaShaderHooks(HMODULE rendMod, const Config& cfg, LogFn logFn);

// Invalidate cached pass plans and per-pass constant/texture/state caches.
void resetRaShaderCaches();

// Log summary statistics at shutdown.
void logRaShaderStats(LogFn logFn);

} // namespace propti
