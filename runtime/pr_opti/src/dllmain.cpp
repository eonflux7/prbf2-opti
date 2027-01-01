#include <windows.h>
#include <d3d9.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "config.h"
#include "console_opt.h"
#include "diag.h"
#include "disconnect_opt.h"
#include "enqueue_opt.h"
#include "file_index_opt.h"
#include "frame_opt.h"
#include "hud_opt.h"
#include "lifecycle.h"
#include "light_mgr_opt.h"
#include "load_opt.h"
#include "lod_fade_opt.h"
#include "memory_opt.h"
#include "object_drawer_opt.h"
#include "overgrowth_opt.h"
#include "overlap_opt.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "ra_shader_opt.h"
#include "sim_opt.h"
#include "status_overlay.h"
#include "terrain_opt.h"
#include "tex_prefetch_opt.h"
#include "tex_va_opt.h"
#include "thread_pool.h"

namespace {

HMODULE g_self = nullptr;
HMODULE g_rendMod = nullptr;
propti::Config g_cfg{};
propti::ThreadPool g_pool;
INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
std::atomic<bool> g_shutdownDone{false};
prdiag::LogSink g_log;
std::atomic<bool> g_statsLogged{false};
std::atomic<uint32_t> g_levelResetCount{0};
std::atomic<uint32_t> g_deviceResetCount{0};
bool g_trackingInitMismatches = false;
int g_initHookMismatches = 0;

using FnListBroadcastLost = void (__attribute__((thiscall)) *)(void* self);
FnListBroadcastLost g_origListBroadcastLost = nullptr;

using FnStateMgrOnLostDevice = void (__attribute__((thiscall)) *)(void* self);
FnStateMgrOnLostDevice g_origStateMgrOnLostDevice = nullptr;

using FnStateMgrOnResetDevice = void (__attribute__((thiscall)) *)(void* self);
FnStateMgrOnResetDevice g_origStateMgrOnResetDevice = nullptr;

using FnStateMgrOnDestroyDevice = void (__attribute__((thiscall)) *)(void* self);
FnStateMgrOnDestroyDevice g_origStateMgrOnDestroyDevice = nullptr;

uint8_t* g_lifecycleStubPage = nullptr;
size_t g_lifecycleStubUsed = 0;
std::atomic<bool> g_inPreLostBroadcast{false};
std::atomic<bool> g_inDeviceDestroy{false};

struct ScopedAtomicFlag {
    std::atomic<bool>& flag;
    bool prev;
    explicit ScopedAtomicFlag(std::atomic<bool>& f) noexcept
        : flag(f), prev(f.exchange(true, std::memory_order_acq_rel)) {}
    ~ScopedAtomicFlag() noexcept {
        flag.store(prev, std::memory_order_release);
    }
    ScopedAtomicFlag(const ScopedAtomicFlag&) = delete;
    ScopedAtomicFlag& operator=(const ScopedAtomicFlag&) = delete;
};

using FnFileMgrUnmountAll = void (__attribute__((thiscall)) *)(void* self);
FnFileMgrUnmountAll g_origFallbackUnmountAll = nullptr;

PR_HOOK_ALIGN void __fastcall hookFallbackUnmountAll(void* self, void* /*edx*/) {
    propti::joinOverlapSound();
    if (g_origFallbackUnmountAll) {
        g_origFallbackUnmountAll(self);
    }
    propti::notifyLevelReset();
}

bool installFallbackLevelResetHook(HMODULE exeMod);

PR_HOOK_ALIGN void __attribute__((thiscall)) hookListBroadcastLost(void* self) {
    const bool alreadyLost = (self && static_cast<const uint8_t*>(self)[0x0C] != 0);
    if (!alreadyLost) {
        ScopedAtomicFlag guard(g_inPreLostBroadcast);
        propti::notifyDeviceLost();
        if (g_origListBroadcastLost) {
            g_origListBroadcastLost(self);
        }
        return;
    }
    if (g_origListBroadcastLost) {
        g_origListBroadcastLost(self);
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookStateMgrOnLostDevice(void* self) {
    if (!g_inPreLostBroadcast.load(std::memory_order_acquire) &&
        !g_inDeviceDestroy.load(std::memory_order_acquire)) {
        propti::notifyDeviceLost();
    }
    if (g_origStateMgrOnLostDevice) {
        g_origStateMgrOnLostDevice(self);
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookStateMgrOnResetDevice(void* self) {
    propti::notifyDeviceReset();
    if (g_origStateMgrOnResetDevice) {
        g_origStateMgrOnResetDevice(self);
    }
    prstatus::onDeviceReset();
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookStateMgrOnDestroyDevice(void* self) {
    ScopedAtomicFlag guard(g_inDeviceDestroy);
    propti::notifyDeviceDestroy();
    if (g_origStateMgrOnDestroyDevice) {
        g_origStateMgrOnDestroyDevice(self);
    }
}

bool installListBroadcastLostDetour(HMODULE rendMod);
bool installStateMgrResetVtableHook(HMODULE rendMod);

PR_PRINTF_ATTR(1, 2) void logLine(const char* fmt, ...) {
    if (g_trackingInitMismatches && fmt) {
        if (std::strstr(fmt, "mismatch") != nullptr) {
            ++g_initHookMismatches;
        }
    }
    va_list ap;
    va_start(ap, fmt);
    g_log.writev(fmt, ap, false);
    va_end(ap);
}

void logAllStatsOnce(bool detaching) {
    if (g_statsLogged.exchange(true, std::memory_order_acq_rel)) return;
    propti::logMemoryOptStats(&logLine);
    propti::logLoadOptStats(&logLine, detaching);
    propti::logDisconnectOptStats(&logLine);
    propti::logTexVaOptStats(&logLine);
    propti::logFileIndexStats(&logLine);
    propti::logConsoleOptStats(&logLine);
    propti::logHudOptStats(&logLine);
    propti::logTexPrefetchStats(&logLine);
    propti::logObjectDrawerStats(&logLine);
    propti::logFrameOptStats(&logLine);
    propti::logSimOptStats(&logLine);
    propti::logEnqueueStats(&logLine);
    propti::logOverGrowthStats(&logLine);
    propti::logOverlapStats(&logLine);
    propti::logLightManagerStats(&logLine);
    propti::logRaShaderStats(&logLine);
    propti::lodfade::logStats(&logLine);
    propti::logTerrainOptStats(&logLine);
}

PR_HOOK_ALIGN BOOL CALLBACK initOnceCallback(PINIT_ONCE, PVOID, PVOID*) {
    std::string dir = prdiag::getModuleDirUtf8(g_self);
    std::string iniPath = dir + "\\pr_opti.ini";
    g_cfg = propti::loadConfig(iniPath.c_str());

    g_log.init(dir.c_str(), "pr_opti.log", "pr_opti", g_cfg.logEnabled);

    HMODULE exeMod = GetModuleHandleA(nullptr);
    HMODULE rendMod = GetModuleHandleA("RendDX9.dll");
    g_rendMod = rendMod;
    HMODULE memMod = GetModuleHandleA("Memory.dll");

#ifndef PR_OPTI_VERSION_STR
#define PR_OPTI_VERSION_STR "1.7.0-beta.1"
#endif
#ifndef PR_OPTI_GIT_SHA_STR
#define PR_OPTI_GIT_SHA_STR "unknown"
#endif

    logLine("loaded: version=%s git=%s enabled=%d profile=%d shader_diag=%d crash_dumps=%d allow_unverified=%d cull=%d sim=%d light_fast=%d rashader=%d instancing=%d terrain=%d hud_render=%d mt_cull=%d mt_enq=%d mt_ovl=%d mt_og=%d l1_gsi=%d l2a=%d l2b=%d l2c=%d l5=%d l6=%d l7=%d l8=%d l9=%d l10=%d l11=%d l12=%d fast_disc=%d skip_geom_pre=%d snd_occ=%d reclaim_mem=%d def_pool_tex=%d smooth_lod=%d smooth_lod_ms=%d terrain_detail_lod=%d lod_scale=%.2f threads=%d",
            PR_OPTI_VERSION_STR,
            PR_OPTI_GIT_SHA_STR,
            g_cfg.enabled ? 1 : 0,
            g_cfg.profileEnabled ? 1 : 0,
            g_cfg.shaderDiag ? 1 : 0,
            g_cfg.crashDumps ? 1 : 0,
            g_cfg.allowUnverified ? 1 : 0,
            g_cfg.optCullPrep ? 1 : 0,
            g_cfg.optSimOpt ? 1 : 0,
            g_cfg.optLightFast ? 1 : 0,
            g_cfg.optRaShader ? 1 : 0,
            g_cfg.optInstancing ? 1 : 0,
            g_cfg.optTerrain ? 1 : 0,
            g_cfg.optFastHudRender ? 1 : 0,
            g_cfg.mtCullPrep ? 1 : 0,
            g_cfg.mtEnqueue ? 1 : 0,
            g_cfg.mtOverlap ? 1 : 0,
            g_cfg.mtOverGrowth ? 1 : 0,
            g_cfg.optFastGameSpy ? 1 : 0,
            g_cfg.optSkipFirstShaderReload ? 1 : 0,
            g_cfg.optSingleReadCfx ? 1 : 0,
            g_cfg.optDeferredShaders ? 1 : 0,
            g_cfg.optFastArchiveIndex ? 1 : 0,
            g_cfg.optFastConsole ? 1 : 0,
            g_cfg.optTexPrefetch ? 1 : 0,
            g_cfg.optFastHudInit ? 1 : 0,
            g_cfg.optFastCpuProbe ? 1 : 0,
            g_cfg.optShaderFxCache ? 1 : 0,
            g_cfg.optFastUiTexLoad ? 1 : 0,
            g_cfg.optThrottleShaderLoadUi ? 1 : 0,
            g_cfg.optFastDisconnect ? 1 : 0,
            g_cfg.optSkipGeomPreload ? 1 : 0,
            g_cfg.optSoundObstructionCache ? 1 : 0,
            g_cfg.optReclaimMemory ? 1 : 0,
            g_cfg.optDefaultPoolTextures,
            g_cfg.optSmoothLod ? 1 : 0,
            g_cfg.smoothLodMs,
            g_cfg.optTerrainDetailLod ? 1 : 0,
            static_cast<double>(g_cfg.lodScale),
            g_cfg.workerThreads);
    if (g_log.fallbackUsed) {
        logLine("WARN: game folder (%s) not writable; writing logs to fallback %s",
                dir.c_str(), g_log.path.c_str());
    }
    logLine("modules: exe=%p RendDX9=%p Memory=%p self=%p", exeMod, rendMod, memMod, g_self);
    prdiag::logEnvironmentCensus(&logLine, g_self);

    const auto overlayMode = static_cast<prloader::OverlayMode>(g_cfg.statusOverlay);

    if (!g_cfg.enabled) {
        logLine("disabled by config; standing down");
        prstatus::reportToLoader(prloader::kModOpti, prloader::kModDisabled,
                                 PR_OPTI_VERSION_STR, "", overlayMode, g_cfg.checkUpdates);
        if (rendMod && overlayMode != prloader::kOverlayOff) {
            auto binRes = prdiag::verifyRetailBinariesDetailed(exeMod, rendMod, true, nullptr);
            prstatus::installStatusOverlay(prloader::kModOpti, exeMod, rendMod,
                                           binRes.exeOk, binRes.rendOk,
                                           overlayMode, prloader::kModDisabled,
                                           PR_OPTI_VERSION_STR, "", &logLine);
        }
        return TRUE;
    }

    prdiag::installCrashHandler("pr_opti", PR_OPTI_VERSION_STR, PR_OPTI_GIT_SHA_STR,
                                g_log.dir.c_str(), &g_log, g_cfg.crashDumps);

    const auto binRes = prdiag::verifyRetailBinariesDetailed(exeMod, rendMod, g_cfg.allowUnverified, &logLine);
    if (!binRes.allowed) {
        g_cfg.enabled = false;
        const char* errDetail = (!binRes.exeOk && !binRes.rendOk)
                                    ? "unsupported PRBF2/RendDX9 - update needed"
                                    : (!binRes.exeOk ? "unsupported PRBF2.exe - update needed"
                                                     : "unsupported RendDX9.dll - update needed");
        prstatus::reportToLoader(prloader::kModOpti, prloader::kModError,
                                 PR_OPTI_VERSION_STR, errDetail, overlayMode, g_cfg.checkUpdates);
        prstatus::installStatusOverlay(prloader::kModOpti, exeMod, rendMod,
                                       binRes.exeOk, binRes.rendOk,
                                       overlayMode, prloader::kModError,
                                       PR_OPTI_VERSION_STR, errDetail, &logLine);
        return TRUE;
    }

    // Ensure a thread-safe Memory.dll allocator is active before enabling Tier 2 worker threads.
    // If standalone custom Memory.dll is not loaded, integrate our thread-safe TLS slab+LFH
    // allocator into stock retail Memory.dll at runtime (leaving stock Memory.dll untouched on disk).
    std::string memStatus;
    bool safeMem = prdiag::isThreadSafeMemoryDll(memMod, memStatus);
    logLine("Memory.dll check: standalone_thread_safe=%d status=\"%s\"", safeMem ? 1 : 0, memStatus.c_str());
    propti::setMemoryOptReclaimEnabled(g_cfg.optReclaimMemory);
    if (!safeMem) {
        if (propti::installRuntimeMemoryAllocator(memMod, g_self, &logLine)) {
            safeMem = true;
        }
    }
    bool warnMtDisabled = false;
    if (!safeMem && (g_cfg.mtCullPrep || g_cfg.mtEnqueue || g_cfg.mtOverlap || g_cfg.mtOverGrowth)) {
        logLine("WARN: stock or unverified Memory.dll could not be hooked; automatically disabling Tier 2 multithreading "
                "(mt_cull/mt_enqueue/mt_overlap/mt_overgrowth -> 0) to prevent ChunkPools crash.");
        g_cfg.mtCullPrep = false;
        g_cfg.mtEnqueue = false;
        g_cfg.mtOverlap = false;
        g_cfg.mtOverGrowth = false;
        warnMtDisabled = true;
    }

    g_initHookMismatches = 0;
    g_trackingInitMismatches = true;

    // Load-time, disconnect & 32-bit VA optimizations (install early, before SwiffHost::init / level load)
    propti::installLoadOptHooks(exeMod, rendMod, g_cfg, g_log.dir.c_str(), &logLine);
    propti::installDisconnectOptHooks(exeMod, g_cfg, &logLine);
    propti::installTexVaOptHooks(exeMod, rendMod, g_cfg, &logLine);
    propti::installFileIndexHooks(exeMod, g_cfg, &logLine);
    propti::installConsoleOptHooks(exeMod, g_cfg, &logLine);
    propti::installHudOptHooks(exeMod, g_cfg, &logLine);
    propti::installTexPrefetchHooks(exeMod, rendMod, g_cfg, &logLine);

    if (rendMod && (g_cfg.mtCullPrep || g_cfg.mtEnqueue || g_cfg.mtOverGrowth)) {
        const propti::CpuTopology topo = propti::detectCpuTopology();
        const int workers = propti::resolvePoolWorkerThreads(g_cfg.workerThreads, topo);
        g_pool.start(static_cast<uint32_t>(workers));
        logLine("worker pool started: %u workers (cfg=%d phys=%d logical=%d)",
                g_pool.workerCount(), g_cfg.workerThreads, topo.physicalCores, topo.logicalCores);
    }

    // Hook modules (Phase 1A/2A ObjectDrawer, Phase 1B LightManager, Phase 1C RaShader,
    // Phase 2B parallel enqueue, Phase 2C async overlap) attach here.
    bool stateMgrDeviceHooksInstalled = false;
    if (rendMod) {
        installListBroadcastLostDetour(rendMod);
        installStateMgrResetVtableHook(rendMod);
        stateMgrDeviceHooksInstalled =
            (g_origStateMgrOnLostDevice != nullptr &&
             g_origStateMgrOnResetDevice != nullptr &&
             g_origStateMgrOnDestroyDevice != nullptr);
        if (g_cfg.optCullPrep) {
            propti::installObjectDrawerHooks(exeMod, rendMod, g_cfg, &g_pool, &logLine);
        }
        if (g_cfg.optCullPrep || g_cfg.mtOverlap || g_cfg.optSkipGeomPreload || g_cfg.mtEnqueue) {
            propti::installFrameOptHooks(exeMod, rendMod, g_cfg, &logLine);
        }
        if (g_cfg.optSimOpt) {
            propti::installSimOptHooks(exeMod, rendMod, g_cfg, &logLine);
        }
        if (g_cfg.optLightFast) {
            propti::initLightManagerOpt(rendMod, g_cfg, &logLine);
        }
        if (g_cfg.optRaShader) {
            propti::installRaShaderHooks(rendMod, g_cfg, &logLine);
        }
        if (g_cfg.optTerrain) {
            propti::installTerrainOptHooks(rendMod, g_cfg, &logLine);
        }
        if (g_cfg.mtEnqueue) {
            propti::installEnqueueHooks(exeMod, rendMod, g_cfg, &g_pool, &logLine);
        }
        propti::lodfade::init(g_cfg, &logLine);
        if (g_cfg.mtOverGrowth) {
            propti::installOverGrowthHooks(rendMod, g_cfg, &g_pool, &logLine);
        }
        if (g_cfg.mtOverlap || g_cfg.optSoundObstructionCache) {
            propti::installOverlapHooks(exeMod, rendMod, g_cfg, &logLine);
        }
    }
    if (!g_cfg.optFastArchiveIndex && !g_cfg.optSimOpt && exeMod) {
        installFallbackLevelResetHook(exeMod);
    }

    g_trackingInitMismatches = false;

    // Load-order safety: if pr_qol.dll initialized before pr_opti.dll, query whether
    // pr_qol wants frame-interpolator guards active in our fast paths (default: off / retail).
    if (HMODULE qolMod = GetModuleHandleA("pr_qol.dll")) {
        using FnPrQolWantsGuards = int (WINAPI *)();
        auto fnWants = reinterpret_cast<FnPrQolWantsGuards>(
            reinterpret_cast<void*>(GetProcAddress(qolMod, "PrQol_WantsFrameInterpGuards")));
        if (fnWants && fnWants() != 0) {
            propti::setFrameOptInterpGuards(true);
            propti::setSimFrameInterpGuards(true);
            logLine("frame_interp_guards: enabled via pr_qol bridge (pre-loaded)");
        }
    }

    prloader::ModuleState modState = prloader::kModOk;
    std::string detail;
    if (!rendMod) {
        modState = prloader::kModError;
        detail = "RendDX9.dll not loaded";
    } else if (warnMtDisabled) {
        modState = prloader::kModWarn;
        detail = "MT off: Memory.dll";
    } else if (!binRes.exeOk || !binRes.rendOk) {
        modState = prloader::kModWarn;
        detail = "unverified binary";
    } else if (g_initHookMismatches > 0) {
        modState = prloader::kModWarn;
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%d hook%s skipped - see pr_opti.log",
                      g_initHookMismatches, g_initHookMismatches == 1 ? "" : "s");
        detail = buf;
    }

    prstatus::reportToLoader(prloader::kModOpti, modState,
                             PR_OPTI_VERSION_STR, detail.c_str(),
                             overlayMode, g_cfg.checkUpdates);
    prstatus::installStatusOverlay(prloader::kModOpti, exeMod, rendMod,
                                   binRes.exeOk, binRes.rendOk,
                                   overlayMode, modState,
                                   PR_OPTI_VERSION_STR, detail.c_str(), &logLine,
                                   /*manageDeviceHooks=*/!stateMgrDeviceHooksInstalled);
    return TRUE;
}

bool installFallbackLevelResetHook(HMODULE exeMod) {
    if (!exeMod || g_origFallbackUnmountAll) return false;
    auto* exeBase = reinterpret_cast<uint8_t*>(exeMod);
    void** vt = reinterpret_cast<void**>(exeBase + proffsets::exe::kVtable_FileManager);
    const size_t slotIdx = 0x84u / 4u;
    const uintptr_t expected = reinterpret_cast<uintptr_t>(exeBase + proffsets::exe::kFn_FileMgr_UnmountAll);
    void* orig = nullptr;
    if (!propti::patchVtableSlot(vt, slotIdx, expected,
                                 reinterpret_cast<const void*>(&hookFallbackUnmountAll),
                                 &orig, &logLine, "FileManager::unmountAll (level_reset fallback)")) {
        return false;
    }
    g_origFallbackUnmountAll = reinterpret_cast<FnFileMgrUnmountAll>(orig);
    logLine("level_reset fallback hook installed on FileManager::unmountAll");
    return true;
}

bool installListBroadcastLostDetour(HMODULE rendMod) {
    if (!rendMod || g_origListBroadcastLost) return false;
    static const uint8_t kExpectedListBroadcastLost[7] = {
        0x55, 0x8B, 0xEC, 0x51, 0x57, 0x8B, 0xF9
    };
    auto* site = reinterpret_cast<uint8_t*>(rendMod) + proffsets::renddx9::kFn_ListBroadcastLost;
    if (!propti::patchDetourWithTrampoline(site, kExpectedListBroadcastLost, sizeof(kExpectedListBroadcastLost),
                                          reinterpret_cast<const void*>(&hookListBroadcastLost),
                                          reinterpret_cast<void**>(&g_origListBroadcastLost),
                                          g_lifecycleStubPage, g_lifecycleStubUsed,
                                          &logLine, "listBroadcastLost")) {
        g_origListBroadcastLost = nullptr;
        return false;
    }
    propti::protectExecStubReadOnly(g_lifecycleStubPage);
    logLine("listBroadcastLost pre-lost quiesce detour installed @ %p", site);
    return true;
}

bool installStateMgrResetVtableHook(HMODULE rendMod) {
    if (!rendMod) return false;
    auto* rendBase = reinterpret_cast<uint8_t*>(rendMod);
    void** lostSlot = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kVtableSlot_StateMgr_OnLostDevice);
    const uintptr_t expectedLost = reinterpret_cast<uintptr_t>(rendBase + proffsets::renddx9::kFn_StateMgr_OnLostDevice);
    bool lostPatched = false;
    if (!propti::isReadable(lostSlot, sizeof(void*))) {
        logLine("skip vslot StateManager::onLostDevice: unreadable slot %p", lostSlot);
        return false;
    }
    void* curLost = *lostSlot;
    if (!curLost) {
        logLine("skip vslot StateManager::onLostDevice: null target at %p", lostSlot);
        return false;
    }
    if (curLost == reinterpret_cast<void*>(&hookStateMgrOnLostDevice)) {
        logLine("StateManager::onLostDevice already hooked at %p", lostSlot);
    } else {
        if (reinterpret_cast<uintptr_t>(curLost) != expectedLost) {
            logLine("chaining vslot StateManager::onLostDevice: existing=%p != retail=%p (e.g. pr_qol/overlay)",
                    curLost, reinterpret_cast<void*>(expectedLost));
        }
        if (!propti::patchVtableSlotAt(lostSlot, 0,
                                       reinterpret_cast<const void*>(&hookStateMgrOnLostDevice),
                                       reinterpret_cast<void**>(&g_origStateMgrOnLostDevice),
                                       &logLine, "StateManager::onLostDevice")) {
            g_origStateMgrOnLostDevice = nullptr;
            return false;
        }
        lostPatched = true;
    }

    auto rollbackLostIfNeeded = [&]() {
        if (lostPatched) {
            if (!propti::patchVtableSlotAt(lostSlot, 0,
                                           reinterpret_cast<const void*>(g_origStateMgrOnLostDevice),
                                           nullptr, &logLine, "StateManager::onLostDevice rollback")) {
                logLine("WARN: failed to roll back StateManager::onLostDevice at %p", lostSlot);
            }
            g_origStateMgrOnLostDevice = nullptr;
            lostPatched = false;
        }
    };

    void** resetSlot = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kVtableSlot_StateMgr_OnResetDevice);
    const uintptr_t expectedReset = reinterpret_cast<uintptr_t>(rendBase + proffsets::renddx9::kFn_StateMgr_OnResetDevice);
    bool resetPatched = false;
    if (!propti::isReadable(resetSlot, sizeof(void*))) {
        logLine("skip vslot StateManager::onResetDevice: unreadable slot %p", resetSlot);
        rollbackLostIfNeeded();
        return false;
    }
    void* curReset = *resetSlot;
    if (!curReset) {
        logLine("skip vslot StateManager::onResetDevice: null target at %p", resetSlot);
        rollbackLostIfNeeded();
        return false;
    }
    if (curReset == reinterpret_cast<void*>(&hookStateMgrOnResetDevice)) {
        logLine("StateManager::onResetDevice already hooked at %p", resetSlot);
    } else {
        if (reinterpret_cast<uintptr_t>(curReset) != expectedReset) {
            logLine("chaining vslot StateManager::onResetDevice: existing=%p != retail=%p (e.g. pr_qol/overlay)",
                    curReset, reinterpret_cast<void*>(expectedReset));
        }
        if (!propti::patchVtableSlotAt(resetSlot, 0,
                                       reinterpret_cast<const void*>(&hookStateMgrOnResetDevice),
                                       reinterpret_cast<void**>(&g_origStateMgrOnResetDevice),
                                       &logLine, "StateManager::onResetDevice")) {
            g_origStateMgrOnResetDevice = nullptr;
            rollbackLostIfNeeded();
            return false;
        }
        resetPatched = true;
    }

    auto rollbackResetAndLostIfNeeded = [&]() {
        if (resetPatched) {
            if (!propti::patchVtableSlotAt(resetSlot, 0,
                                           reinterpret_cast<const void*>(g_origStateMgrOnResetDevice),
                                           nullptr, &logLine, "StateManager::onResetDevice rollback")) {
                logLine("WARN: failed to roll back StateManager::onResetDevice at %p", resetSlot);
            }
            g_origStateMgrOnResetDevice = nullptr;
            resetPatched = false;
        }
        rollbackLostIfNeeded();
    };

    void** destroySlot = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kVtableSlot_StateMgr_OnDestroyDevice);
    const uintptr_t expectedDestroy = reinterpret_cast<uintptr_t>(rendBase + proffsets::renddx9::kFn_StateMgr_OnDestroyDevice);
    if (!propti::isReadable(destroySlot, sizeof(void*))) {
        logLine("skip vslot StateManager::onDestroyDevice: unreadable slot %p", destroySlot);
        rollbackResetAndLostIfNeeded();
        return false;
    }
    void* curDestroy = *destroySlot;
    if (!curDestroy) {
        logLine("skip vslot StateManager::onDestroyDevice: null target at %p", destroySlot);
        rollbackResetAndLostIfNeeded();
        return false;
    }
    if (curDestroy == reinterpret_cast<void*>(&hookStateMgrOnDestroyDevice)) {
        logLine("StateManager::onDestroyDevice already hooked at %p", destroySlot);
        return g_origStateMgrOnLostDevice != nullptr &&
               g_origStateMgrOnResetDevice != nullptr &&
               g_origStateMgrOnDestroyDevice != nullptr;
    }
    if (reinterpret_cast<uintptr_t>(curDestroy) != expectedDestroy) {
        logLine("chaining vslot StateManager::onDestroyDevice: existing=%p != retail=%p (e.g. pr_qol/overlay)",
                curDestroy, reinterpret_cast<void*>(expectedDestroy));
    }
    if (!propti::patchVtableSlotAt(destroySlot, 0,
                                   reinterpret_cast<const void*>(&hookStateMgrOnDestroyDevice),
                                   reinterpret_cast<void**>(&g_origStateMgrOnDestroyDevice),
                                   &logLine, "StateManager::onDestroyDevice")) {
        g_origStateMgrOnDestroyDevice = nullptr;
        rollbackResetAndLostIfNeeded();
        return false;
    }
    logLine("StateManager device lifecycle vtable hooks installed (onLost=1 onReset=1 onDestroy=1)");
    return true;
}

void initOnce() {
    InitOnceExecuteOnce(&g_initOnce, initOnceCallback, nullptr, nullptr);
}

void shutdownOnce(bool inDllMain) {
    if (g_shutdownDone.exchange(true, std::memory_order_acq_rel)) return;
    if (inDllMain) {
        // Under OS loader lock (DllMain DLL_PROCESS_DETACH): never call g_pool.stop()
        // (WaitForSingleObject deadlocks because DLL_THREAD_DETACH needs the loader lock),
        // never call COM Release(), and flush stats via the heap/CRT-free raw Win32 path.
        g_pool.abandonForProcessExit();
        g_log.setDetaching(true);
        logAllStatsOnce(true);
        return;
    }
    prstatus::shutdownStatusOverlay();
    propti::shutdownOverlapHooks();
    g_pool.stop();
    propti::shutdownFrameOpt();
    propti::shutdownTexPrefetch();
    propti::resetTexVaOptCaches();
    propti::resetRaShaderCaches();
    propti::lodfade::resetDeviceCaches();
    propti::resetHudOptCaches();
    propti::drainMemoryOptDeferredFrees();
    logAllStatsOnce(false);
}

} // namespace

namespace propti {

void notifyLevelReset() {
    prdiag::noteLevelReset();
    const uint32_t n = g_levelResetCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 32) {
        logLine("event: level_reset #%u", static_cast<unsigned>(n));
    }
    // Always join async overlap lanes FIRST before clearing any engine/hook caches.
    resetOverlapCaches();
    resetRaShaderCaches();
    lodfade::resetLevelCaches();
    resetTerrainCaches();
    resetEnqueueCaches();
    resetHudOptCaches();
    resetObjectDrawerCaches();
    resetOverGrowthCaches();
    resetSimCaches();
    resetFrameCaches();
    resetLightManagerCaches();
    resetLoadOptSessionCaches();
    resetTexVaOptCaches();
    invalidateConsoleCache();
    invalidatePrefetchCdCache();
    drainMemoryOptDeferredFrees();
    flushCurrentThreadMemoryCache();
    reclaimEmptyMemorySlabs(true);
}

void unbindDirectDeviceResources() {
    if (!g_rendMod) return;
    auto* rendBase = reinterpret_cast<uint8_t*>(g_rendMod);
    auto** pRendObj = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_RendererBase);
    if (!propti::isReadable(pRendObj, sizeof(void*)) || !*pRendObj) return;
    auto** pDev = reinterpret_cast<IDirect3DDevice9**>(static_cast<uint8_t*>(*pRendObj) + 0x0C);
    if (!propti::isReadable(pDev, sizeof(void*)) || !*pDev) return;
    IDirect3DDevice9* dev = *pDev;
    // Unbind any direct-D3D textures, instancing VB streams, and index buffer before
    // StateManager::onLostDevice / IDirect3DDevice9::Reset so no device or wrapper layer
    // holds a lingering reference to a D3DPOOL_DEFAULT resource.
    D3DCAPS9 caps{};
    const bool hasCaps = SUCCEEDED(dev->GetDeviceCaps(&caps));
    const UINT maxStreams = hasCaps ? (caps.MaxStreams < 16u ? static_cast<UINT>(caps.MaxStreams) : 16u) : 16u;
    const UINT maxRts = hasCaps ? (caps.NumSimultaneousRTs < 4u ? static_cast<UINT>(caps.NumSimultaneousRTs) : 4u) : 4u;
    const bool hasSm3 = !hasCaps || caps.VertexShaderVersion >= D3DVS_VERSION(3, 0);
    const bool hasDmap = !hasCaps || (caps.DevCaps2 & D3DDEVCAPS2_DMAPNPATCH) != 0;

