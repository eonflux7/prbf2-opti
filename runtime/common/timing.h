#pragma once

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <emmintrin.h>
#include <intrin.h>

#ifndef PR_HOOK_ALIGN
#if defined(__i386__) && (defined(__GNUC__) || defined(__clang__))
#define PR_HOOK_ALIGN __attribute__((force_align_arg_pointer))
#else
#define PR_HOOK_ALIGN
#endif
#endif

namespace propti {

constexpr uint32_t kMaxWorkerThreads = 16u;
constexpr uint32_t kMaxWorkers = kMaxWorkerThreads + 1u;

inline int64_t qpcNow() noexcept {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline uint64_t rdtscNow() noexcept {
    return __rdtsc();
}

namespace timing_detail {

PR_HOOK_ALIGN inline BOOL WINAPI initQpcFreq(PINIT_ONCE, PVOID param, PVOID*) noexcept {
    LARGE_INTEGER li{};
    if (QueryPerformanceFrequency(&li) && li.QuadPart > 0) {
        *static_cast<int64_t*>(param) = li.QuadPart;
    }
    return TRUE;
}

inline int64_t cachedQpcFreq() noexcept {
    static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
    static int64_t s_freq = 1000000;
    InitOnceExecuteOnce(&s_once, &initQpcFreq, &s_freq, nullptr);
    return s_freq;
}

inline bool hasInvariantTsc() noexcept {
    int info[4] = {0, 0, 0, 0};
    __cpuid(info, static_cast<int>(0x80000000u));
    if (static_cast<uint32_t>(info[0]) < 0x80000007u) {
        return false;
    }
    __cpuid(info, static_cast<int>(0x80000007u));
    return (static_cast<uint32_t>(info[3]) & (1u << 8)) != 0u;
}

PR_HOOK_ALIGN inline BOOL WINAPI initTscPerUs(PINIT_ONCE, PVOID param, PVOID*) noexcept {
    if (!hasInvariantTsc()) {
        *static_cast<uint64_t*>(param) = 1u;
        return TRUE;
    }
    const int64_t freq = cachedQpcFreq();
    const int64_t qpcTarget = (freq / 2000 > 0) ? (freq / 2000) : 1;

    // Median of 3 ~0.5ms samples prevents a startup OS preemption from shrinking spin windows.
    double samples[3] = {};
    int validCount = 0;
    for (int s = 0; s < 3; ++s) {
        const int64_t q0 = qpcNow();
        const uint64_t t0 = rdtscNow();
        int64_t q1 = q0;
        do {
            _mm_pause();
            q1 = qpcNow();
        } while ((q1 - q0) < qpcTarget);
        const uint64_t t1 = rdtscNow();

        const int64_t dq = q1 - q0;
        const uint64_t dt = (t1 > t0) ? (t1 - t0) : 0u;
        if (dq > 0 && dt > 0u) {
            const double ticksPerSec =
                static_cast<double>(dt) * (static_cast<double>(freq) / static_cast<double>(dq));
            const double ticksPerUs = ticksPerSec / 1000000.0;
            if (ticksPerUs >= 1.0) {
                samples[validCount++] = ticksPerUs;
            }
        }
    }

    uint64_t perUs = 1u;
    if (validCount > 0) {
        std::sort(samples, samples + validCount);
        perUs = static_cast<uint64_t>(samples[validCount / 2]);
    }
    *static_cast<uint64_t*>(param) = (perUs > 0u) ? perUs : 1u;
    return TRUE;
}

} // namespace timing_detail

inline int64_t qpcFreq() noexcept {
    return timing_detail::cachedQpcFreq();
}

inline double qpcFreqMs() noexcept {
    return static_cast<double>(timing_detail::cachedQpcFreq()) / 1000.0;
}

inline double qpcToMs(int64_t ticks) noexcept {
    return static_cast<double>(ticks) / qpcFreqMs();
}

inline uint64_t calibrateTscPerUs() noexcept {
    static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
    static uint64_t s_tscPerUs = 1u;
    InitOnceExecuteOnce(&s_once, &timing_detail::initTscPerUs, &s_tscPerUs, nullptr);
    return s_tscPerUs;
}

// Hybrid TSC-or-QPC busy-spin wait until pred() returns true or spinLimit ticks elapse.
// Returns true if pred() became true before timing out.
template <typename Pred>
inline bool spinWaitUntil(Pred&& pred, bool useTsc, uint64_t spinLimit,
                          int pauseBatch = 64, int checkMask = 15) noexcept {
    if (pred()) return true;
    const uint64_t start = useTsc ? rdtscNow() : static_cast<uint64_t>(qpcNow());
    const bool checkedOnLastPause = pauseBatch > 0 && (((pauseBatch - 1) & checkMask) == checkMask);
    for (;;) {
        for (int p = 0; p < pauseBatch; ++p) {
            _mm_pause();
            if ((p & checkMask) == checkMask && pred()) return true;
        }
        if (!checkedOnLastPause && pred()) return true;
        const uint64_t now = useTsc ? rdtscNow() : static_cast<uint64_t>(qpcNow());
        if ((now - start) >= spinLimit) return false;
    }
}

} // namespace propti
