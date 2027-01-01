#include "frame_pacer.h"

#include <windows.h>
#include <mmsystem.h>
#include <emmintrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "net_qol.h"
#include "pr_offsets.h"
#include "window_hook.h"

namespace prqol {

namespace {

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

constexpr DWORD kD3dGetDataFlush = 1u;

// Minimal Win10/11 ABI definitions so pr_qol.dll needs zero extra static imports or new SDK headers
struct LocalProcessPowerThrottlingState {
    ULONG version;
    ULONG controlMask;
    ULONG stateMask;
};
constexpr ULONG kProcessPowerThrottlingCurrentVersion = 1u;
constexpr ULONG kProcessPowerThrottlingExecutionSpeed = 0x1u;
constexpr ULONG kProcessPowerThrottlingIgnoreTimerResolution = 0x4u;
constexpr int kProcessPowerThrottlingInfoClass = 4;

struct LocalCpuSetInfo {
    DWORD size;
    DWORD type;
    union {
        struct {
            DWORD id;
            WORD group;
            BYTE logicalProcessorIndex;
            BYTE coreIndex;
            BYTE lastLevelCacheIndex;
            BYTE numaNodeIndex;
            BYTE efficiencyClass;
            BYTE allFlags;
            DWORD reserved;
            DWORD64 allocationTag;
        } cpuSet;
    };
};

// Minimal DWM_TIMING_INFO layout (Vista+, cbSize = 292 on x86 / 304 on x64 with #pragma pack(1))
#pragma pack(push, 1)
struct LocalUnsignedRatio {
    UINT32 uiNumerator;
    UINT32 uiDenominator;
};
struct LocalDwmTimingInfo {
    UINT32 cbSize;
    LocalUnsignedRatio rateRefresh;
    UINT64 qpcRefreshPeriod;
    LocalUnsignedRatio rateCompose;
    UINT64 qpcVBlank;
    UINT64 cRefresh;
    UINT32 cDXRefresh;
    UINT64 qpcCompose;
    UINT64 cFrame;
    UINT32 cDXPresent;
    UINT64 cRefreshFrame;
    UINT64 cFrameSubmitted;
    UINT32 cDXPresentSubmitted;
    UINT64 cFrameConfirmed;
    UINT32 cDXPresentConfirmed;
    UINT64 cRefreshConfirmed;
    UINT32 cDXRefreshConfirmed;
    UINT64 cFramesLate;
    UINT32 cFramesOutstanding;
    UINT64 cFrameDisplayed;
    UINT64 qpcFrameDisplayed;
    UINT64 cRefreshFrameDisplayed;
    UINT64 cFrameComplete;
    UINT64 qpcFrameComplete;
    UINT64 cFramePending;
    UINT64 qpcFramePending;
    UINT64 cFramesDisplayed;
    UINT64 cFramesComplete;
    UINT64 cFramesPending;
    UINT64 cFramesAvailable;
    UINT64 cFramesDropped;
    UINT64 cFramesMissed;
    UINT64 cRefreshNextDisplayed;
    UINT64 cRefreshNextPresented;
    UINT64 cRefreshesDisplayed;
    UINT64 cRefreshesPresented;
    UINT64 cRefreshStarted;
    UINT64 cPixelsReceived;
    UINT64 cPixelsDrawn;
    UINT64 cBuffersEmpty;
};
#pragma pack(pop)
static_assert(sizeof(LocalDwmTimingInfo) == 292, "LocalDwmTimingInfo must match x86 DWM_TIMING_INFO (292 bytes)");

using FnDwmGetCompositionTimingInfo = HRESULT(WINAPI*)(HWND hwnd, LocalDwmTimingInfo* pTimingInfo);

uintptr_t g_exeBase = 0;
uintptr_t g_rendBase = 0;
QolConfig g_cfg{};
LogFn g_logFn = nullptr;
HANDLE g_waitTimer = nullptr;
bool g_hiResTimer = false;
std::atomic<bool> g_timerPeriodSet{false};
std::atomic<bool> g_timerMgmtActive{false};
int64_t g_qpcFreq = 1;
int64_t g_lastFrameQpc = 0;
int64_t g_frameWorkStartQpc = 0;
int64_t g_lastFenceDoneQpc = 0;
double g_emaOversleepSec = 0.0005;
double g_emaFenceWaitSec = 0.0;
double g_emaWorkSec = 0.006;
void* g_enforcedRenderer = nullptr;
bool g_fenceTimeoutLogged = false;

HMODULE g_dwmMod = nullptr;
FnDwmGetCompositionTimingInfo g_fnDwmGetTiming = nullptr;
bool g_dwmAttempted = false;
bool g_dwmFailed = false;

std::atomic<bool> g_resetFrameAnchor{false};
std::atomic<uint32_t> g_dwmMonCheckEpoch{1};
bool g_dwmMonCacheValid = false;
uint32_t g_dwmMonCachedEpoch = 0;
HWND g_dwmMonCachedHwnd = nullptr;
int64_t g_dwmMonLastCheckQpc = 0;
double g_dwmMonCachedDwmHz = 0.0;
bool g_dwmMonCachedOk = true;
bool g_latentMixedHzLogged = false;

using FnDemoGetFrameTime = double(__thiscall*)(void* demoPtr, double engineFrameTime);
using FnDemoShouldLockFps = uint8_t(__thiscall*)(void* demoPtr);
using FnFrameInterpUpdate = void(__thiscall*)(void* thisPtr, int ticks);
using FnFrameInterpolate = void(__thiscall*)(void* thisPtr, float exactTime, float prevTickTime);
using FnFrameSnapshotObj = void(__thiscall*)(void* thisPtr, void* object);
using FnFrameInterpObj = void(__thiscall*)(void* thisPtr, void* object, float fraction);
using FnExeOpNew = void*(__cdecl*)(size_t);
using FnFiPushEntry = void(__thiscall*)(void* entriesVec, const void* entry);
using FnFiQuatFromMat = void(__thiscall*)(void* quat, const float* mat);
using FnFiQuatToMat = void(__thiscall*)(const void* quat, float* mat);
using FnFiQuatSlerp = void(__thiscall*)(void* dst, const void* a, const void* b, float t);
using FnSetRenderAhead = void(__thiscall*)(void* renderer, uint32_t limit);
using FnQueryWaitDone = void(__thiscall*)(void* query);

FnDemoGetFrameTime g_origDemoGetFrameTime = nullptr;
FnDemoShouldLockFps g_origDemoShouldLockFps = nullptr;
FnFrameInterpUpdate g_origFrameInterpUpdate = nullptr;
FnFrameInterpolate g_origFrameInterpolate = nullptr;
FnFrameSnapshotObj g_origSnapshotObj = nullptr;
FnFrameInterpObj g_origInterpObj = nullptr;
FnExeOpNew g_fnExeOpNew = nullptr;
FnFiPushEntry g_fnFiPushEntry = nullptr;
FnFiQuatFromMat g_fnFiQuatFromMat = nullptr;
FnFiQuatToMat g_fnFiQuatToMat = nullptr;
FnFiQuatSlerp g_fnFiQuatSlerp = nullptr;
void** g_playerMgrPtr = nullptr;
const uint32_t* g_cidCamPtr = nullptr;
const uint32_t* g_cidFreeCamPtr = nullptr;
const uint32_t* g_cidSoldierPtr = nullptr;
const uint32_t* g_cidRotBundlePtr = nullptr;
FnSetRenderAhead g_fnSetRenderAhead = nullptr;
FnQueryWaitDone g_origQueryWaitDone = nullptr;

std::atomic<uint64_t> g_pacedFrames{0};
std::atomic<uint64_t> g_timerWaits{0};
std::atomic<uint64_t> g_fenceWaits{0};
std::atomic<uint64_t> g_fenceYields{0};
std::atomic<uint64_t> g_fenceSleeps{0};
std::atomic<uint64_t> g_interpPrecisionFrames{0};
std::atomic<uint64_t> g_interpParentSoldierSnaps{0};
std::atomic<uint64_t> g_interpStationaryPcos{0};
std::atomic<uint64_t> g_interpTeleportsBlocked{0};
std::atomic<uint64_t> g_interpFastVertKept{0};
std::atomic<uint64_t> g_reflexSleeps{0};
std::atomic<uint64_t> g_latentVsyncFrames{0};

int64_t qpcNow() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

bool isInMainMenu() {
    if (!g_exeBase) return false;
    void* gameClient = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_GameClient);
    return gameClient == nullptr;
}

void setTimerPeriodActive(bool active) {
    if (active) {
        if (!g_timerPeriodSet.load(std::memory_order_acquire)) {
            if (timeBeginPeriod(1) == TIMERR_NOERROR) {
                g_timerPeriodSet.store(true, std::memory_order_release);
            }
        }
    } else {
        if (g_timerPeriodSet.exchange(false, std::memory_order_acq_rel)) {
            timeEndPeriod(1);
        }
    }
}

void onPacerFocusChanged(bool focused, HWND) {
    if (focused) {
        g_resetFrameAnchor.store(true, std::memory_order_release);
        g_dwmMonCheckEpoch.fetch_add(1, std::memory_order_release);
    }
    if (!g_timerMgmtActive.load(std::memory_order_acquire)) return;
    setTimerPeriodActive(focused);
}

void applyWin11PowerThrottlingOptOut(LogFn logFn) {
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (!k32) return;
    using FnSetProcessInformation = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
    auto pSetProcInfo = reinterpret_cast<FnSetProcessInformation>(
        reinterpret_cast<void*>(GetProcAddress(k32, "SetProcessInformation")));
    if (!pSetProcInfo) return;

    LocalProcessPowerThrottlingState state{};
    state.version = kProcessPowerThrottlingCurrentVersion;
    state.controlMask = kProcessPowerThrottlingExecutionSpeed |
                        kProcessPowerThrottlingIgnoreTimerResolution;
    state.stateMask = 0; // explicitly disable EcoQoS & timer-resolution throttling
    BOOL ok = pSetProcInfo(GetCurrentProcess(), kProcessPowerThrottlingInfoClass,
                           &state, sizeof(state));
    if (ok && logFn) {
        logFn("scheduler: disabled Win11 EcoQoS & timer-resolution throttling");
    }
}

void applyHybridPCoreHint(LogFn logFn) {
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    if (!k32) return;
    using FnGetSysCpuSets = BOOL(WINAPI*)(void*, ULONG, PULONG, HANDLE, ULONG);
    using FnSetThreadCpuSets = BOOL(WINAPI*)(HANDLE, const ULONG*, ULONG);
    auto pGet = reinterpret_cast<FnGetSysCpuSets>(
        reinterpret_cast<void*>(GetProcAddress(k32, "GetSystemCpuSetInformation")));
    auto pSet = reinterpret_cast<FnSetThreadCpuSets>(
        reinterpret_cast<void*>(GetProcAddress(k32, "SetThreadSelectedCpuSets")));
    if (!pGet || !pSet) return;

    ULONG needed = 0;
    pGet(nullptr, 0, &needed, GetCurrentProcess(), 0);
    if (needed == 0 || needed > 65536) return;

    std::vector<uint8_t> buf(needed);
    if (!pGet(buf.data(), needed, &needed, GetCurrentProcess(), 0)) return;

    uint8_t minEff = 255;
    uint8_t maxEff = 0;
    std::vector<const LocalCpuSetInfo*> entries;
    size_t off = 0;
    while (off + 8 <= needed) {
        const auto* info = reinterpret_cast<const LocalCpuSetInfo*>(buf.data() + off);
        if (info->size < 8 || off + info->size > needed) break;
        if (info->type == 0) { // CpuSetInformation
            entries.push_back(info);
            const uint8_t eff = info->cpuSet.efficiencyClass;
            if (eff < minEff) minEff = eff;
            if (eff > maxEff) maxEff = eff;
        }
        off += info->size;
    }

    // Only steer on truly hybrid CPUs (distinct EfficiencyClass values)
    if (entries.empty() || minEff == maxEff) return;

    std::vector<ULONG> pCoreIds;
    for (const auto* e : entries) {
        if (e->cpuSet.efficiencyClass == maxEff) {
            pCoreIds.push_back(e->cpuSet.id);
        }
    }
    if (pCoreIds.empty()) return;

    if (pSet(GetCurrentThread(), pCoreIds.data(), static_cast<ULONG>(pCoreIds.size())) && logFn) {
        logFn("scheduler: hinted main thread to %u P-core CPU sets (effClass=%u vs %u)",
              static_cast<unsigned>(pCoreIds.size()), maxEff, minEff);
    }
}

void ensureDwmTimingLoaded() {
    if (g_dwmAttempted) return;
    g_dwmAttempted = true;
    g_dwmMod = LoadLibraryA("dwmapi.dll");
    if (!g_dwmMod) {
        g_dwmFailed = true;
        return;
    }
    g_fnDwmGetTiming = reinterpret_cast<FnDwmGetCompositionTimingInfo>(
        reinterpret_cast<void*>(GetProcAddress(g_dwmMod, "DwmGetCompositionTimingInfo")));
    if (!g_fnDwmGetTiming) {
        g_dwmFailed = true;
    }
}

// Cached check: DwmGetCompositionTimingInfo(nullptr, &ti) always reports the primary monitor's
// refresh rate. Re-evaluates only on focus gain, HWND change, DWM Hz shift, or every ~2 seconds.
bool isGameMonitorPrimaryRefresh(HWND hwnd, uint32_t dwmHzNum, uint32_t dwmHzDen, int64_t nowQpc) {
    if (dwmHzNum == 0 || dwmHzDen == 0) {
        if (!g_latentMixedHzLogged && g_logFn) {
            g_latentMixedHzLogged = true;
            g_logFn("frame_pacer: latent_vsync skipped (invalid DWM refresh ratio %u/%u)",
                    dwmHzNum, dwmHzDen);
        }
        return false;
    }

    const double dwmHz = static_cast<double>(dwmHzNum) / static_cast<double>(dwmHzDen);
    const uint32_t epoch = g_dwmMonCheckEpoch.load(std::memory_order_acquire);
    const bool cacheStale =
        !g_dwmMonCacheValid ||
        (epoch != g_dwmMonCachedEpoch) ||
        (hwnd != g_dwmMonCachedHwnd) ||
        (nowQpc - g_dwmMonLastCheckQpc >= g_qpcFreq * 2) ||
        (std::fabs(dwmHz - g_dwmMonCachedDwmHz) > 0.5);

    if (!cacheStale) {
        return g_dwmMonCachedOk;
    }

    g_dwmMonCacheValid = true;
    g_dwmMonCachedEpoch = epoch;
    g_dwmMonCachedHwnd = hwnd;
    g_dwmMonLastCheckQpc = nowQpc;
    g_dwmMonCachedDwmHz = dwmHz;

    bool ok = true;
    if (hwnd) {
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        if (mon) {
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(mon, &mi)) {
                if ((mi.dwFlags & MONITORINFOF_PRIMARY) == 0) {
                    DEVMODEW dm{};
                    dm.dmSize = sizeof(dm);
                    if (EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
                        dm.dmDisplayFrequency > 1) {
                        const double monHz = static_cast<double>(dm.dmDisplayFrequency);
                        if (std::fabs(monHz - dwmHz) > 1.0) {
                            ok = false;
                            if (!g_latentMixedHzLogged && g_logFn) {
                                g_latentMixedHzLogged = true;
                                g_logFn("frame_pacer: latent_vsync disabled on non-primary monitor (monitor=%.1fHz vs DWM=%.1fHz); falling back to normal pacing",
                                        monHz, dwmHz);
                            }
                        }
                    } else {
                        ok = false;
                    }
                }
            }
        }
    }

