#include "thread_pool.h"

#include <algorithm>
#include <atomic>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#include <emmintrin.h>

#include "timing.h"
#endif

namespace propti {

struct ThreadPool::Impl {
#ifdef _WIN32
    static constexpr uint32_t kUnclaimedMask = 0xFFFFu;
    static constexpr uint32_t kActiveOne = 1u << 16;

    // (a) Read-mostly dispatch payload
    struct alignas(64) DispatchGroup {
        SliceFn currentFn = nullptr;
        void* currentCtx = nullptr;
        uint32_t totalCount = 0;
        uint32_t grain = 64;
        std::atomic<uint32_t> jobGen{0};
        std::atomic<bool> stopFlag{false};
    } dispatch;

    // (b) Contended work-stealing index
    alignas(64) std::atomic<uint32_t> nextIndex{0};

    // (c) Worker sleep/wake group
    struct alignas(64) WorkSleepGroup {
        SRWLOCK workLock = SRWLOCK_INIT;
        CONDITION_VARIABLE cvWork = CONDITION_VARIABLE_INIT;
        std::atomic<uint32_t> sleepingWorkers{0};
    } work;

    // (d) Completion barrier group
    // slots: [0..15] = unclaimed worker slots, [16..31] = active workers inside drainSlices.
    struct alignas(64) DoneGroup {
        SRWLOCK doneLock = SRWLOCK_INIT;
        CONDITION_VARIABLE cvDone = CONDITION_VARIABLE_INIT;
        std::atomic<uint32_t> slots{0};
        std::atomic<bool> mainWaiting{false};
    } done;

    // (e) Worker thread IDs in one cache line (fallback if TlsAlloc fails).
    alignas(64) std::atomic<uint32_t> workerTids_[kMaxWorkerThreads] = {};

    // Cold lifecycle & timer calibration state
    alignas(64) std::vector<HANDLE> threads;
    DWORD tlsIdx = TLS_OUT_OF_INDEXES;
    int64_t qpcFreq = 1;
    int64_t workerSpinTicks = 0;
    int64_t mainSpinTicks = 0;
    uint64_t tscWorkerSpin = 0;
    uint64_t tscMainSpin = 0;
    bool useTsc = false;

    static inline void* fastTlsGetValue(DWORD idx) noexcept {
#if defined(_M_IX86) || defined(__i386__)
        if (idx < 64u) {
            void* val;
            // Windows x86-32 ABI: fs:[0x18] = NtCurrentTeb(), TEB::TlsSlots[0..63] at +0xE10.
            __asm__ volatile(
                "movl %%fs:0x18, %0\n\t"
                "movl 0xE10(%0, %1, 4), %0"
                : "=&r"(val)
                : "r"(idx)
            );
            return val;
        }
#endif
        return TlsGetValue(idx);
    }

    static inline uint32_t fastCurrentThreadId() noexcept {
#if defined(_M_IX86) || defined(__i386__)
        uint32_t tid;
        // Windows x86-32 ABI: fs:[0x24] = TEB::ClientId.UniqueThread.
        __asm__ volatile("movl %%fs:0x24, %0" : "=r"(tid));
        return tid;
#else
        return static_cast<uint32_t>(GetCurrentThreadId());
#endif
    }

    struct WorkerStartArg {
        Impl* impl;
        uint32_t idx;
    };

    static_assert(sizeof(workerTids_) == 64, "workerTids_ must fit in one 64B cache line");

