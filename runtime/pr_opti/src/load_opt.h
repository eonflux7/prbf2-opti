#pragma once

#include <windows.h>

#include "config.h"
#include "pr_patch.h"

namespace propti {

using LoadOptLogFn = LogFn;

// Install load-time optimization hooks (L1 GameSpy, L2a/b/c shaders, L9 CPU probe, L10 FX cache, L11 UI tex)
void installLoadOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg,
                         const char* cacheFallbackDir, LoadOptLogFn logFn);
void flushLoadOptCaches();
void resetLoadOptSessionCaches();
void logLoadOptStats(LoadOptLogFn logFn);

// Zero-overhead pre-miss diagnostic check for SkinnedMesh::findShaderForBits.
// Only logs if `bits` is missing from g_skinnedMeshTechniques (imminent SkinnedMeshTemplate.cpp:918 assert).
void diagCheckSkinnedShaderLookup(uint32_t bits, const char* caller);

} // namespace propti