    g_dwmMonCachedOk = ok;
    return ok;
}

// Returns true if woken early by a focus gain while allowMsgWake is enabled.
bool sleepUntilDeadline(int64_t deadline, bool allowMsgWake = false) {
    int64_t now = qpcNow();
    if (now >= deadline) return false;

    const bool focusedAtStart = isAppFocused();
    const double spinMarginSec = std::clamp(g_emaOversleepSec, 0.0005, 0.0025);
    const int64_t spinMarginTicks = focusedAtStart
        ? static_cast<int64_t>(spinMarginSec * static_cast<double>(g_qpcFreq))
        : 0;

    if (allowMsgWake) {
        // Unfocused pacing: wake only on QS_SENDMESSAGE (focus/activation messages such as
        // WM_MOUSEACTIVATE / WM_ACTIVATEAPP / WM_SETFOCUS) in a bounded loop so WM_MOUSEMOVE,
        // WM_TIMER, or stale QS_PAINT can never defeat fps_cap_unfocused or busy-spin.
        int sendWakes = 0;
        while (true) {
            now = qpcNow();
            if (now >= deadline) return false;
            const double waitSec = static_cast<double>(deadline - now) / static_cast<double>(g_qpcFreq);
            const bool useMsgWait = (sendWakes < 4);
            bool earlySendMsg = false;

            if (g_waitTimer) {
                LARGE_INTEGER due{};
                due.QuadPart = -static_cast<LONGLONG>(waitSec * 10000000.0);
                if (due.QuadPart >= 0 || !SetWaitableTimer(g_waitTimer, &due, 0, nullptr, nullptr, FALSE)) {
                    return false;
                }
                const DWORD timeoutMs = static_cast<DWORD>(waitSec * 1000.0) + 50u;
                const DWORD waitRc = useMsgWait
                    ? MsgWaitForMultipleObjects(1, &g_waitTimer, FALSE, timeoutMs, QS_SENDMESSAGE)
                    : WaitForSingleObject(g_waitTimer, timeoutMs);
                g_timerWaits.fetch_add(1, std::memory_order_relaxed);
                earlySendMsg = (useMsgWait && waitRc == WAIT_OBJECT_0 + 1);
            } else {
                DWORD ms = static_cast<DWORD>(waitSec * 1000.0);
                if (ms < 1) return false;
                if (useMsgWait) {
                    const DWORD waitRc = MsgWaitForMultipleObjects(0, nullptr, FALSE, ms, QS_SENDMESSAGE);
                    g_timerWaits.fetch_add(1, std::memory_order_relaxed);
                    earlySendMsg = (waitRc == WAIT_OBJECT_0);
                } else {
                    Sleep(ms);
                    g_timerWaits.fetch_add(1, std::memory_order_relaxed);
                }
            }

            if (!earlySendMsg) {
                return false;
            }
            ++sendWakes;
            // Non-destructively dispatch sent messages without touching posted messages or WM_QUIT.
            MSG msg{};
            PeekMessageA(&msg, nullptr, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE);
            HWND hwnd = getGameHwnd();
            if (isAppFocused() || (hwnd && GetForegroundWindow() == hwnd)) {
                return true;
            }
        }
    }

    int64_t remaining = deadline - now;
    if (remaining > spinMarginTicks) {
        const int64_t targetWakeQpc = deadline - spinMarginTicks;
        const double waitSec = static_cast<double>(remaining - spinMarginTicks) / static_cast<double>(g_qpcFreq);
        bool waited = false;
        if (g_waitTimer) {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(waitSec * 10000000.0); // 100ns units, relative
            if (due.QuadPart < 0 && SetWaitableTimer(g_waitTimer, &due, 0, nullptr, nullptr, FALSE)) {
                const DWORD timeoutMs = static_cast<DWORD>(waitSec * 1000.0) + 50u;
                WaitForSingleObject(g_waitTimer, timeoutMs);
                g_timerWaits.fetch_add(1, std::memory_order_relaxed);
                waited = true;
            }
        } else {
            DWORD ms = static_cast<DWORD>(waitSec * 1000.0);
            if (ms >= 1) {
                Sleep(ms);
                g_timerWaits.fetch_add(1, std::memory_order_relaxed);
                waited = true;
            }
        }
        now = qpcNow();
        // Never pollute g_emaOversleepSec with unfocused 15.6ms timer-granularity sleeps
        if (waited && focusedAtStart && isAppFocused()) {
            const double oversleepSec = static_cast<double>(now - targetWakeQpc) / static_cast<double>(g_qpcFreq);
            if (oversleepSec > 0.0) {
                const double sample = std::clamp(oversleepSec + 0.00025, 0.0005, 0.0025);
                g_emaOversleepSec = g_emaOversleepSec * 0.90 + sample * 0.10;
            } else {
                g_emaOversleepSec = std::max(g_hiResTimer ? 0.0005 : 0.0012, g_emaOversleepSec * 0.995);
            }
        }
    }

    if (!focusedAtStart || !isAppFocused()) {
        return false;
    }

    // Short precision QPC spin for final sub-millisecond alignment (focused only)
    while (now < deadline) {
        _mm_pause();
        now = qpcNow();
    }
    return false;
}

