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

using FnDemoGetFrameTime = double(__thiscall*)(void* demoPtr, double engineFrameTime);
using FnDemoShouldLockFps = uint8_t(__thiscall*)(void* demoPtr);
using FnFrameInterpolate = void(__thiscall*)(void* thisPtr, float exactTime, float prevTickTime);
using FnSetRenderAhead = void(__thiscall*)(void* renderer, uint32_t limit);
using FnQueryWaitDone = void(__thiscall*)(void* query);

FnDemoGetFrameTime g_origDemoGetFrameTime = nullptr;
FnDemoShouldLockFps g_origDemoShouldLockFps = nullptr;
FnFrameInterpolate g_origFrameInterpolate = nullptr;
FnSetRenderAhead g_fnSetRenderAhead = nullptr;
FnQueryWaitDone g_origQueryWaitDone = nullptr;

std::atomic<uint64_t> g_pacedFrames{0};
std::atomic<uint64_t> g_timerWaits{0};
std::atomic<uint64_t> g_fenceWaits{0};
std::atomic<uint64_t> g_fenceYields{0};
std::atomic<uint64_t> g_interpPrecisionFrames{0};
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

void sleepUntilDeadline(int64_t deadline) {
    int64_t now = qpcNow();
    if (now >= deadline) return;

    const double spinMarginSec = std::clamp(g_emaOversleepSec, 0.0005, 0.0025);
    const int64_t spinMarginTicks = static_cast<int64_t>(spinMarginSec * static_cast<double>(g_qpcFreq));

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
        if (waited) {
            const double oversleepSec = static_cast<double>(now - targetWakeQpc) / static_cast<double>(g_qpcFreq);
            if (oversleepSec > 0.0) {
                const double sample = std::clamp(oversleepSec + 0.00025, 0.0005, 0.0025);
                g_emaOversleepSec = g_emaOversleepSec * 0.90 + sample * 0.10;
            } else {
                g_emaOversleepSec = std::max(g_hiResTimer ? 0.0005 : 0.0012, g_emaOversleepSec * 0.995);
            }
        }
    }

    // Short precision QPC spin for final sub-millisecond alignment
    while (now < deadline) {
        _mm_pause();
        now = qpcNow();
    }
}

void paceToTargetSec(double targetSec) {
    int64_t now = qpcNow();
    const bool validTarget = (targetSec > 0.0 && targetSec <= 1.0);

    // Mode 2 (opt-in): Latent VSync — align wake deadline to DWM VBlank minus measured work time
    if (g_cfg.pacerMode == 2 && isAppFocused() && !isInMainMenu()) {
        ensureDwmTimingLoaded();
        if (!g_dwmFailed && g_fnDwmGetTiming) {
            LocalDwmTimingInfo ti{};
            ti.cbSize = sizeof(ti);
            if (SUCCEEDED(g_fnDwmGetTiming(nullptr, &ti)) && ti.qpcRefreshPeriod > 0) {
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
                    sleepUntilDeadline(deadline);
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
        isAppFocused() && g_emaFenceWaitSec > 0.0005) {
        const double delaySec = std::clamp(g_emaFenceWaitSec - 0.0005, 0.0, 0.012);
        const int64_t delayTicks = static_cast<int64_t>(delaySec * static_cast<double>(g_qpcFreq));
        if (delayTicks > 0) {
            sleepUntilDeadline(now + delayTicks);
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

    sleepUntilDeadline(deadline);
    now = qpcNow();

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
// progressively (SwitchToThread -> Sleep(1)) with a 2s safety escape, tracking GPU fence wait time.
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
        const int64_t spinBudgetTicks = g_qpcFreq / 20000;        // ~50 us
        const int64_t sleepAfterTicks = (g_qpcFreq * 3) / 2000;   // ~1.5 ms
        const int64_t maxWaitTicks = g_qpcFreq * 2;               // 2.0 s TDR safety escape

        uint32_t spins = 0;
        for (;;) {
            const DWORD flags = (spins == 0 || (spins & 63u) == 0) ? kD3dGetDataFlush : 0u;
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
                g_fenceYields.fetch_add(1, std::memory_order_relaxed);
            } else {
                Sleep(1);
                g_fenceYields.fetch_add(1, std::memory_order_relaxed);
            }
            ++spins;
        }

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

// BF2FrameInterpolator::interpolate (0x0045C190): retail mainLoop narrows double exactTime and
// double prevTickTime to float32 BEFORE subtracting, causing progressive quantization stutter
// after 2-5+ hours of play. Subtract in double and forward (float(diff), 0.0f).
void __fastcall hookFrameInterpolate(void* thisPtr, void* /*edx*/, float exactF, float prevF) {
    if (g_exeBase) {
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
                        return;
                    }
                }
            }
        }
    }
    g_origFrameInterpolate(thisPtr, exactF, prevF);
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

    if (exeBase && cfg.fixInterpTimePrecision) {
        // BF2FrameInterpolator::interpolate (0x0045C190): 55 8B EC 83 EC 70
        static const uint8_t kInterpExpected[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x70};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_FrameInterpApply);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookFrameInterpolate),
                                    kInterpExpected, sizeof(kInterpExpected),
                                    reinterpret_cast<void**>(&g_origFrameInterpolate));
        if (tramp) {
            if (logFn) logFn("fix_interp_time_precision: installed at %p", target);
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
    logFn("frame_pacer_stats: paced_frames=%llu timer_waits=%llu reflex_sleeps=%llu latent_vsync_frames=%llu fence_waits=%llu fence_yields=%llu interp_precision_frames=%llu",
          static_cast<unsigned long long>(g_pacedFrames.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_timerWaits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_reflexSleeps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_latentVsyncFrames.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fenceWaits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fenceYields.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_interpPrecisionFrames.load(std::memory_order_relaxed)));
}

} // namespace prqol