    for (UINT stage = 0; stage < 16; ++stage) {
        dev->SetTexture(stage, nullptr);
    }
    if (hasDmap) {
        dev->SetTexture(D3DDMAPSAMPLER, nullptr);
    }
    if (hasSm3) {
        for (UINT vt = D3DVERTEXTEXTURESAMPLER0; vt <= D3DVERTEXTEXTURESAMPLER3; ++vt) {
            dev->SetTexture(vt, nullptr);
        }
    }
    for (UINT stream = 0; stream < maxStreams; ++stream) {
        dev->SetStreamSource(stream, nullptr, 0, 0);
        if (hasSm3) {
            dev->SetStreamSourceFreq(stream, 1u);
        }
    }
    dev->SetIndices(nullptr);
    dev->SetVertexDeclaration(nullptr);
    dev->SetVertexShader(nullptr);
    dev->SetPixelShader(nullptr);
    dev->SetDepthStencilSurface(nullptr);
    for (UINT rt = 1; rt < maxRts; ++rt) {
        dev->SetRenderTarget(rt, nullptr);
    }
}

void resetDeviceLifecycleCaches(bool unbindDevice) {
    resetOverlapCaches();
    if (unbindDevice) {
        unbindDirectDeviceResources();
    }
    resetRaShaderCaches();
    lodfade::resetDeviceCaches();
    resetTerrainCaches();
    resetEnqueueCaches();
    resetObjectDrawerCaches();
    resetOverGrowthCaches();
    resetHudOptCaches();
    resetFrameCaches();
    resetLightManagerCaches();
    resetTexVaOptCaches();
}