void paceToTargetSec(double targetSec) {
    int64_t now = qpcNow();
    if (g_resetFrameAnchor.exchange(false, std::memory_order_acq_rel)) {
        g_lastFrameQpc = 0;
    }
    const bool validTarget = (targetSec > 0.0 && targetSec <= 1.0);
    const bool focused = isAppFocused();

    // Mode 2 (opt-in): Latent VSync — align wake deadline to DWM VBlank minus measured work time
    if (g_cfg.pacerMode == 2 && focused && !isInMainMenu()) {
        ensureDwmTimingLoaded();
        if (!g_dwmFailed && g_fnDwmGetTiming) {
            LocalDwmTimingInfo ti{};
            ti.cbSize = sizeof(ti);
            if (SUCCEEDED(g_fnDwmGetTiming(nullptr, &ti)) && ti.qpcRefreshPeriod > 0 &&
                isGameMonitorPrimaryRefresh(getGameHwnd(), ti.rateRefresh.uiNumerator,
                                            ti.rateRefresh.uiDenominator, now)) {
                const int64_t period = static_cast<int64_t>(ti.qpcRefreshPeriod);
                const int64_t workTicks = static_cast<int64_t>(
                    std::clamp(g_emaWorkSec, 0.001, 0.050) * static_cast<double>(g_qpcFreq));
                const int64_t marginTicks = static_cast<int64_t>(0.001 * static_cast<double>(g_qpcFreq));
                const int64_t leadTicks = std::min(workTicks + marginTicks, period * 2);

                int64_t vblank = static_cast<int64_t>(ti.qpcVBlank);
                if (vblank <= now) {
                    const int64_t behind = now - vblank;
                    const int64_t steps = (behind / period) + 1;
                    vblank += steps * period;
                }
                int64_t deadline = vblank - leadTicks;
                while (deadline <= now - (period / 4)) {
                    vblank += period;
                    deadline = vblank - leadTicks;
                }
                if (deadline > now && (deadline - now) <= period * 2) {
                    sleepUntilDeadline(deadline, false);
                    now = qpcNow();
                    g_lastFrameQpc = now;
                    g_frameWorkStartQpc = now;
                    g_latentVsyncFrames.fetch_add(1, std::memory_order_relaxed);
                    g_pacedFrames.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
        }
    }

    // Mode 1 (opt-in): Reflex-style GPU anti-bloat when uncapped & GPU-bound on default queue (2)
    if (!validTarget && g_cfg.pacerMode == 1 && g_cfg.renderAheadLimit == 0 &&
        focused && g_emaFenceWaitSec > 0.0005) {
        const double delaySec = std::clamp(g_emaFenceWaitSec - 0.0005, 0.0, 0.012);
        const int64_t delayTicks = static_cast<int64_t>(delaySec * static_cast<double>(g_qpcFreq));
        if (delayTicks > 0) {
            sleepUntilDeadline(now + delayTicks, false);
            now = qpcNow();
            g_reflexSleeps.fetch_add(1, std::memory_order_relaxed);
            g_pacedFrames.fetch_add(1, std::memory_order_relaxed);
        }
        g_lastFrameQpc = now;
        g_frameWorkStartQpc = now;
        return;
    }

    if (!validTarget) {
        g_lastFrameQpc = now;
        g_frameWorkStartQpc = now;
        return;
    }

    if (g_lastFrameQpc == 0) {
        g_lastFrameQpc = now;
        g_frameWorkStartQpc = now;
        return;
    }

    const int64_t targetTicks = static_cast<int64_t>(targetSec * static_cast<double>(g_qpcFreq));
    int64_t deadline = g_lastFrameQpc + targetTicks;

    // If already past the deadline (e.g. heavy frame), resync to now
    if (now >= deadline) {
        g_lastFrameQpc = now;
        g_frameWorkStartQpc = now;
        return;
    }

    const bool allowMsgWake = !focused;
    const bool msgWoke = sleepUntilDeadline(deadline, allowMsgWake);
    now = qpcNow();
    if (msgWoke) {
        // Woke early on queued Win32 message while unfocused; don't push anchor into the future
        g_frameWorkStartQpc = now;
        return;
    }

    // Advance target anchor cleanly, clamping drift if overslept > half frame
    g_lastFrameQpc = (now - deadline > targetTicks / 2) ? now : deadline;
    g_frameWorkStartQpc = now;
    g_pacedFrames.fetch_add(1, std::memory_order_relaxed);
}

// Replaces call at 0x0040CB5E (Demo::getFrameTime)
double __fastcall hookDemoGetFrameTime(void* demoPtr, void* /*edx*/, double engineFrameTime) {
    double targetSec = g_origDemoGetFrameTime ? g_origDemoGetFrameTime(demoPtr, engineFrameTime) : engineFrameTime;

    // Respect retail Demo::shouldLockFps() (0x00444E70): returns 0 during timedemo playback /
    // uncapped fast-forward so we never inject unintended frame caps when retail does not lock FPS.
    const bool engineShouldLock = g_origDemoShouldLockFps ? (g_origDemoShouldLockFps(demoPtr) != 0) : true;
    if (!engineShouldLock) {
        g_lastFrameQpc = 0;
        g_frameWorkStartQpc = qpcNow();
        return targetSec;
    }

    double effectiveSec = targetSec;
    if (!isAppFocused() && g_cfg.fpsCapUnfocused > 0) {
        effectiveSec = 1.0 / static_cast<double>(g_cfg.fpsCapUnfocused);
    } else if (isInMainMenu() && g_cfg.fpsCapMenu > 0) {
        effectiveSec = 1.0 / static_cast<double>(g_cfg.fpsCapMenu);
    } else if (g_cfg.fpsCapGame > 0) {
        effectiveSec = 1.0 / static_cast<double>(g_cfg.fpsCapGame);
    }

    paceToTargetSec(effectiveSec);
    return targetSec;
}

// Replaces call at 0x0040CB88 (Demo::shouldLockFps) so mainLoop never enters its 100% CPU busy-wait loop
uint8_t __fastcall hookSuppressBusySpin(void* /*demoPtr*/, void* /*edx*/) {
    return 0;
}

// RendDX9.dll queryWaitDone (0x100040C0): flushes once, spins briefly for ~50us, then yields
// via SwitchToThread() while focused up to ~8ms (avoiding +1ms Sleep(1) quantization cliffs on
// high-FPS GPU-bound scenes) before falling back to sub-ms hi-res timer waits / Sleep(1), with
// a 2s TDR safety escape.
void __fastcall hookQueryWaitDone(void* query, void* /*edx*/) {
    if (g_cfg.renderAheadLimit > 0 && g_rendBase && g_fnSetRenderAhead) {
        void* renderer = *reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_Renderer);
        if (renderer && renderer != g_enforcedRenderer) {
            uint32_t limit = static_cast<uint32_t>(std::clamp(g_cfg.renderAheadLimit, 1, 5));
            g_fnSetRenderAhead(renderer, limit);
            g_enforcedRenderer = renderer;
            if (g_logFn) {
                g_logFn("render_ahead_limit: applied %u to Renderer=%p", limit, renderer);
            }
        }
    }

    if (!query) return;
    auto* q = static_cast<uint8_t*>(query);
    if (q[0x19] == 0) return; // !issued

    void* d3dQuery = *reinterpret_cast<void**>(q + 0x08);
    if (d3dQuery) {
        auto** vt = *reinterpret_cast<void***>(d3dQuery);
        using FnGetData = HRESULT(STDMETHODCALLTYPE*)(void*, void*, DWORD, DWORD);
        auto fnGetData = reinterpret_cast<FnGetData>(vt[0x1C / 4]);

        const int64_t waitStartQpc = qpcNow();
        const bool focused = isAppFocused();
        const int64_t spinBudgetTicks = g_qpcFreq / 20000;        // ~50 us
        // Keep high-FPS GPU-bound waits in SwitchToThread() so we never hit a +1ms Sleep(1)
        // quantization cliff mid-frame; only sleep on prolonged (>8ms focused / >1.5ms unfocused)
        // GPU stalls (VSync, heavy sub-100 FPS scenes, loading, or unfocused throttling).
        const int64_t sleepAfterTicks = focused
            ? ((g_qpcFreq * 8) / 1000)                            // ~8.0 ms while focused
            : ((g_qpcFreq * 3) / 2000);                           // ~1.5 ms while unfocused
        const int64_t maxWaitTicks = g_qpcFreq * 2;               // 2.0 s TDR safety escape

        uint32_t spins = 0;
        uint32_t localYields = 0;
        uint32_t localSleeps = 0;
        for (;;) {
            const DWORD flags = (spins == 0 || (spins & 1023u) == 0) ? kD3dGetDataFlush : 0u;
            const HRESULT hr = fnGetData(d3dQuery, nullptr, 0, flags);
            if (hr != S_FALSE) break;

            const int64_t elapsed = qpcNow() - waitStartQpc;
            if (elapsed >= maxWaitTicks) {
                if (!g_fenceTimeoutLogged && g_logFn) {
                    g_fenceTimeoutLogged = true;
                    g_logFn("queryWaitDone: safety timeout (2.0s) reached waiting on D3D query");
                }
                break;
            }
            if (elapsed < spinBudgetTicks) {
                _mm_pause();
            } else if (elapsed < sleepAfterTicks) {
                SwitchToThread();
                ++localYields;
            } else {
                if (focused && g_hiResTimer && g_waitTimer) {
                    LARGE_INTEGER due{};
                    due.QuadPart = -5000LL; // 500 us relative (100ns units)
                    if (SetWaitableTimer(g_waitTimer, &due, 0, nullptr, nullptr, FALSE)) {
                        WaitForSingleObject(g_waitTimer, 5);
                    } else {
                        Sleep(1);
                    }
                } else {
                    Sleep(1);
                }
                ++localSleeps;
            }
            ++spins;
        }

        if (localYields) g_fenceYields.fetch_add(localYields, std::memory_order_relaxed);
        if (localSleeps) g_fenceSleeps.fetch_add(localSleeps, std::memory_order_relaxed);

        const int64_t waitEndQpc = qpcNow();
        g_lastFenceDoneQpc = waitEndQpc;
        const double waitSec = static_cast<double>(waitEndQpc - waitStartQpc) / static_cast<double>(g_qpcFreq);
        if (waitSec >= 0.0 && waitSec < 0.5) {
            g_emaFenceWaitSec = g_emaFenceWaitSec * 0.85 + waitSec * 0.15;
        }
        if (g_frameWorkStartQpc > 0 && waitEndQpc > g_frameWorkStartQpc) {
            const double workSec = static_cast<double>(waitEndQpc - g_frameWorkStartQpc) / static_cast<double>(g_qpcFreq);
            if (workSec > 0.0 && workSec < 0.1) {
                g_emaWorkSec = g_emaWorkSec * 0.85 + workSec * 0.15;
            }
        }
        g_fenceWaits.fetch_add(1, std::memory_order_relaxed);
    }
    q[0x19] = 0;
}

void __fastcall hookQolSnapshotObject(void* thisPtr, void* /*edx*/, void* object);
void __fastcall hookQolInterpolateObject(void* thisPtr, void* /*edx*/, void* object, float fraction);

inline void* getRootParentFi(void* obj) {
    if (!obj) return nullptr;
    void* cur = obj;
    for (int depth = 0; depth < 32; ++depth) {
        void* parent = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(cur) + 0x28);
        if (!parent) return cur;
        cur = parent;
    }
    return cur;
}

