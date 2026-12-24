#include "frame_pacer.h"

#include <windows.h>
#include <mmsystem.h>
#include <emmintrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

#include "pr_offsets.h"
#include "window_hook.h"

namespace prqol {

namespace {

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

constexpr DWORD kD3dGetDataFlush = 1u;

uintptr_t g_exeBase = 0;
uintptr_t g_rendBase = 0;
QolConfig g_cfg{};
LogFn g_logFn = nullptr;
HANDLE g_waitTimer = nullptr;
bool g_hiResTimer = false;
bool g_timerPeriodSet = false;
int64_t g_qpcFreq = 1;
int64_t g_lastFrameQpc = 0;
bool g_renderAheadEnforcedOnce = false;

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

void paceToTargetSec(double targetSec) {
    if (targetSec <= 0.0 || targetSec > 1.0) {
        g_lastFrameQpc = qpcNow();
        return;
    }

    int64_t now = qpcNow();
    if (g_lastFrameQpc == 0) {
        g_lastFrameQpc = now;
        return;
    }

    const int64_t targetTicks = static_cast<int64_t>(targetSec * static_cast<double>(g_qpcFreq));
    int64_t deadline = g_lastFrameQpc + targetTicks;

    // If we are already past the deadline (e.g. heavy frame), resync to now
    if (now >= deadline) {
        g_lastFrameQpc = now;
        return;
    }

    // Coarse wait until ~0.5ms (hi-res timer) or ~1.5ms (Sleep fallback) before deadline
    const double spinMarginSec = g_hiResTimer ? 0.0005 : 0.0015;
    const int64_t spinMarginTicks = static_cast<int64_t>(spinMarginSec * static_cast<double>(g_qpcFreq));

    int64_t remaining = deadline - now;
    if (remaining > spinMarginTicks) {
        double waitSec = static_cast<double>(remaining - spinMarginTicks) / static_cast<double>(g_qpcFreq);
        if (g_waitTimer) {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(waitSec * 10000000.0); // 100ns units, relative
            if (due.QuadPart < 0 && SetWaitableTimer(g_waitTimer, &due, 0, nullptr, nullptr, FALSE)) {
                WaitForSingleObject(g_waitTimer, 100);
                g_timerWaits.fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            DWORD ms = static_cast<DWORD>(waitSec * 1000.0);
            if (ms >= 1) {
                Sleep(ms);
                g_timerWaits.fetch_add(1, std::memory_order_relaxed);
            }
        }
        now = qpcNow();
    }

    // Short precision QPC spin for final sub-millisecond alignment
    while (now < deadline) {
        _mm_pause();
        now = qpcNow();
    }

    // Advance target anchor cleanly, clamping drift if overslept > half frame
    g_lastFrameQpc = (now - deadline > targetTicks / 2) ? now : deadline;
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

// RendDX9.dll queryWaitDone (0x100040C0): replaces the 100% CPU busy-spin on D3DQUERYTYPE_EVENT
// with brief _mm_pause() followed by SwitchToThread(), and enforces configured renderAheadLimit once.
void __fastcall hookQueryWaitDone(void* query, void* /*edx*/) {
    if (!g_renderAheadEnforcedOnce && g_cfg.renderAheadLimit > 0 && g_rendBase && g_fnSetRenderAhead) {
        void* renderer = *reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_Renderer);
        if (renderer) {
            uint32_t limit = static_cast<uint32_t>(std::clamp(g_cfg.renderAheadLimit, 1, 5));
            g_fnSetRenderAhead(renderer, limit);
            g_renderAheadEnforcedOnce = true;
            if (g_logFn) {
                g_logFn("render_ahead_limit: applied %u to Renderer=%p on first frame", limit, renderer);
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

        uint32_t spins = 0;
        while (fnGetData(d3dQuery, nullptr, 0, kD3dGetDataFlush) == S_FALSE) {
            if (spins < 32) {
                _mm_pause();
            } else {
                SwitchToThread();
                g_fenceYields.fetch_add(1, std::memory_order_relaxed);
            }
            ++spins;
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
            if (tickCalc && isReadable(static_cast<uint8_t*>(tickCalc) + 0x10, sizeof(double))) {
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
    g_origFrameInterpolate(thisPtr, exactF, prevF);
}

} // namespace

void installFramePacer(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    g_exeBase = exeBase;
    g_rendBase = rendBase;
    g_cfg = cfg;
    g_logFn = logFn;

    if (cfg.framePacer && exeBase) {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        g_qpcFreq = (freq.QuadPart > 0) ? freq.QuadPart : 1000000;

        // Try Win10 1803+ high-resolution waitable timer dynamically
        using FnCreateWaitableTimerExW = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        if (k32) {
            auto pCreateEx = reinterpret_cast<FnCreateWaitableTimerExW>(
                reinterpret_cast<void*>(GetProcAddress(k32, "CreateWaitableTimerExW")));
            if (pCreateEx) {
                g_waitTimer = pCreateEx(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
                if (g_waitTimer) {
                    g_hiResTimer = true;
                }
            }
        }
        if (!g_waitTimer) {
            g_waitTimer = CreateWaitableTimerW(nullptr, TRUE, nullptr);
            if (timeBeginPeriod(1) == TIMERR_NOERROR) {
                g_timerPeriodSet = true;
            }
        }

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
                logFn("frame_pacer: installed (hires_timer=%d game=%d menu=%d unfocused=%d)",
                      g_hiResTimer ? 1 : 0, cfg.fpsCapGame, cfg.fpsCapMenu, cfg.fpsCapUnfocused);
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
                liveApplied = true;
            }
        }

        // Hook queryWaitDone (0x100040C0: 56 8B F1 80 7E 19 00) to avoid 100% CPU fence spin
        static const uint8_t kWaitExpected[7] = {0x56, 0x8B, 0xF1, 0x80, 0x7E, 0x19, 0x00};
        void* waitTarget = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_QueryWaitDone);
        void* waitTramp = installDetour(waitTarget, reinterpret_cast<const void*>(&hookQueryWaitDone),
                                        kWaitExpected, sizeof(kWaitExpected));
        if (waitTramp) {
            g_origQueryWaitDone = reinterpret_cast<FnQueryWaitDone>(waitTramp);
        }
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
                                    kInterpExpected, sizeof(kInterpExpected));
        if (tramp) {
            g_origFrameInterpolate = reinterpret_cast<FnFrameInterpolate>(tramp);
            if (logFn) logFn("fix_interp_time_precision: installed at %p", target);
        } else {
            if (logFn) logFn("fix_interp_time_precision: prologue mismatch at %p", target);
        }
    }
}

void shutdownFramePacer() {
    if (g_waitTimer) {
        CloseHandle(g_waitTimer);
        g_waitTimer = nullptr;
    }
    if (g_timerPeriodSet) {
        timeEndPeriod(1);
        g_timerPeriodSet = false;
    }
}

void logFramePacerStats(LogFn logFn) {
    if (!logFn) return;
    logFn("frame_pacer_stats: paced_frames=%llu timer_waits=%llu fence_waits=%llu fence_yields=%llu interp_precision_frames=%llu",
          static_cast<unsigned long long>(g_pacedFrames.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_timerWaits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fenceWaits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fenceYields.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_interpPrecisionFrames.load(std::memory_order_relaxed)));
}

} // namespace prqol