    PR_HOOK_ALIGN static DWORD WINAPI workerMain(LPVOID arg);
    bool tryClaimSlot() noexcept;
    void runWorker(uint32_t workerIdx);
    void drainSlices(uint32_t workerIdx);
#endif
};

#ifdef _WIN32
bool ThreadPool::Impl::tryClaimSlot() noexcept {
    uint32_t s = done.slots.load(std::memory_order_acquire);
    while ((s & kUnclaimedMask) != 0u) {
        if (done.slots.compare_exchange_weak(
                s, (s - 1u) + kActiveOne,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

void ThreadPool::Impl::drainSlices(uint32_t workerIdx) {
    const uint32_t total = dispatch.totalCount;
    const uint32_t step = dispatch.grain;
    SliceFn fn = dispatch.currentFn;
    void* ctx = dispatch.currentCtx;

    for (;;) {
        const uint32_t begin = nextIndex.fetch_add(step, std::memory_order_relaxed);
        if (begin >= total) break;
        const uint32_t end = std::min(begin + step, total);
        fn(begin, end, workerIdx, ctx);
    }
}

void ThreadPool::Impl::runWorker(uint32_t workerIdx) {
    uint32_t seenGen = 0;
    for (;;) {
        uint32_t curGen = dispatch.jobGen.load(std::memory_order_acquire);
        if (curGen == seenGen && !dispatch.stopFlag.load(std::memory_order_acquire)) {
            const uint64_t limit = useTsc ? tscWorkerSpin : static_cast<uint64_t>(workerSpinTicks);
            spinWaitUntil(
                [&]() noexcept {
                    curGen = dispatch.jobGen.load(std::memory_order_acquire);
                    return curGen != seenGen || dispatch.stopFlag.load(std::memory_order_acquire);
                },
                useTsc, limit, 128, 7);
        }
        if (curGen == seenGen && !dispatch.stopFlag.load(std::memory_order_acquire)) {
            AcquireSRWLockExclusive(&work.workLock);
            work.sleepingWorkers.fetch_add(1, std::memory_order_seq_cst);
            while ((curGen = dispatch.jobGen.load(std::memory_order_seq_cst)) == seenGen &&
                   !dispatch.stopFlag.load(std::memory_order_seq_cst)) {
                SleepConditionVariableSRW(&work.cvWork, &work.workLock, INFINITE, 0);
            }
            work.sleepingWorkers.fetch_sub(1, std::memory_order_relaxed);
            ReleaseSRWLockExclusive(&work.workLock);
        }
        const bool stopping = dispatch.stopFlag.load(std::memory_order_acquire);
        curGen = dispatch.jobGen.load(std::memory_order_acquire);
        if (stopping && curGen == seenGen) {
            return;
        }
        if (curGen == seenGen) {
            continue;
        }
        seenGen = curGen;

        if (!tryClaimSlot()) {
            continue;
        }

        drainSlices(workerIdx);

        if (done.slots.fetch_sub(kActiveOne, std::memory_order_seq_cst) == kActiveOne) {
            if (done.mainWaiting.load(std::memory_order_seq_cst)) {
                AcquireSRWLockExclusive(&done.doneLock);
                ReleaseSRWLockExclusive(&done.doneLock);
                WakeConditionVariable(&done.cvDone);
            }
        }
    }
}

PR_HOOK_ALIGN DWORD WINAPI ThreadPool::Impl::workerMain(LPVOID raw) {
    auto* arg = reinterpret_cast<WorkerStartArg*>(raw);
    Impl* impl = arg->impl;
    uint32_t idx = arg->idx;
    delete arg;
    if (impl->tlsIdx != TLS_OUT_OF_INDEXES) {
        TlsSetValue(impl->tlsIdx, impl);
    }
    impl->runWorker(idx);
    if (impl->tlsIdx != TLS_OUT_OF_INDEXES) {
        TlsSetValue(impl->tlsIdx, nullptr);
    }
    return 0;
}
#endif

ThreadPool::~ThreadPool() {
    stop();
}

void ThreadPool::start(uint32_t numWorkers) {
    stop();
    if (numWorkers == 0) return;

#ifdef _WIN32
    impl_ = new Impl();
    impl_->tlsIdx = TlsAlloc();
    impl_->qpcFreq = qpcFreq();
    // Keep workers warm across tight intra-frame barriers (cullPrep -> enqueue -> OverGrowth)
    // to avoid Wine CV wake latency, while still parking before the long flushWorld + Present tail.
    impl_->workerSpinTicks = std::max<int64_t>(1, impl_->qpcFreq / 2850);  // ~350us
    impl_->mainSpinTicks   = std::max<int64_t>(1, impl_->qpcFreq / 4000);  // ~250us

    // Reuse process-wide calibrated TSC ticks/us; fall back to QPC if unavailable.
    const uint64_t tscPerUs = calibrateTscPerUs();
    if (tscPerUs > 1u) {
        const double ticksPerSec = static_cast<double>(tscPerUs) * 1000000.0;
        impl_->tscWorkerSpin = std::max<uint64_t>(1u, static_cast<uint64_t>(ticksPerSec / 2850.0));
        impl_->tscMainSpin   = std::max<uint64_t>(1u, static_cast<uint64_t>(ticksPerSec / 4000.0));
        impl_->useTsc = true;
    } else {
        impl_->useTsc = false;
    }

    const bool needTidFallback = (impl_->tlsIdx == TLS_OUT_OF_INDEXES);
    const DWORD createFlags = STACK_SIZE_PARAM_IS_A_RESERVATION | (needTidFallback ? CREATE_SUSPENDED : 0u);
    constexpr SIZE_T kWorkerStackReserve = 256u * 1024u;
    const uint32_t cappedWorkers = std::min(numWorkers, kMaxWorkerThreads);
    workerCount_ = cappedWorkers;
    impl_->threads.reserve(cappedWorkers);
    for (uint32_t i = 0; i < cappedWorkers; ++i) {
        const uint32_t slot = static_cast<uint32_t>(impl_->threads.size());
        const uint32_t workerIdx = slot + 1u;
        auto* arg = new Impl::WorkerStartArg{impl_, workerIdx};
        DWORD tid = 0;
        HANDLE h = CreateThread(nullptr, kWorkerStackReserve, &Impl::workerMain, arg, createFlags, &tid);
        if (h) {
            if (needTidFallback) {
                impl_->workerTids_[slot].store(tid, std::memory_order_release);
            }
            impl_->threads.push_back(h);
            if (needTidFallback) {
                ResumeThread(h);
            }
        } else {
            delete arg;
        }
    }
    workerCount_ = static_cast<uint32_t>(impl_->threads.size());
    if (workerCount_ == 0) {
        if (impl_->tlsIdx != TLS_OUT_OF_INDEXES) {
            TlsFree(impl_->tlsIdx);
        }
        delete impl_;
        impl_ = nullptr;
    }
#else
    (void)numWorkers;
#endif
}

void ThreadPool::stop() {
    if (!impl_) return;
    bool allExited = true;
#ifdef _WIN32
    AcquireSRWLockExclusive(&impl_->work.workLock);
    impl_->dispatch.stopFlag.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&impl_->work.workLock);
    WakeAllConditionVariable(&impl_->work.cvWork);

    for (HANDLE h : impl_->threads) {
        DWORD wr = WaitForSingleObject(h, 5000);
        if (wr == WAIT_OBJECT_0) {
            CloseHandle(h);
        } else {
            allExited = false;
        }
    }
#endif
    if (allExited) {
#ifdef _WIN32
        if (impl_->tlsIdx != TLS_OUT_OF_INDEXES) {
            TlsFree(impl_->tlsIdx);
        }
#endif
        delete impl_;
    }
    impl_ = nullptr;
    workerCount_ = 0;
}

void ThreadPool::abandonForProcessExit() noexcept {
    impl_ = nullptr;
    workerCount_ = 0;
}

void ThreadPool::parallelFor(uint32_t count, uint32_t minGrain, SliceFn fn, void* userCtx) {
    if (count == 0 || !fn) return;
    if (!impl_ || workerCount_ == 0 || minGrain == 0 || (count / 2) < minGrain) {
        fn(0, count, 0, userCtx);
        return;
    }

#ifdef _WIN32
    if (impl_->tlsIdx != TLS_OUT_OF_INDEXES) {
        if (Impl::fastTlsGetValue(impl_->tlsIdx) == impl_) {
            fn(0, count, 0, userCtx);
            return;
        }
    } else {
        const uint32_t selfTid = Impl::fastCurrentThreadId();
        for (uint32_t i = 0; i < workerCount_; ++i) {
            if (impl_->workerTids_[i].load(std::memory_order_relaxed) == selfTid) {
                fn(0, count, 0, userCtx);
                return;
            }
        }
    }

    const uint32_t grain = std::max<uint32_t>(1u, minGrain);
    const uint32_t sliceCount = (count - 1u) / grain + 1u;
    const uint32_t needed = std::min(workerCount_, sliceCount - 1u);
    if (needed == 0u) {
        fn(0, count, 0, userCtx);
        return;
    }

    impl_->dispatch.currentFn = fn;
    impl_->dispatch.currentCtx = userCtx;
    impl_->dispatch.totalCount = count;
    impl_->dispatch.grain = grain;
    impl_->nextIndex.store(0, std::memory_order_relaxed);
    impl_->done.slots.store(needed, std::memory_order_release);
    impl_->dispatch.jobGen.fetch_add(1, std::memory_order_seq_cst);

    const uint32_t sleeping = impl_->work.sleepingWorkers.load(std::memory_order_seq_cst);
    if (sleeping > 0u) {
        const uint32_t awake = (sleeping < workerCount_) ? (workerCount_ - sleeping) : 0u;
        if (needed > awake) {
            const uint32_t deficit = needed - awake;
            AcquireSRWLockExclusive(&impl_->work.workLock);
            ReleaseSRWLockExclusive(&impl_->work.workLock);
            if (deficit >= sleeping) {
                WakeAllConditionVariable(&impl_->work.cvWork);
            } else {
                for (uint32_t w = 0; w < deficit; ++w) {
                    WakeConditionVariable(&impl_->work.cvWork);
                }
            }
        }
    }

    // Calling thread participates as worker 0 so it never sits idle.
    impl_->drainSlices(0);

    // Atomically revoke any worker slots that were never claimed.
    uint32_t s = impl_->done.slots.load(std::memory_order_acquire);
    for (;;) {
        const uint32_t unclaimed = s & Impl::kUnclaimedMask;
        if (unclaimed == 0u) break;
        if (impl_->done.slots.compare_exchange_weak(
                s, s - unclaimed,
                std::memory_order_acq_rel, std::memory_order_acquire)) {
            s -= unclaimed;
            break;
        }
    }

    if (s != 0u) {
        const uint64_t limit = impl_->useTsc ? impl_->tscMainSpin : static_cast<uint64_t>(impl_->mainSpinTicks);
        const bool finished = spinWaitUntil(
            [&]() noexcept {
                return impl_->done.slots.load(std::memory_order_acquire) == 0u;
            },
            impl_->useTsc, limit);
        if (!finished) {
            AcquireSRWLockExclusive(&impl_->done.doneLock);
            impl_->done.mainWaiting.store(true, std::memory_order_seq_cst);
            while (impl_->done.slots.load(std::memory_order_seq_cst) != 0u) {
                SleepConditionVariableSRW(&impl_->done.cvDone, &impl_->done.doneLock, INFINITE, 0);
            }
            impl_->done.mainWaiting.store(false, std::memory_order_release);
            ReleaseSRWLockExclusive(&impl_->done.doneLock);
        }
    }
#else
    fn(0, count, 0, userCtx);
#endif
}

} // namespace propti