// Walks PlayerManager::m_players (+0x10 head, +0x14 size) and invokes fn(root) for every unique
// remote occupied stationary root (OFIsRootParent | OFIsVisible, !OFIsDisabled, !OFHasMobilePhysics).
// Retail BF2FrameInterpolator's ObjectFlagPredicator(0x0100000A) skips all 134/135 PR fixed weapons
// because their root PCOs set hasMobilePhysics 0; this strictly disjoint pass covers them.
template <typename Fn>
void forEachRemoteStationaryVehicleRoot(Fn&& fn) {
    if (!g_playerMgrPtr) return;
    void* pm = *g_playerMgrPtr;
    if (!pm) return;

    using FnGetPtr = void*(__thiscall*)(void*);
    auto** pmVt = *reinterpret_cast<void***>(pm);
    void* localPlayer = reinterpret_cast<FnGetPtr>(pmVt[0x30 / 4])(pm);
    void* localVeh = nullptr;
    if (localPlayer) {
        auto** lpVt = *reinterpret_cast<void***>(localPlayer);
        localVeh = reinterpret_cast<FnGetPtr>(lpVt[0x44 / 4])(localPlayer);
    }
    void* localVehicleRoot = getRootParentFi(localVeh);

    struct PlayerListNode {
        PlayerListNode* next;
        PlayerListNode* prev;
        void* player;
    };
    const auto* pmBytes = static_cast<const uint8_t*>(pm);
    const PlayerListNode* head = *reinterpret_cast<PlayerListNode* const*>(
        pmBytes + proffsets::exe::kPlayerMgr_PlayersHeadOff);
    const uint32_t listSize = *reinterpret_cast<const uint32_t*>(
        pmBytes + proffsets::exe::kPlayerMgr_PlayersSizeOff);
    if (!head || listSize == 0u || listSize > 256u) return;

    void* seenRoots[32];
    uint32_t seenCount = 0u;
    uint32_t guard = 0u;
    for (const PlayerListNode* cur = head->next;
         cur && cur != head && guard < listSize;
         cur = cur->next, ++guard) {
        void* p = cur->player;
        if (!p || p == localPlayer) continue;
        auto** pVt = *reinterpret_cast<void***>(p);
        void* veh = reinterpret_cast<FnGetPtr>(pVt[0x44 / 4])(p);
        if (!veh) continue;
        void* root = getRootParentFi(veh);
        if (!root || root == localVehicleRoot) continue;
        const uint32_t rFlags = *reinterpret_cast<const uint32_t*>(
            static_cast<const uint8_t*>(root) + 0x04);
        if ((rFlags & 0x0100000Bu) != 0x01000002u) continue;
        bool dup = false;
        for (uint32_t s = 0u; s < seenCount; ++s) {
            if (seenRoots[s] == root) { dup = true; break; }
        }
        if (dup) continue;
        if (seenCount < 32u) seenRoots[seenCount++] = root;
        fn(root);
    }
}

