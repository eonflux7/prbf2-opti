#include "frame_pacer.h"

#include <windows.h>
#include <mmsystem.h>
#include <emmintrin.h>

#include <atomic>
#include <cstdint>

#include "pr_offsets.h"
#include "window_hook.h"

namespace prqol {

namespace {

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

uintptr_t g_exeBase = 0;
QolConfig g_cfg{};
HANDLE g_waitTimer = nullptr;
bool g_hiResTimer = false;
bool g_timerPeriodSet = false;
int64_t g_qpcFreq = 1;
int64_t g_lastFrameQpc = 0;

using FnDemoGetFrameTime = double(__thiscall*)(void* demoPtr, double engineFrameTime);
FnDemoGetFrameTime g_origDemoGetFrameTime = nullptr;

std::atomic<uint64_t> g_pacedFrames{0};
std::atomic<uint64_t> g_timerWaits{0};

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

} // namespace

void installFramePacer(uintptr_t exeBase, const QolConfig& cfg, LogFn logFn) {
    g_exeBase = exeBase;
    g_cfg = cfg;
    if (!cfg.framePacer) return;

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

    if (!verifyBytes(site1, kExpectedCall1, sizeof(kExpectedCall1)) ||
        !verifyBytes(site2, kExpectedCall2, sizeof(kExpectedCall2))) {
        if (logFn) logFn("frame_pacer: call-site mismatch at %p / %p", site1, site2);
        return;
    }

    g_origDemoGetFrameTime = reinterpret_cast<FnDemoGetFrameTime>(exeBase + 0x044EA0);
    patchCall(site1, reinterpret_cast<const void*>(&hookDemoGetFrameTime));
    patchCall(site2, reinterpret_cast<const void*>(&hookSuppressBusySpin));

    if (logFn) {
        logFn("frame_pacer: installed (hires_timer=%d game=%d menu=%d unfocused=%d)",
              g_hiResTimer ? 1 : 0, cfg.fpsCapGame, cfg.fpsCapMenu, cfg.fpsCapUnfocused);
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
    logFn("frame_pacer_stats: paced_frames=%llu timer_waits=%llu",
          static_cast<unsigned long long>(g_pacedFrames.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_timerWaits.load(std::memory_order_relaxed)));
}

} // namespace prqol
