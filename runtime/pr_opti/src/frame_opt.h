#pragma once

#include <windows.h>

#include <cstdint>

#include "config.h"
#include "pr_patch.h"
#include "pr_vc71.h"

namespace propti {

// Direct-mapped 256-entry cache for template -> (classId, isRotationalBundle),
// shared between interp_skel_opt.cpp and sim_opt.cpp.
struct TmplRotCacheEntry {
    void* tmpl = nullptr;
    uint32_t classId = 0;
    uint8_t isRotBundle = 0;
};

// Shared main-thread-only 256-entry cache (defined in frame_opt.cpp).
extern TmplRotCacheEntry g_sharedTmplRotCache[256];

inline const TmplRotCacheEntry& lookupTmplRotCached(TmplRotCacheEntry (&cache)[256],
                                                    void* tmpl,
                                                    uint32_t rotBundleCid) {
    const uint32_t idx =
        ((static_cast<uint32_t>(reinterpret_cast<uintptr_t>(tmpl)) >> 4) * 2654435761u) >> 24;
    TmplRotCacheEntry& slot = cache[idx];
    if (slot.tmpl != tmpl) {
        using FnGetU32    = uint32_t (__attribute__((thiscall)) *)(void*);
        using FnQueryImpl = void* (__attribute__((thiscall)) *)(void*, uint32_t);
        void** tVt = vtblOf(tmpl);
        slot.tmpl = tmpl;
        slot.classId = reinterpret_cast<FnGetU32>(tVt[0x10 / 4])(tmpl);
        slot.isRotBundle = (reinterpret_cast<FnQueryImpl>(tVt[0x4C / 4])(tmpl, rotBundleCid) != nullptr) ? 1u : 0u;
    }
    return slot;
}

// Installs per-frame client CPU optimizations outside ObjectDrawer/RaShader:
//  1. Player::handleGasClouds: replaces the O(players * particleSystems) scan with a once-per-frame
//     gas-cloud existence check (falls back to exact retail loop whenever any gas cloud exists).
//  2. Renderer::geometryStreamTick: cadence-gates the post-Present streaming prewarm scan
//     (every 60 ms or immediately on camera move >4m / turn >10 deg, well within the 10-frame
//     hysteresis window and 25m expanded frustum margin).
bool installFrameOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LogFn logFn);
bool isSkelExecAnimsHooked() noexcept;
void shutdownFrameOpt();
void setFrameOptInterpGuards(bool enabled);
void resetFrameCaches();
void logFrameOptStats(LogFn logFn);

} // namespace propti