// Standalone-pr_qol BF2FrameInterpolator::update (0x0045BBB0) wrapper: snapshots remote occupied
// stationary emplacements after retail update (pr_opti.dll handles this inside hookFrameInterpUpdate
// when both DLLs are active).
void __fastcall hookQolFrameInterpUpdate(void* thisPtr, void* /*edx*/, int ticks) {
    if (g_origFrameInterpUpdate) {
        g_origFrameInterpUpdate(thisPtr, ticks);
    }
    if (!thisPtr || *static_cast<const uint8_t*>(thisPtr) == 0 || !g_cfg.fixFrameInterpGuards) {
        return;
    }
    forEachRemoteStationaryVehicleRoot([&](void* root) {
        hookQolSnapshotObject(thisPtr, nullptr, root);
    });
}

// BF2FrameInterpolator::interpolate (0x0045C190):
//   1. When fix_interp_time_precision = 1, subtracts double exactTime - prevTickTime before
//      float32 narrowing to prevent long-session quantization stutter.
//   2. When fix_frame_interp_guards = 1, also interpolates remote occupied stationary emplacements
//      (root PCO hasMobilePhysics 0) excluded by retail's 0x0100000A predicator; retail postRender()
//      automatically restores their pushed m_entries.
void __fastcall hookFrameInterpolate(void* thisPtr, void* /*edx*/, float exactF, float prevF) {
    bool called = false;
    if (g_cfg.fixInterpTimePrecision && g_exeBase) {
        void* sys = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_MainTimer);
        void* eng = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_BF2Engine);
        if (sys && eng) {
            void* tickCalc = *reinterpret_cast<void**>(static_cast<uint8_t*>(eng) + 0x9C);
            if (tickCalc) {
                static const void* s_lastValidTickCalc = nullptr;
                bool readable = (tickCalc == s_lastValidTickCalc);
                if (!readable) {
                    readable = isReadable(static_cast<uint8_t*>(tickCalc) + 0x10, sizeof(double));
                    if (readable) {
                        s_lastValidTickCalc = tickCalc;
                    }
                }
                if (readable) {
                    auto** sysVt = *reinterpret_cast<void***>(sys);
                    using FnGetExactTime = double(__thiscall*)(void*);
                    const double exactTime = reinterpret_cast<FnGetExactTime>(sysVt[0x14 / 4])(sys);
                    const double prevTickTime = *reinterpret_cast<const double*>(
                        static_cast<const uint8_t*>(tickCalc) + 0x10);
                    const double diff = exactTime - prevTickTime;
                    if (std::isfinite(diff) && std::fabs(diff) < 10.0) {
                        g_interpPrecisionFrames.fetch_add(1, std::memory_order_relaxed);
                        g_origFrameInterpolate(thisPtr, static_cast<float>(diff), 0.0f);
                        called = true;
                    }
                }
            }
        }
    }
    if (!called) {
        g_origFrameInterpolate(thisPtr, exactF, prevF);
    }

    if (g_cfg.fixFrameInterpGuards && thisPtr && *static_cast<const uint8_t*>(thisPtr) != 0) {
        const float fraction = *reinterpret_cast<const float*>(
            static_cast<const uint8_t*>(thisPtr) + 0x08);
        if (std::isfinite(fraction)) {
            uint64_t count = 0;
            forEachRemoteStationaryVehicleRoot([&](void* root) {
                hookQolInterpolateObject(thisPtr, nullptr, root, fraction);
                ++count;
            });
            if (count > 0) {
                g_interpStationaryPcos.fetch_add(count, std::memory_order_relaxed);
            }
        }
    }

    if (g_cfg.recoilSnapSmoothMs > 0 && thisPtr && *static_cast<const uint8_t*>(thisPtr) != 0 &&
        g_fnFiPushEntry) {
        applyRecoilSnapSmoothing(thisPtr, reinterpret_cast<void*>(g_fnFiPushEntry));
    }

    if (g_cfg.posSnapSmoothMs > 0 && thisPtr && *static_cast<const uint8_t*>(thisPtr) != 0 &&
        g_fnFiPushEntry) {
        applyPosSnapSmoothing(thisPtr, reinterpret_cast<void*>(g_fnFiPushEntry));
    }
}

