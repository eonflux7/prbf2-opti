#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "config.h"
#include "console_opt.h"
#include "enqueue_opt.h"
#include "file_index_opt.h"
#include "frame_arena.h"
#include "frame_opt.h"
#include "hud_opt.h"
#include "lifecycle.h"
#include "light_mgr_opt.h"
#include "load_opt.h"
#include "object_drawer_opt.h"
#include "overgrowth_opt.h"
#include "overlap_opt.h"
#include "pr_offsets.h"
#include "ra_shader_opt.h"
#include "sim_opt.h"
#include "terrain_opt.h"
#include "tex_prefetch_opt.h"
#include "thread_pool.h"

namespace {

HMODULE g_self = nullptr;
propti::Config g_cfg{};
propti::ThreadPool g_pool;
INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
std::atomic<bool> g_shutdownDone{false};
SRWLOCK g_logLock = SRWLOCK_INIT;
std::string g_logPath;
std::atomic<bool> g_statsLogged{false};

using FnStateMgrOnResetDevice = void (__attribute__((thiscall)) *)(void* self);
FnStateMgrOnResetDevice g_origStateMgrOnResetDevice = nullptr;

void __attribute__((thiscall)) hookStateMgrOnResetDevice(void* self) {
    propti::notifyDeviceReset();
    if (g_origStateMgrOnResetDevice) {
        g_origStateMgrOnResetDevice(self);
    }
}

bool installStateMgrResetVtableHook(HMODULE rendMod);

void logLine(const char* fmt, ...) {
    if (!g_cfg.logEnabled || g_logPath.empty()) return;
    AcquireSRWLockExclusive(&g_logLock);
    std::FILE* fp = std::fopen(g_logPath.c_str(), "ab");
    if (fp) {
        std::fprintf(fp, "[pr_opti] ");
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(fp, fmt, ap);
        va_end(ap);
        std::fprintf(fp, "\n");
        std::fclose(fp);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

void logAllStatsOnce() {
    if (g_statsLogged.exchange(true, std::memory_order_acq_rel)) return;
    propti::logLoadOptStats(&logLine);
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
    propti::logTerrainOptStats(&logLine);
}

std::string getModuleDir(HMODULE mod) {
    char path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameA(mod, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return ".";
    char* slash = std::strrchr(path, '\\');
    if (slash) *slash = '\0';
    return std::string(path);
}

BOOL CALLBACK initOnceCallback(PINIT_ONCE, PVOID, PVOID*) {
    std::string dir = getModuleDir(g_self);
    std::string iniPath = dir + "\\pr_opti.ini";
    g_cfg = propti::loadConfig(iniPath.c_str());

    const char* benchOut = std::getenv("PRBENCH_OUT_DIR");
    if (benchOut && benchOut[0]) {
        g_logPath = std::string(benchOut) + "\\pr_opti.log";
    } else {
        g_logPath = dir + "\\pr_opti.log";
    }

    HMODULE exeMod = GetModuleHandleA(nullptr);
    HMODULE rendMod = GetModuleHandleA("RendDX9.dll");
    HMODULE memMod = GetModuleHandleA("Memory.dll");

#ifndef PR_OPTI_VERSION_STR
#define PR_OPTI_VERSION_STR "1.1.0"
#endif

    logLine("loaded: version=%s enabled=%d cull=%d sim=%d light_fast=%d rashader=%d terrain=%d hud_render=%d mt_cull=%d mt_enq=%d mt_ovl=%d mt_og=%d l1_gsi=%d l2a=%d l2b=%d l2c=%d l5=%d l6=%d l7=%d l8=%d threads=%d",
            PR_OPTI_VERSION_STR,
            g_cfg.enabled ? 1 : 0,
            g_cfg.optCullPrep ? 1 : 0,
            g_cfg.optSimOpt ? 1 : 0,
            g_cfg.optLightFast ? 1 : 0,
            g_cfg.optRaShader ? 1 : 0,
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
            g_cfg.workerThreads);
    logLine("modules: exe=%p RendDX9=%p Memory=%p", exeMod, rendMod, memMod);

    if (!g_cfg.enabled) {
        logLine("disabled by config; standing down");
        return TRUE;
    }

    // Load-time optimizations (install early, before SwiffHost::init / level load)
    propti::installLoadOptHooks(exeMod, rendMod, g_cfg, &logLine);
    propti::installFileIndexHooks(exeMod, g_cfg, &logLine);
    propti::installConsoleOptHooks(exeMod, g_cfg, &logLine);
    propti::installHudOptHooks(exeMod, g_cfg, &logLine);
    propti::installTexPrefetchHooks(rendMod, g_cfg, &logLine);

    if (rendMod && (g_cfg.mtCullPrep || g_cfg.mtEnqueue || g_cfg.mtOverGrowth)) {
        int workers = g_cfg.workerThreads;
        if (workers <= 0) {
            SYSTEM_INFO si{};
            GetSystemInfo(&si);
            workers = static_cast<int>(si.dwNumberOfProcessors > 1 ? si.dwNumberOfProcessors - 1 : 1);
            if (workers > 6) workers = 6;
        }
        g_pool.start(static_cast<uint32_t>(workers));
        logLine("worker pool started: %u workers", g_pool.workerCount());
    }

    // Hook modules (Phase 1A/2A ObjectDrawer, Phase 1B LightManager, Phase 1C RaShader,
    // Phase 2B parallel enqueue, Phase 2C async overlap) attach here.
    if (rendMod) {
        installStateMgrResetVtableHook(rendMod);
        if (g_cfg.optCullPrep) {
            propti::installObjectDrawerHooks(exeMod, rendMod, g_cfg, &g_pool, &logLine);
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
        if (g_cfg.mtOverGrowth) {
            propti::installOverGrowthHooks(rendMod, g_cfg, &g_pool, &logLine);
        }
        if (g_cfg.mtOverlap) {
            propti::installOverlapHooks(exeMod, rendMod, g_cfg, &logLine);
        }
    }
    return TRUE;
}

bool installStateMgrResetVtableHook(HMODULE rendMod) {
    if (!rendMod) return false;
    auto* rendBase = reinterpret_cast<uint8_t*>(rendMod);
    void** slot = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kVtableSlot_StateMgr_OnResetDevice);
    void* expected = rendBase + proffsets::renddx9::kFn_StateMgr_OnResetDevice;
    if (*slot != expected) {
        logLine("skip StateManager::onResetDevice vtable hook: actual %p != expected %p", *slot, expected);
        return false;
    }
    DWORD oldProt = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
        logLine("skip StateManager::onResetDevice vtable hook: VirtualProtect failed");
        return false;
    }
    g_origStateMgrOnResetDevice = reinterpret_cast<FnStateMgrOnResetDevice>(*slot);
    *slot = reinterpret_cast<void*>(&hookStateMgrOnResetDevice);
    VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
    logLine("StateManager::onResetDevice vtable hook installed (slot=%p orig=%p)", slot, expected);
    return true;
}

void initOnce() {
    InitOnceExecuteOnce(&g_initOnce, initOnceCallback, nullptr, nullptr);
}

void shutdownOnce() {
    if (g_shutdownDone.exchange(true, std::memory_order_acq_rel)) return;
    propti::shutdownOverlapHooks();
    g_pool.stop();
    logAllStatsOnce();
}

} // namespace

namespace propti {

void notifyLevelReset() {
    resetRaShaderCaches();
    resetTerrainCaches();
    resetEnqueueCaches();
    resetObjectDrawerCaches();
    resetOverGrowthCaches();
    resetSimCaches();
    resetFrameCaches();
    invalidateConsoleCache();
}

void notifyDeviceReset() {
    resetRaShaderCaches();
    resetTerrainCaches();
    resetEnqueueCaches();
}

} // namespace propti

extern "C" {

__declspec(dllexport) int WINAPI PrOpti_Init() {
    initOnce();
    return g_cfg.enabled ? 1 : 0;
}

__declspec(dllexport) void WINAPI PrOpti_Shutdown() {
    shutdownOnce();
}

__declspec(dllexport) int WINAPI PrOpti_Version() {
    return 1;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_self = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        if (lpvReserved == nullptr) {
            shutdownOnce();
        } else {
            logAllStatsOnce();
        }
    }
    return TRUE;
}
