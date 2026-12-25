#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "audio_qol.h"
#include "bugfixes_qol.h"
#include "ergonomics_qol.h"
#include "frame_pacer.h"
#include "graphics_qol.h"
#include "input_qol.h"
#include "net_qol.h"
#include "precision_qol.h"
#include "qol_config.h"
#include "window_hook.h"

namespace {

HMODULE g_self = nullptr;
prqol::QolConfig g_cfg{};
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_statsLogged{false};
std::atomic<bool> g_shutdownDone{false};
SRWLOCK g_logLock = SRWLOCK_INIT;
std::string g_logPath;

void logLine(const char* fmt, ...) {
    if (!g_cfg.logEnabled || g_logPath.empty()) return;
    AcquireSRWLockExclusive(&g_logLock);
    std::FILE* fp = std::fopen(g_logPath.c_str(), "ab");
    if (fp) {
        std::fprintf(fp, "[pr_qol] ");
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(fp, fmt, ap);
        va_end(ap);
        std::fprintf(fp, "\n");
        std::fclose(fp);
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

std::string getModuleDir(HMODULE mod) {
    char path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameA(mod, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return ".";
    char* slash = std::strrchr(path, '\\');
    if (slash) *slash = '\0';
    return std::string(path);
}

void initOnce() {
    if (g_initialized.exchange(true, std::memory_order_acq_rel)) return;

    std::string dir = getModuleDir(g_self);
    std::string iniPath = dir + "\\pr_qol.ini";
    g_cfg = prqol::loadQolConfig(iniPath.c_str());

    const char* benchOut = std::getenv("PRBENCH_OUT_DIR");
    if (benchOut && benchOut[0]) {
        g_logPath = std::string(benchOut) + "\\pr_qol.log";
    } else {
        g_logPath = dir + "\\pr_qol.log";
    }

    HMODULE exeMod = GetModuleHandleA(nullptr);
    HMODULE rendMod = GetModuleHandleA("RendDX9.dll");
    HMODULE rhooksMod = GetModuleHandleA("rhooks.dll");

#ifndef PR_QOL_VERSION_STR
#define PR_QOL_VERSION_STR "0.4.0"
#endif

    logLine("loaded: version=%s enabled=%d raw_input=%d kbd_fix=%d deadzone_fix=%d axis_quant=%d dropped_taps=%d joy_fix=%d net_interp=%d(lan=%d,interp=%d,extrap=%d) sock_tune=%d qos=%d rem_soldier=%d rem_turret=%d pacer=%d(mode=%d,%d/%d/%d) render_ahead=%d interp_prec=%d gtime=%d af=%dx(lod=%.2f) atoc=%d shadow_res=%d shadow_stab=%d doppler=%d hotplug=%d render_listener=%d max_voices=%d hrtf=%d(id=%d) limiter=%d flash=%d duck=%.2f load_vol=%.2f earplugs=0x%02X(%.2f) uw_fov=%d zoom_sens=%d(coeff=%.2f) ads_sens=%.2f",
            PR_QOL_VERSION_STR,
            g_cfg.enabled ? 1 : 0,
            g_cfg.rawInput ? 1 : 0,
            g_cfg.kbdOverflowFix ? 1 : 0,
            g_cfg.fixLookDeadzone ? 1 : 0,
            g_cfg.fixAxisQuantization ? 1 : 0,
            g_cfg.fixDroppedTaps ? 1 : 0,
            g_cfg.fixJoystickFreeze ? 1 : 0,
            g_cfg.netInterpFix ? 1 : 0,
            g_cfg.forceLanRate ? 1 : 0,
            g_cfg.interpMs,
            g_cfg.extrapMs,
            g_cfg.netSocketTuning ? 1 : 0,
            g_cfg.netQosPriority ? 1 : 0,
            g_cfg.fixRemoteSoldierInterp ? 1 : 0,
            g_cfg.fixRemoteTurretInterp ? 1 : 0,
            g_cfg.framePacer ? 1 : 0,
            g_cfg.pacerMode,
            g_cfg.fpsCapGame,
            g_cfg.fpsCapMenu,
            g_cfg.fpsCapUnfocused,
            g_cfg.renderAheadLimit,
            g_cfg.fixInterpTimePrecision ? 1 : 0,
            g_cfg.fixGlobalTimePrecision ? 1 : 0,
            g_cfg.anisotropy,
            g_cfg.anisoLodBias,
            g_cfg.msaaAtoc ? 1 : 0,
            g_cfg.shadowMapSize,
            g_cfg.shadowStabilize ? 1 : 0,
            g_cfg.fixAudioDoppler ? 1 : 0,
            g_cfg.audioHotplug ? 1 : 0,
            g_cfg.audioRenderListener ? 1 : 0,
            g_cfg.audioMaxVoices,
            g_cfg.audioHrtf,
            g_cfg.audioHrtfId,
            g_cfg.audioLimiter ? 1 : 0,
            g_cfg.flashOnLoad ? 1 : 0,
            g_cfg.unfocusedVolume,
            g_cfg.loadingVolume,
            g_cfg.earplugsKey,
            g_cfg.earplugsVolume,
            g_cfg.ultrawideFov ? 1 : 0,
            g_cfg.zoomSensScale ? 1 : 0,
            g_cfg.zoomSensCoeff,
            g_cfg.adsSensScale);
    logLine("modules: exe=%p RendDX9=%p rhooks=%p", exeMod, rendMod, rhooksMod);

    if (!g_cfg.enabled) {
        logLine("disabled by config; standing down");
        return;
    }

    uintptr_t exeBase = reinterpret_cast<uintptr_t>(exeMod);
    uintptr_t rendBase = reinterpret_cast<uintptr_t>(rendMod);

    // Phase 0: Shared Window::wndProc hook (needed by raw_input, axis_quant, dropped_taps, frame_pacer, focus ducking, earplugs hotkey, taskbar flash)
    if (exeBase && (g_cfg.rawInput || g_cfg.fixAxisQuantization || g_cfg.fixDroppedTaps || g_cfg.framePacer || g_cfg.flashOnLoad || g_cfg.unfocusedVolume < 0.999f || g_cfg.earplugsKey != 0)) {
        prqol::installWindowHook(exeBase, &logLine);
    }

    // Phase 1: Input modernization
    if (exeBase) {
        prqol::installInputQol(exeBase, rendBase, g_cfg, &logLine);
    }

    // Phase 2: Network compensation, socket tuning & remote soldier interpolation
    if (exeBase) {
        prqol::installNetQol(exeBase, g_cfg, &logLine);
    }

    // Phase 3: Hybrid frame pacer, display latency & frame-interpolation time precision
    if (exeBase || rendBase) {
        prqol::installFramePacer(exeBase, rendBase, g_cfg, &logLine);
    }

    // Phase 4: Verified retail PR bugfix pack, graphics clarity, audio fixes & 8km large-map precision
    prqol::installBugfixQol(exeBase, rendBase, g_cfg, &logLine);
    prqol::installPrecisionQol(exeBase, rendBase, g_cfg, &logLine);
    prqol::installGraphicsQol(rendBase, g_cfg, &logLine);
    prqol::installAudioQol(exeBase, rendBase, g_cfg, &logLine);

    // Phase 5: Alt-Tab & opt-in ergonomics
    prqol::installErgonomicsQol(exeBase, rendBase, g_cfg, &logLine);
}

void logAllStatsOnce() {
    if (!g_initialized.load(std::memory_order_acquire)) return;
    if (g_statsLogged.exchange(true, std::memory_order_acq_rel)) return;
    prqol::logInputQolStats(&logLine);
    prqol::logNetQolStats(&logLine);
    prqol::logFramePacerStats(&logLine);
    prqol::logBugfixQolStats(&logLine);
    prqol::logPrecisionQolStats(&logLine);
    prqol::logGraphicsQolStats(&logLine);
    prqol::logAudioQolStats(&logLine);
    prqol::logErgonomicsQolStats(&logLine);
}

void shutdownOnce(bool underLoaderLock) {
    if (!g_initialized.load(std::memory_order_acquire)) return;
    if (g_shutdownDone.exchange(true, std::memory_order_acq_rel)) return;
    logAllStatsOnce();
    prqol::shutdownAudioQol();
    prqol::shutdownErgonomicsQol();
    prqol::shutdownFramePacer(underLoaderLock);
    prqol::shutdownNetQol(underLoaderLock);
}

} // namespace

extern "C" {

__declspec(dllexport) int WINAPI PrQol_Init() {
    initOnce();
    return g_cfg.enabled ? 1 : 0;
}

__declspec(dllexport) void WINAPI PrQol_FlushStats() {
    logAllStatsOnce();
}

__declspec(dllexport) void WINAPI PrQol_Shutdown() {
    shutdownOnce(false);
}

__declspec(dllexport) int WINAPI PrQol_Version() {
    return 1;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_self = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        if (lpvReserved == nullptr) {
            shutdownOnce(true);
        } else {
            // Normal ExitProcess(): worker threads are already terminated, so never join
            // threads or touch COM — just flush atomic *_stats summaries to pr_qol.log.
            logAllStatsOnce();
        }
    }
    return TRUE;
}