struct FiMat4 {
    float m[16];
};

struct FiQuat {
    float x, y, z, w;
};

struct FiEntry {
    void* object;
    FiMat4 transform;
};
static_assert(sizeof(FiEntry) == 68, "BF2FrameInterpolator::Entry must be 68 bytes");

// BF2FrameInterpolator::snapshotObject (0x0045B1F0): retail only snapshots parented
// CID_RotationalBundleTemplate, omitting CID_SoldierTemplate even though interpolateObject blends
// parented soldiers against m_interpolationTransformation (leaving stale world-space matrices on
// seated soldiers). Snapshot both parented rotational bundles and parented soldiers.
// Note: pr_opti.dll detours BF2FrameInterpolator::update (0x0045BBB0) without touching 0x0045B1F0
// and includes the same fix in snapshotObjectFast; this detour covers standalone pr_qol.dll runs.
void __fastcall hookQolSnapshotObject(void* thisPtr, void* /*edx*/, void* object) {
    using FnGetPtr = void*(__thiscall*)(void*);
    using FnGetU32 = uint32_t(__thiscall*)(void*);
    using FnQueryImpl = void*(__thiscall*)(void*, uint32_t);
    using FnGetMat = const FiMat4*(__thiscall*)(void*);

    const uint32_t cidCam = g_cidCamPtr ? *g_cidCamPtr : 0;
    const uint32_t cidFreeCam = g_cidFreeCamPtr ? *g_cidFreeCamPtr : 0;
    const uint32_t cidSoldier = g_cidSoldierPtr ? *g_cidSoldierPtr : 0;
    const uint32_t cidRotBundle = g_cidRotBundlePtr ? *g_cidRotBundlePtr : 0;

    for (void* cur = object; cur != nullptr; ) {
        auto* ob = static_cast<uint8_t*>(cur);
        void** oVt = *reinterpret_cast<void***>(cur);
        void* child = reinterpret_cast<FnGetPtr>(oVt[0xEC / 4])(cur);
        void* sibling = *reinterpret_cast<void* const*>(ob + 0x2C);
        void* geom = *reinterpret_cast<void* const*>(ob + 0x38);
        void* tmpl = *reinterpret_cast<void* const*>(ob + 0x14);

        uint32_t classId = 0;
        bool haveClassId = false;
        auto getClassId = [&]() -> uint32_t {
            if (!haveClassId && tmpl) {
                void** tVt = *reinterpret_cast<void***>(tmpl);
                classId = reinterpret_cast<FnGetU32>(tVt[0x10 / 4])(tmpl);
                haveClassId = true;
            }
            return classId;
        };

        if (!child && !sibling && !geom) {
            const uint32_t cid = getClassId();
            if (cid != cidCam && cid != cidFreeCam) {
                return; // matches retail early return
            }
        }

        auto ensureInterp = [&]() -> FiMat4* {
            auto* dst = *reinterpret_cast<FiMat4**>(ob + 0x08);
            if (!dst && g_fnExeOpNew) {
                dst = static_cast<FiMat4*>(g_fnExeOpNew(sizeof(FiMat4)));
                if (dst) {
                    std::memset(dst, 0, sizeof(FiMat4));
                    dst->m[0] = dst->m[5] = dst->m[10] = dst->m[15] = 1.0f;
                }
                *reinterpret_cast<FiMat4**>(ob + 0x08) = dst;
            }
            return dst;
        };

        void* parent = *reinterpret_cast<void* const*>(ob + 0x28);
        if (parent) {
            if (tmpl) {
                const bool isSoldier = (cidSoldier != 0 && getClassId() == cidSoldier);
                bool eligible = isSoldier;
                if (!eligible && cidRotBundle != 0) {
                    void** tVt = *reinterpret_cast<void***>(tmpl);
                    eligible = (reinterpret_cast<FnQueryImpl>(tVt[0x4C / 4])(tmpl, cidRotBundle) != nullptr);
                }
                if (eligible) {
                    if (FiMat4* dst = ensureInterp()) {
                        const FiMat4* rel = reinterpret_cast<FnGetMat>(oVt[0xE4 / 4])(cur);
                        *dst = *rel;
                        if (isSoldier) {
                            g_interpParentSoldierSnaps.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            }
        } else {
            if (FiMat4* dst = ensureInterp()) {
                const FiMat4* absMat = reinterpret_cast<FnGetMat>(oVt[0x80 / 4])(cur);
                *dst = *absMat;
            }
        }

        if (child) {
            hookQolSnapshotObject(thisPtr, nullptr, child);
        }
        cur = sibling;
    }
}

// BF2FrameInterpolator::interpolateObject (0x0045BFC0): replaces retail's Y-only |dY| < 4.0m
// teleport guard with a tick-scaled 3D distance guard (25m * clamp(m_ticks, 1, 4)) so fast diving
// or climbing jets/projectiles stay smooth at full refresh rate while horizontal teleports snap
// cleanly instead of streaking across the map.
// Note: pr_opti.dll patches the 4 call sites without touching 0x0045BFC0 and uses the same 3D
// guard; this detour covers standalone pr_qol.dll runs.
void __fastcall hookQolInterpolateObject(void* thisPtr, void* /*edx*/, void* object, float fraction) {
    using FnGetPtr = void*(__thiscall*)(void*);
    using FnGetU32 = uint32_t(__thiscall*)(void*);
    using FnQueryImpl = void*(__thiscall*)(void*, uint32_t);
    using FnGetMat = const FiMat4*(__thiscall*)(void*);
    using FnSetMat = void(__thiscall*)(void*, const FiMat4*);

    if (!thisPtr || !g_fnFiPushEntry || !g_fnFiQuatFromMat || !g_fnFiQuatSlerp || !g_fnFiQuatToMat) {
        if (g_origInterpObj) g_origInterpObj(thisPtr, object, fraction);
        return;
    }

    auto* selfBytes = static_cast<uint8_t*>(thisPtr);
    const int32_t rawTicks = *reinterpret_cast<const int32_t*>(selfBytes + 0x04);
    const int32_t clampedTicks = (rawTicks > 1) ? (rawTicks < 4 ? rawTicks : 4) : 1;
    const float maxDist = 25.0f * static_cast<float>(clampedTicks);
    const float maxDistSq = maxDist * maxDist;

    const uint32_t cidCam = g_cidCamPtr ? *g_cidCamPtr : 0;
    const uint32_t cidFreeCam = g_cidFreeCamPtr ? *g_cidFreeCamPtr : 0;
    const uint32_t cidSoldier = g_cidSoldierPtr ? *g_cidSoldierPtr : 0;
    const uint32_t cidRotBundle = g_cidRotBundlePtr ? *g_cidRotBundlePtr : 0;

    for (void* cur = object; cur != nullptr; ) {
        auto* ob = static_cast<uint8_t*>(cur);
        void** oVt = *reinterpret_cast<void***>(cur);
        void* child = reinterpret_cast<FnGetPtr>(oVt[0xEC / 4])(cur);
        void* sibling = *reinterpret_cast<void* const*>(ob + 0x2C);
        void* geom = *reinterpret_cast<void* const*>(ob + 0x38);
        void* tmpl = *reinterpret_cast<void* const*>(ob + 0x14);

        uint32_t classId = 0;
        if (tmpl) {
            void** tVt = *reinterpret_cast<void***>(tmpl);
            classId = reinterpret_cast<FnGetU32>(tVt[0x10 / 4])(tmpl);
        }

        if (!child && !sibling && !geom && classId != cidCam && classId != cidFreeCam) {
            return;
        }

        void* parent = *reinterpret_cast<void* const*>(ob + 0x28);
        const FiMat4* curMat = nullptr;
        bool eligible = true;
        if (parent) {
            curMat = reinterpret_cast<FnGetMat>(oVt[0xE4 / 4])(cur);
            if (cidSoldier == 0 || classId != cidSoldier) {
                eligible = false;
                if (tmpl && cidRotBundle != 0) {
                    void** tVt = *reinterpret_cast<void***>(tmpl);
                    eligible = (reinterpret_cast<FnQueryImpl>(tVt[0x4C / 4])(tmpl, cidRotBundle) != nullptr);
                }
            }
        } else {
            curMat = reinterpret_cast<FnGetMat>(oVt[0x80 / 4])(cur);
        }

        if (eligible && curMat) {
            const FiMat4* prevMat = *reinterpret_cast<const FiMat4* const*>(ob + 0x08);
            if (prevMat) {
                const float dx = curMat->m[12] - prevMat->m[12];
                const float dy = curMat->m[13] - prevMat->m[13];
                const float dz = curMat->m[14] - prevMat->m[14];
                const float distSq = dx * dx + dy * dy + dz * dz;
                const bool pass3d = std::isfinite(distSq) && distSq < maxDistSq;
                const bool passOldY = std::fabs(dy) < 4.0f;
                if (!pass3d) {
                    if (passOldY) {
                        g_interpTeleportsBlocked.fetch_add(1, std::memory_order_relaxed);
                    }
                } else {
                    if (!passOldY) {
                        g_interpFastVertKept.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (std::memcmp(prevMat, curMat, sizeof(FiMat4)) != 0) {
                        FiEntry entry{cur, *curMat};
                        g_fnFiPushEntry(selfBytes + 0x1C, &entry);

                        FiMat4 out;
                        const float* pm = prevMat->m;
                        const float* cm = curMat->m;
                        const bool rotSame =
                            (pm[0] == cm[0] && pm[1] == cm[1] && pm[2]  == cm[2] &&
                             pm[4] == cm[4] && pm[5] == cm[5] && pm[6]  == cm[6] &&
                             pm[8] == cm[8] && pm[9] == cm[9] && pm[10] == cm[10]);

                        if (rotSame) {
                            out = *curMat;
                            out.m[12] = pm[12] + (cm[12] - pm[12]) * fraction;
                            out.m[13] = pm[13] + (cm[13] - pm[13]) * fraction;
                            out.m[14] = pm[14] + (cm[14] - pm[14]) * fraction;
                        } else {
                            std::memset(out.m, 0, sizeof(out.m));
                            out.m[0] = out.m[5] = out.m[10] = out.m[15] = 1.0f;
                            FiQuat from{0.0f, 0.0f, 0.0f, 1.0f};
                            FiQuat to{0.0f, 0.0f, 0.0f, 1.0f};
                            FiQuat blended{0.0f, 0.0f, 0.0f, 1.0f};
                            g_fnFiQuatFromMat(&from, pm);
                            g_fnFiQuatFromMat(&to, cm);
                            g_fnFiQuatSlerp(&blended, &from, &to, fraction);
                            g_fnFiQuatToMat(&blended, out.m);
                            out.m[12] = pm[12] + (cm[12] - pm[12]) * fraction;
                            out.m[13] = pm[13] + (cm[13] - pm[13]) * fraction;
                            out.m[14] = pm[14] + (cm[14] - pm[14]) * fraction;
                        }

                        if (parent) {
                            reinterpret_cast<FnSetMat>(oVt[0xE8 / 4])(cur, &out);
                        } else {
                            reinterpret_cast<FnSetMat>(oVt[0x88 / 4])(cur, &out);
                        }
                    }
                }
            }
        }

        if (child) {
            hookQolInterpolateObject(thisPtr, nullptr, child, fraction);
        }
        cur = sibling;
    }
}

} // namespace

void installFramePacer(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    g_exeBase = exeBase;
    g_rendBase = rendBase;
    g_cfg = cfg;
    g_logFn = logFn;

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    g_qpcFreq = (freq.QuadPart > 0) ? freq.QuadPart : 1000000;

    if (cfg.framePacer) {
        applyWin11PowerThrottlingOptOut(logFn);
        applyHybridPCoreHint(logFn);

        // Always keep 1ms timer resolution active while focused (even when hi-res waitable
        // timer succeeds) so auxiliary Sleep/select/driver waits stay crisp on Win10 2004+/Win11.
        g_timerMgmtActive.store(true, std::memory_order_release);
        registerFocusCallback(&onPacerFocusChanged);
        if (isAppFocused()) {
            setTimerPeriodActive(true);
        }
    }

    if (cfg.framePacer && exeBase) {
        // Try Win10 1803+ high-resolution waitable timer dynamically with minimal access mask
        using FnCreateWaitableTimerExW = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        if (k32) {
            auto pCreateEx = reinterpret_cast<FnCreateWaitableTimerExW>(
                reinterpret_cast<void*>(GetProcAddress(k32, "CreateWaitableTimerExW")));
            if (pCreateEx) {
                g_waitTimer = pCreateEx(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                        TIMER_MODIFY_STATE | SYNCHRONIZE);
                if (g_waitTimer) {
                    g_hiResTimer = true;
                }
            }
        }
        if (!g_waitTimer) {
            g_waitTimer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
        }
        g_emaOversleepSec = g_hiResTimer ? 0.0005 : 0.0015;

        // Verify 0x0040CB5E: E8 3D 83 03 00 (call 0x444EA0)
        // Verify 0x0040CB88: E8 E3 82 03 00 (call 0x444E70)
        static const uint8_t kExpectedCall1[5] = {0xE8, 0x3D, 0x83, 0x03, 0x00};
        static const uint8_t kExpectedCall2[5] = {0xE8, 0xE3, 0x82, 0x03, 0x00};

        void* site1 = reinterpret_cast<void*>(exeBase + 0x00CB5E);
        void* site2 = reinterpret_cast<void*>(exeBase + proffsets::exe::kPatch_MainLoop_SpinStart);

        if (verifyBytes(site1, kExpectedCall1, sizeof(kExpectedCall1)) &&
            verifyBytes(site2, kExpectedCall2, sizeof(kExpectedCall2))) {
            g_origDemoGetFrameTime = reinterpret_cast<FnDemoGetFrameTime>(exeBase + 0x044EA0);
            g_origDemoShouldLockFps = reinterpret_cast<FnDemoShouldLockFps>(exeBase + 0x044E70);
            patchCall(site1, reinterpret_cast<const void*>(&hookDemoGetFrameTime));
            patchCall(site2, reinterpret_cast<const void*>(&hookSuppressBusySpin));

            if (logFn) {
                logFn("frame_pacer: installed (mode=%d hires_timer=%d game=%d menu=%d unfocused=%d)",
                      cfg.pacerMode, g_hiResTimer ? 1 : 0, cfg.fpsCapGame, cfg.fpsCapMenu, cfg.fpsCapUnfocused);
            }
        } else {
            if (logFn) logFn("frame_pacer: call-site mismatch at %p / %p", site1, site2);
        }
    }

    if (rendBase && (cfg.renderAheadLimit > 0 || cfg.framePacer)) {
        g_fnSetRenderAhead = reinterpret_cast<FnSetRenderAhead>(
            rendBase + proffsets::renddx9::kFn_Renderer_SetRenderAhead);

        bool ctorPatched = false;
        bool liveApplied = false;
        if (cfg.renderAheadLimit > 0) {
            const uint32_t limit = static_cast<uint32_t>(std::clamp(cfg.renderAheadLimit, 1, 5));
            // Patch Renderer::Renderer() default m_renderAheadLimit immediate (0x1002DD4C)
            static const uint8_t kCtorExpected[10] = {
                0xC7, 0x86, 0xB8, 0x05, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00
            };
            uint8_t* ctorSite = reinterpret_cast<uint8_t*>(
                rendBase + proffsets::renddx9::kPatch_Renderer_RenderAheadDef);
            if (verifyBytes(ctorSite, kCtorExpected, sizeof(kCtorExpected))) {
                ctorPatched = writeBytes(ctorSite + 6, reinterpret_cast<const uint8_t*>(&limit), sizeof(limit));
            }
            // If Renderer is already constructed (normal during Direct3DCreate9), update it now
            void* renderer = *reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_Renderer);
            if (renderer) {
                g_fnSetRenderAhead(renderer, limit);
                g_enforcedRenderer = renderer;
                liveApplied = true;
            }
        }

        // Hook queryWaitDone (0x100040C0: 56 8B F1 80 7E 19 00) to avoid 100% CPU fence spin
        static const uint8_t kWaitExpected[7] = {0x56, 0x8B, 0xF1, 0x80, 0x7E, 0x19, 0x00};
        void* waitTarget = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_QueryWaitDone);
        void* waitTramp = installDetour(waitTarget, reinterpret_cast<const void*>(&hookQueryWaitDone),
                                        kWaitExpected, sizeof(kWaitExpected),
                                        reinterpret_cast<void**>(&g_origQueryWaitDone));
        if (logFn) {
            logFn("render_ahead_limit: limit=%d ctor_patch=%d live_applied=%d wait_hook=%d",
                  cfg.renderAheadLimit, ctorPatched ? 1 : 0, liveApplied ? 1 : 0, waitTramp ? 1 : 0);
        }
    }

    // Sync opt-in frame-interpolator guard toggle into pr_opti.dll if loaded, so pr_opti stays
    // 100% vanilla retail when pr_qol is absent or fix_frame_interp_guards = 0.
    bool optiBridgeSynced = false;
    if (HMODULE optMod = GetModuleHandleA("pr_opti.dll")) {
        using FnPrOptiSetGuards = void(WINAPI*)(int);
        auto fnSet = reinterpret_cast<FnPrOptiSetGuards>(
            reinterpret_cast<void*>(GetProcAddress(optMod, "PrOpti_SetFrameInterpGuards")));
        if (fnSet) {
            fnSet(cfg.fixFrameInterpGuards ? 1 : 0);
            optiBridgeSynced = true;
        }
    }

    if (exeBase && cfg.fixFrameInterpGuards) {
        // Assign helper pointers BEFORE activating detours (including hookFrameInterpolate below)
        g_fnExeOpNew      = reinterpret_cast<FnExeOpNew>(exeBase + proffsets::exe::kFn_Exe_OpNew);
        g_fnFiPushEntry   = reinterpret_cast<FnFiPushEntry>(exeBase + proffsets::exe::kFn_FrameInterp_PushEntry);
        g_fnFiQuatFromMat = reinterpret_cast<FnFiQuatFromMat>(exeBase + proffsets::exe::kFn_Quat_FromMat);
        g_fnFiQuatToMat   = reinterpret_cast<FnFiQuatToMat>(exeBase + proffsets::exe::kFn_Quat_ToMat);
        g_fnFiQuatSlerp   = reinterpret_cast<FnFiQuatSlerp>(exeBase + proffsets::exe::kFn_Quat_Slerp);
        g_playerMgrPtr    = reinterpret_cast<void**>(exeBase + proffsets::exe::kGlobal_PlayerManager);
        g_cidCamPtr       = reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_CameraTemplate);
        g_cidFreeCamPtr   = reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_FreeCamTemplate);
        g_cidSoldierPtr   = reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_SoldierTemplate);
        g_cidRotBundlePtr = reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_RotBundleTmpl);

        // BF2FrameInterpolator::snapshotObject (0x0045B1F0): 55 8B EC 56 8B 75 08
        static const uint8_t kSnapExpected[7] = {0x55, 0x8B, 0xEC, 0x56, 0x8B, 0x75, 0x08};
        void* snapTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_FrameInterp_SnapshotObj);
        void* snapTramp = installDetour(snapTarget, reinterpret_cast<const void*>(&hookQolSnapshotObject),
                                        kSnapExpected, sizeof(kSnapExpected),
                                        reinterpret_cast<void**>(&g_origSnapshotObj));

        // BF2FrameInterpolator::interpolateObject (0x0045BFC0): 55 8B EC 81 EC F8 00 00 00
        static const uint8_t kObjExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00};
        void* objTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_FrameInterp_InterpObj);
        void* objTramp = installDetour(objTarget, reinterpret_cast<const void*>(&hookQolInterpolateObject),
                                       kObjExpected, sizeof(kObjExpected),
                                       reinterpret_cast<void**>(&g_origInterpObj));

        // BF2FrameInterpolator::update (0x0045BBB0): 55 8B EC 81 EC 04 01 00 00
        // Only detour when pr_opti.dll hasn't already detoured it (standalone pr_qol or opt_sim_opt=0).
        static const uint8_t kUpdExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x04, 0x01, 0x00, 0x00};
        void* updTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_FrameInterpUpdate);
        void* updTramp = installDetour(updTarget, reinterpret_cast<const void*>(&hookQolFrameInterpUpdate),
                                       kUpdExpected, sizeof(kUpdExpected),
                                       reinterpret_cast<void**>(&g_origFrameInterpUpdate));

        if (logFn) {
            logFn("fix_frame_interp_guards: snapshotObject=%d(%p) interpolateObject=%d(%p) update=%d(%p) pr_opti_bridge=%d",
                  snapTramp ? 1 : 0, snapTarget, objTramp ? 1 : 0, objTarget,
                  updTramp ? 1 : 0, updTarget, optiBridgeSynced ? 1 : 0);
        }
    }

    if (exeBase && (cfg.fixInterpTimePrecision || cfg.fixFrameInterpGuards ||
                    cfg.recoilSnapSmoothMs > 0 || cfg.posSnapSmoothMs > 0)) {
        if (!g_fnFiPushEntry) {
            g_fnFiPushEntry = reinterpret_cast<FnFiPushEntry>(exeBase + proffsets::exe::kFn_FrameInterp_PushEntry);
        }
        // BF2FrameInterpolator::interpolate (0x0045C190): 55 8B EC 83 EC 70
        static const uint8_t kInterpExpected[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x70};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_FrameInterpApply);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookFrameInterpolate),
                                    kInterpExpected, sizeof(kInterpExpected),
                                    reinterpret_cast<void**>(&g_origFrameInterpolate));
        if (tramp) {
            if (logFn) {
                logFn("fix_interp_time_precision: installed at %p (time_prec=%d stationary_pcos=%d recoil_smooth=%dms pos_smooth=%dms)",
                      target, cfg.fixInterpTimePrecision ? 1 : 0, cfg.fixFrameInterpGuards ? 1 : 0,
                      cfg.recoilSnapSmoothMs, cfg.posSnapSmoothMs);
            }
        } else {
            if (logFn) logFn("fix_interp_time_precision: prologue mismatch at %p", target);
        }
    }
}

