#pragma once

// Dedicated low-latency single-job Win32 async lane (one per overlapped subsystem).

#include <algorithm>
#include <atomic>
#include <cstdint>

#include "timing.h"

namespace propti {

class AsyncLane {
public:
    using JobFn = void (*)(void* ctx);

    void start(int threadPriority = THREAD_PRIORITY_NORMAL, uint32_t spinUs = 150u) {
        if (thread_) return;
        const int64_t f = qpcFreq();
        if (spinUs == 0u) {
            spinTicks_ = 0;
            tscSpinTicks_ = 0;
            useTsc_ = false;
        } else {
            spinTicks_ = std::max<int64_t>(1, (f * static_cast<int64_t>(spinUs)) / 1000000);
            // Reuse process-wide calibrated TSC ticks/us; fall back to QPC if unavailable.
            const uint64_t tscPerUs = calibrateTscPerUs();
            if (tscPerUs > 1u) {
                tscSpinTicks_ = std::max<uint64_t>(1u, tscPerUs * static_cast<uint64_t>(spinUs));
                useTsc_ = true;
            } else {
                useTsc_ = false;
            }
        }
        stopFlag_.store(false, std::memory_order_relaxed);
        busy_.store(false, std::memory_order_relaxed);
        workerSleeping_.store(false, std::memory_order_relaxed);
        waiters_.store(0u, std::memory_order_relaxed);
        thread_ = CreateThread(nullptr, 0, &AsyncLane::threadEntry, this, 0, &tid_);
        if (thread_ && threadPriority != THREAD_PRIORITY_NORMAL) {
            SetThreadPriority(thread_, threadPriority);
        }
    }

    void stop() {
        if (!thread_) return;
        join();
        AcquireSRWLockExclusive(&lock_);
        stopFlag_.store(true, std::memory_order_seq_cst);
        ReleaseSRWLockExclusive(&lock_);
        WakeConditionVariable(&cvWork_);

        if (WaitForSingleObject(thread_, 5000) == WAIT_OBJECT_0) {
            CloseHandle(thread_);
            thread_ = nullptr;
            tid_ = 0;
        }
    }

    bool active() const { return thread_ != nullptr; }
    bool isBusy() const noexcept { return busy_.load(std::memory_order_acquire); }
    bool isSameThread() const noexcept { return GetCurrentThreadId() == tid_; }

    // Submit a job; caller guarantees previous job was already joined.
    void submit(JobFn fn, void* ctx) {
        if (!thread_) {
            fn(ctx);
            return;
        }
        fn_ = fn;
        ctx_ = ctx;
        busy_.store(true, std::memory_order_seq_cst);
        if (workerSleeping_.load(std::memory_order_seq_cst)) {
            AcquireSRWLockExclusive(&lock_);
            ReleaseSRWLockExclusive(&lock_);
            WakeConditionVariable(&cvWork_);
        }
    }

    // Block until in-flight job completes. Safe if called recursively from lane thread itself.
    // Returns: 1 if waited/joined, 0 if job was not busy, -1 if inactive or called from lane thread.
    int join() {
        if (!thread_ || GetCurrentThreadId() == tid_) return -1;
        if (!busy_.load(std::memory_order_acquire)) return 0;

        const uint64_t limit = useTsc_ ? tscSpinTicks_ : static_cast<uint64_t>(spinTicks_);
        if (limit > 0u &&
            spinWaitUntil([this]() noexcept { return !busy_.load(std::memory_order_acquire); },
                          useTsc_, limit)) {
            return 1;
        }

        AcquireSRWLockExclusive(&lock_);
        waiters_.fetch_add(1u, std::memory_order_seq_cst);
        while (busy_.load(std::memory_order_seq_cst)) {
            SleepConditionVariableSRW(&cvDone_, &lock_, INFINITE, 0);
        }
        waiters_.fetch_sub(1u, std::memory_order_release);
        ReleaseSRWLockExclusive(&lock_);
        return 1;
    }

private:
    PR_HOOK_ALIGN static DWORD WINAPI threadEntry(LPVOID raw) {
        static_cast<AsyncLane*>(raw)->run();
        return 0;
    }

    void run() {
        for (;;) {
            // AsyncLane jobs arrive once per frame/tick (~3-13ms apart): park immediately instead of
            // burning CPU cycles and contending with flushWorld on SMT siblings.
            if (!busy_.load(std::memory_order_acquire) && !stopFlag_.load(std::memory_order_acquire)) {
                AcquireSRWLockExclusive(&lock_);
                workerSleeping_.store(true, std::memory_order_seq_cst);
                while (!stopFlag_.load(std::memory_order_seq_cst) &&
                       !busy_.load(std::memory_order_seq_cst)) {
                    SleepConditionVariableSRW(&cvWork_, &lock_, INFINITE, 0);
                }
                workerSleeping_.store(false, std::memory_order_seq_cst);
                ReleaseSRWLockExclusive(&lock_);
            }
            if (stopFlag_.load(std::memory_order_acquire) && !busy_.load(std::memory_order_acquire)) {
                return;
            }

            JobFn fn = fn_;
            void* ctx = ctx_;
            if (fn) fn(ctx);

            busy_.store(false, std::memory_order_seq_cst);
            if (waiters_.load(std::memory_order_seq_cst) != 0u) {
                AcquireSRWLockExclusive(&lock_);
                ReleaseSRWLockExclusive(&lock_);
                WakeAllConditionVariable(&cvDone_);
            }
        }
    }

    // Cold lifecycle & calibration state
    HANDLE thread_ = nullptr;
    DWORD tid_ = 0;
    int64_t spinTicks_ = 1;
    uint64_t tscSpinTicks_ = 1;
    bool useTsc_ = false;

    // Hot job payload isolated from busy_ and sleep/wake state
    alignas(64) JobFn fn_ = nullptr;
    void* ctx_ = nullptr;

    // Hot completion/run flag
    alignas(64) std::atomic<bool> busy_{false};

    // Sleep/wake & shutdown state
    alignas(64) SRWLOCK lock_ = SRWLOCK_INIT;
    CONDITION_VARIABLE cvWork_ = CONDITION_VARIABLE_INIT;
    CONDITION_VARIABLE cvDone_ = CONDITION_VARIABLE_INIT;
    std::atomic<bool> stopFlag_{false};
    std::atomic<bool> workerSleeping_{false};
    std::atomic<uint32_t> waiters_{0};
};

} // namespace propti