void notifyDeviceLost() {
    prdiag::noteDeviceReset();
    const uint32_t n = g_deviceResetCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 32) {
        logLine("event: device_lost #%u", static_cast<unsigned>(n));
    }
    resetDeviceLifecycleCaches(true);
    prstatus::onDeviceLost();
}

void notifyDeviceReset() {
    prdiag::noteDeviceReset();
    const uint32_t n = g_deviceResetCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 32) {
        logLine("event: device_reset #%u", static_cast<unsigned>(n));
    }
    resetDeviceLifecycleCaches(false);
}

void notifyDeviceDestroy() {
    prdiag::noteDeviceReset();
    const uint32_t n = g_deviceResetCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 32) {
        logLine("event: device_destroy #%u", static_cast<unsigned>(n));
    }
    resetDeviceLifecycleCaches(true);
    prstatus::onDeviceDestroy();
}

} // namespace propti

extern "C" {

PR_HOOK_ALIGN __declspec(dllexport) int WINAPI PrOpti_Init() {
    initOnce();
    return g_cfg.enabled ? 1 : 0;
}

PR_HOOK_ALIGN __declspec(dllexport) void WINAPI PrOpti_Shutdown() {
    shutdownOnce(false);
}

PR_HOOK_ALIGN __declspec(dllexport) int WINAPI PrOpti_Version() {
    return 1;
}

PR_HOOK_ALIGN __declspec(dllexport) void WINAPI PrOpti_SetFrameInterpGuards(int enabled) {
    const bool on = (enabled != 0);
    propti::setFrameOptInterpGuards(on);
    propti::setSimFrameInterpGuards(on);
    logLine("frame_interp_guards: %s via PrOpti_SetFrameInterpGuards", on ? "enabled" : "disabled");
}

} // extern "C"

PR_HOOK_ALIGN BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_self = hinstDLL;
        // Keep DLL_THREAD_DETACH notifications enabled so runtime memory_opt flushes
        // exiting threads' TLS slab magazines back to central pools.
    } else if (fdwReason == DLL_THREAD_DETACH) {
        propti::onMemoryOptThreadDetach();
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        shutdownOnce(true);
    }
    return TRUE;
}