void shutdownFramePacer(bool underLoaderLock) {
    g_timerMgmtActive.store(false, std::memory_order_release);
    if (g_waitTimer) {
        CloseHandle(g_waitTimer);
        g_waitTimer = nullptr;
    }
    setTimerPeriodActive(false);
    g_fnDwmGetTiming = nullptr;
    if (!underLoaderLock && g_dwmMod) {
        FreeLibrary(g_dwmMod);
        g_dwmMod = nullptr;
    }
}

void logFramePacerStats(LogFn logFn) {
    if (!logFn) return;
    logFn("frame_pacer_stats: paced_frames=%llu timer_waits=%llu reflex_sleeps=%llu latent_vsync_frames=%llu fence_waits=%llu fence_yields=%llu fence_sleeps=%llu interp_precision_frames=%llu interp_parent_soldier_snaps=%llu interp_stationary_pcos=%llu interp_3d_teleports=%llu interp_fast_vert_kept=%llu",
          static_cast<unsigned long long>(g_pacedFrames.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_timerWaits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_reflexSleeps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_latentVsyncFrames.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fenceWaits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fenceYields.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fenceSleeps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_interpPrecisionFrames.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_interpParentSoldierSnaps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_interpStationaryPcos.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_interpTeleportsBlocked.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_interpFastVertKept.load(std::memory_order_relaxed)));
}

} // namespace prqol
