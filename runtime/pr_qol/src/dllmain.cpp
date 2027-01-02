#include <windows.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "audio_qol.h"
#include "bugfixes_qol.h"
#include "diag.h"
#include "ergonomics_qol.h"
#include "frame_pacer.h"
#include "graphics_qol.h"
#include "input_qol.h"
#include "net_qol.h"
#include "precision_qol.h"
#include "qol_config.h"
#include "status_overlay.h"
#include "window_hook.h"

namespace {

HMODULE g_self = nullptr;
prqol::QolConfig g_cfg{};
std::atomic<bool> g_initialized{false};
std::atomic<bool> g_statsLogged{false};
std::atomic<bool> g_shutdownDone{false};
prdiag::LogSink g_log;
bool g_trackingInitMismatches = false;
int g_initHookMismatches = 0;

void logLine(const char* fmt, ...) {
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

std::string getModuleDir(HMODULE mod) {
    return prdiag::getModuleDirUtf8(mod);
}

void initOnce() {
    if (g_initialized.exchange(true, std::memory_order_acq_rel)) return;

    std::string dir = getModuleDir(g_self);
    std::string iniPath = dir + "\\pr_qol.ini";
    g_cfg = prqol::loadQolConfig(iniPath.c_str());

    g_log.init(dir.c_str(), "pr_qol.log", "pr_qol", g_cfg.logEnabled);

    HMODULE exeMod = GetModuleHandleA(nullptr);
    HMODULE rendMod = GetModuleHandleA("RendDX9.dll");
    HMODULE rhooksMod = GetModuleHandleA("rhooks.dll");

#ifndef PR_QOL_VERSION_STR
#define PR_QOL_VERSION_STR "0.7.5-beta.2"
#endif
#ifndef PR_OPTI_GIT_SHA_STR
#define PR_OPTI_GIT_SHA_STR "unknown"
#endif

    logLine("loaded: version=%s git=%s enabled=%d crash_dumps=%d allow_unverified=%d raw_input=%d hw_cursor=%d kbd_fix=%d deadzone_fix=%d axis_quant=%d dropped_taps=%d joy_fix=%d net_interp=%d(lan=%d,interp=%d,extrap=%d) sock_tune=%d qos=%d rem_soldier=%d rem_turret=%d rem_veh=%d rem_proj=%d rem_dev=%d recoil_replay=%d recoil_smooth=%dms pacer=%d(mode=%d,%d/%d/%d) render_ahead=%d interp_prec=%d interp_guards=%d gtime=%d af=%dx(lod=%.2f) atoc=%d shadow_res=%d shadow_stab=%d doppler=%d hotplug=%d render_listener=%d max_voices=%d hrtf=%d(id=%d) eax=%d limiter=%d borderless=%d flash=%d duck=%.2f load_vol=%.2f earplugs=0x%02X(%.2f) zoom_sens=%d(coeff=%.2f) ads_sens=%.2f",
            PR_QOL_VERSION_STR,
            PR_OPTI_GIT_SHA_STR,
            g_cfg.enabled ? 1 : 0,
            g_cfg.crashDumps ? 1 : 0,
            g_cfg.allowUnverified ? 1 : 0,
            g_cfg.rawInput ? 1 : 0,
            g_cfg.hardwareCursor,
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
            g_cfg.fixRemoteVehicleInterp ? 1 : 0,
            g_cfg.fixRemoteProjectileInterp ? 1 : 0,
            g_cfg.remoteWeaponDeviation ? 1 : 0,
            g_cfg.fixRecoilReplay ? 1 : 0,
            g_cfg.recoilSnapSmoothMs,
            g_cfg.framePacer ? 1 : 0,
            g_cfg.pacerMode,
            g_cfg.fpsCapGame,
            g_cfg.fpsCapMenu,
            g_cfg.fpsCapUnfocused,
            g_cfg.renderAheadLimit,
            g_cfg.fixInterpTimePrecision ? 1 : 0,
            g_cfg.fixFrameInterpGuards ? 1 : 0,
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
            g_cfg.audioEax ? 1 : 0,
            g_cfg.audioLimiter ? 1 : 0,
            g_cfg.borderless ? 1 : 0,
            g_cfg.flashOnLoad ? 1 : 0,
            g_cfg.unfocusedVolume,
            g_cfg.loadingVolume,
            g_cfg.earplugsKey,
            g_cfg.earplugsVolume,
            g_cfg.zoomSensScale ? 1 : 0,
            g_cfg.zoomSensCoeff,
            g_cfg.adsSensScale);
    if (g_log.fallbackUsed) {
        logLine("WARN: game folder (%s) not writable; writing logs to fallback %s",
                dir.c_str(), g_log.path.c_str());
    }
    logLine("modules: exe=%p RendDX9=%p rhooks=%p self=%p", exeMod, rendMod, rhooksMod, g_self);
    prdiag::logEnvironmentCensus(&logLine, g_self);

    const auto overlayMode = static_cast<prloader::OverlayMode>(g_cfg.statusOverlay);

    if (!g_cfg.enabled) {
        logLine("disabled by config; standing down");
        prstatus::reportToLoader(prloader::kModQol, prloader::kModDisabled,
                                 PR_QOL_VERSION_STR, "", overlayMode, g_cfg.checkUpdates);
        if (rendMod && overlayMode != prloader::kOverlayOff) {
            auto binRes = prdiag::verifyRetailBinariesDetailed(exeMod, rendMod, true, nullptr);
            prstatus::installStatusOverlay(prloader::kModQol, exeMod, rendMod,
                                           binRes.exeOk, binRes.rendOk,
                                           overlayMode, prloader::kModDisabled,
                                           PR_QOL_VERSION_STR, "", &logLine);
        }
        return;
    }

    prdiag::installCrashHandler("pr_qol", PR_QOL_VERSION_STR, PR_OPTI_GIT_SHA_STR,
                                g_log.dir.c_str(), &g_log, g_cfg.crashDumps);

    const auto binRes = prdiag::verifyRetailBinariesDetailed(exeMod, rendMod, g_cfg.allowUnverified, &logLine);
    if (!binRes.allowed) {
        g_cfg.enabled = false;
        const char* errDetail = (!binRes.exeOk && !binRes.rendOk)
                                    ? "unsupported PRBF2/RendDX9 - update needed"
                                    : (!binRes.exeOk ? "unsupported PRBF2.exe - update needed"
                                                     : "unsupported RendDX9.dll - update needed");
        prstatus::reportToLoader(prloader::kModQol, prloader::kModError,
                                 PR_QOL_VERSION_STR, errDetail, overlayMode, g_cfg.checkUpdates);
        prstatus::installStatusOverlay(prloader::kModQol, exeMod, rendMod,
                                       binRes.exeOk, binRes.rendOk,
                                       overlayMode, prloader::kModError,
                                       PR_QOL_VERSION_STR, errDetail, &logLine);
        return;
    }

    g_initHookMismatches = 0;
    g_trackingInitMismatches = true;

    uintptr_t exeBase = reinterpret_cast<uintptr_t>(exeMod);
    uintptr_t rendBase = reinterpret_cast<uintptr_t>(rendMod);

    // Phase 0: Shared Window::wndProc hook (needed by raw_input, hardware_cursor, axis_quant, dropped_taps, frame_pacer, borderless, focus ducking, earplugs hotkey, taskbar flash)
    if (exeBase && (g_cfg.rawInput || g_cfg.hardwareCursor >= 0 || g_cfg.fixAxisQuantization || g_cfg.fixDroppedTaps || g_cfg.framePacer || g_cfg.borderless || g_cfg.flashOnLoad || g_cfg.unfocusedVolume < 0.999f || g_cfg.earplugsKey != 0)) {
        prqol::installWindowHook(exeBase, &logLine);
    }
    prqol::setBorderlessMode(g_cfg.borderless);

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

    g_trackingInitMismatches = false;

    prloader::ModuleState modState = prloader::kModOk;
    std::string detail;
    if (!binRes.exeOk || !binRes.rendOk) {
        modState = prloader::kModWarn;
        detail = "unverified binary";
    } else if (g_initHookMismatches > 0) {
        modState = prloader::kModWarn;
        char buf[96];
        std::snprintf(buf, sizeof(buf), "%d hook%s skipped - see pr_qol.log",
                      g_initHookMismatches, g_initHookMismatches == 1 ? "" : "s");
        detail = buf;
    }

    prstatus::reportToLoader(prloader::kModQol, modState,
                             PR_QOL_VERSION_STR, detail.c_str(),
                             overlayMode, g_cfg.checkUpdates);
    prstatus::installStatusOverlay(prloader::kModQol, exeMod, rendMod,
                                   binRes.exeOk, binRes.rendOk,
                                   overlayMode, modState,
                                   PR_QOL_VERSION_STR, detail.c_str(), &logLine);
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
    prqol::logWindowHookStats(&logLine);
    prqol::logAudioQolStats(&logLine);
    prqol::logErgonomicsQolStats(&logLine);
}

void shutdownOnce(bool underLoaderLock) {
    if (!g_initialized.load(std::memory_order_acquire)) return;
    if (g_shutdownDone.exchange(true, std::memory_order_acq_rel)) return;
    if (!underLoaderLock) {
        prstatus::shutdownStatusOverlay();
    }
    logAllStatsOnce();
    prqol::shutdownInputQol();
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

__declspec(dllexport) int WINAPI PrQol_WantsFrameInterpGuards() {
    return (g_cfg.enabled && g_cfg.fixFrameInterpGuards) ? 1 : 0;
}

__declspec(dllexport) void WINAPI PrQol_OnDirect3DCreate9(void* d3d9Ptr) {
    prqol::onDirect3DCreate9(d3d9Ptr);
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
            // threads or touch COM — just flush atomic *_stats summaries non-blockingly.
            g_log.setDetaching(true);
            logAllStatsOnce();
        }
    }
    return TRUE;
}
