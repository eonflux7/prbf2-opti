#include "thread_pool.h"

#include <algorithm>
#include <atomic>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#include <emmintrin.h>
#endif

namespace propti {

namespace {
thread_local bool g_inWorker = false;

#ifdef _WIN32
inline int64_t qpcNow() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline uint64_t rdtscNow() {
    return __builtin_ia32_rdtsc();
}
#endif
} // namespace

struct ThreadPool::Impl {
#ifdef _WIN32
    // (a) Read-mostly dispatch payload
    struct alignas(64) DispatchGroup {
        SliceFn currentFn = nullptr;
        void* currentCtx = nullptr;
        uint32_t totalCount = 0;
        uint32_t grain = 64;
        std::atomic<uint64_t> jobGen{0};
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
    struct alignas(64) DoneGroup {
        SRWLOCK doneLock = SRWLOCK_INIT;
        CONDITION_VARIABLE cvDone = CONDITION_VARIABLE_INIT;
        std::atomic<uint32_t> remainingWorkers{0};
        std::atomic<bool> mainWaiting{false};
    } done;

    // Cold lifecycle & timer calibration state
    alignas(64) std::vector<HANDLE> threads;
    int64_t qpcFreq = 1;
    int64_t workerSpinTicks = 0;
    int64_t mainSpinTicks = 0;
    uint64_t tscWorkerSpin = 0;
    uint64_t tscMainSpin = 0;
    bool useTsc = false;

    struct WorkerStartArg {
        Impl* impl;
        uint32_t idx;
    };

    static DWORD WINAPI workerMain(LPVOID arg);
    void runWorker(uint32_t workerIdx);
    void drainSlices(uint32_t workerIdx);
#endif
};

#ifdef _WIN32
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
    struct InWorkerGuard {
        bool prev;
        InWorkerGuard() : prev(g_inWorker) { g_inWorker = true; }
        ~InWorkerGuard() { g_inWorker = prev; }
    } inWorkerGuard;

    uint64_t seenGen = 0;
    for (;;) {
        uint64_t curGen = dispatch.jobGen.load(std::memory_order_acquire);
        if (curGen == seenGen && !dispatch.stopFlag.load(std::memory_order_acquire)) {
            const uint64_t start = useTsc ? rdtscNow() : static_cast<uint64_t>(qpcNow());
            const uint64_t limit = useTsc ? tscWorkerSpin : static_cast<uint64_t>(workerSpinTicks);
            for (;;) {
                for (int p = 0; p < 128; ++p) {
                    _mm_pause();
                    if ((p & 31) == 31) {
                        curGen = dispatch.jobGen.load(std::memory_order_acquire);
                        if (curGen != seenGen) break;
                    }
                }
                if (curGen != seenGen) break;
                const uint64_t now = useTsc ? rdtscNow() : static_cast<uint64_t>(qpcNow());
                if ((now - start) >= limit) break;
            }
        }
        if (curGen == seenGen && !dispatch.stopFlag.load(std::memory_order_acquire)) {
            AcquireSRWLockExclusive(&work.workLock);
            work.sleepingWorkers.fetch_add(1, std::memory_order_seq_cst);
            while ((curGen = dispatch.jobGen.load(std::memory_order_seq_cst)) == seenGen &&
                   !dispatch.stopFlag.load(std::memory_order_seq_cst)) {
                SleepConditionVariableSRW(&work.cvWork, &work.workLock, INFINITE, 0);
            }
            work.sleepingWorkers.fetch_sub(1, std::memory_order_seq_cst);
            ReleaseSRWLockExclusive(&work.workLock);
        }
        const bool stopping = dispatch.stopFlag.load(std::memory_order_acquire);
        curGen = dispatch.jobGen.load(std::memory_order_acquire);
        if (stopping && curGen == seenGen) {
            return;
        }
        seenGen = curGen;

        drainSlices(workerIdx);

        if (done.remainingWorkers.fetch_sub(1, std::memory_order_seq_cst) == 1) {
            if (done.mainWaiting.load(std::memory_order_seq_cst)) {
                AcquireSRWLockExclusive(&done.doneLock);
                ReleaseSRWLockExclusive(&done.doneLock);
                WakeConditionVariable(&done.cvDone);
            }
        }
    }
}

DWORD WINAPI ThreadPool::Impl::workerMain(LPVOID raw) {
    auto* arg = reinterpret_cast<WorkerStartArg*>(raw);
    Impl* impl = arg->impl;
    uint32_t idx = arg->idx;
    delete arg;
    impl->runWorker(idx);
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
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    impl_->qpcFreq = (freq.QuadPart > 0) ? freq.QuadPart : 1000000;
    // Keep workers warm briefly (~30us) across tight intra-frame dispatches without contending with flushWorld.
    impl_->workerSpinTicks = std::max<int64_t>(1, impl_->qpcFreq / 33000);
    impl_->mainSpinTicks   = std::max<int64_t>(1, impl_->qpcFreq / 20000);

    // Calibrate TSC ticks once over ~1ms; fall back to QPC if TSC delta is zero or invalid.
    const int64_t qpcTarget = std::max<int64_t>(1, impl_->qpcFreq / 1000);
    const int64_t q0 = qpcNow();
    const uint64_t t0 = rdtscNow();
    int64_t q1 = q0;
    do {
        _mm_pause();
        q1 = qpcNow();
    } while ((q1 - q0) < qpcTarget);
    const uint64_t t1 = rdtscNow();
    const int64_t dq = q1 - q0;
    const uint64_t dt = (t1 > t0) ? (t1 - t0) : 0;
    if (dq > 0 && dt > 0) {
        const double ticksPerSec =
            static_cast<double>(dt) * (static_cast<double>(impl_->qpcFreq) / static_cast<double>(dq));
        impl_->tscWorkerSpin = std::max<uint64_t>(1, static_cast<uint64_t>(ticksPerSec / 33000.0));
        impl_->tscMainSpin   = std::max<uint64_t>(1, static_cast<uint64_t>(ticksPerSec / 20000.0));
        impl_->useTsc = true;
    } else {
        impl_->useTsc = false;
    }

    workerCount_ = numWorkers;
    impl_->threads.reserve(numWorkers);
    for (uint32_t i = 0; i < numWorkers; ++i) {
        const uint32_t workerIdx = static_cast<uint32_t>(impl_->threads.size()) + 1;
        auto* arg = new Impl::WorkerStartArg{impl_, workerIdx};
        HANDLE h = CreateThread(nullptr, 0, &Impl::workerMain, arg, 0, nullptr);
        if (h) {
            impl_->threads.push_back(h);
        } else {
            delete arg;
        }
    }
    workerCount_ = static_cast<uint32_t>(impl_->threads.size());
    if (workerCount_ == 0) {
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
    impl_->dispatch.stopFlag.store(true, std::memory_order_seq_cst);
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
        delete impl_;
    }
    impl_ = nullptr;
    workerCount_ = 0;
}

void ThreadPool::parallelFor(uint32_t count, uint32_t minGrain, SliceFn fn, void* userCtx) {
    if (count == 0 || !fn) return;
    if (!impl_ || workerCount_ == 0 || g_inWorker || minGrain == 0 || (count / 2) < minGrain) {
        fn(0, count, 0, userCtx);
        return;
    }

#ifdef _WIN32
    impl_->dispatch.currentFn = fn;
    impl_->dispatch.currentCtx = userCtx;
    impl_->dispatch.totalCount = count;
    impl_->dispatch.grain = std::max<uint32_t>(1, minGrain);
    impl_->nextIndex.store(0, std::memory_order_relaxed);
    impl_->done.remainingWorkers.store(workerCount_, std::memory_order_release);
    impl_->dispatch.jobGen.fetch_add(1, std::memory_order_seq_cst);

    if (impl_->work.sleepingWorkers.load(std::memory_order_seq_cst) > 0) {
        AcquireSRWLockExclusive(&impl_->work.workLock);
        ReleaseSRWLockExclusive(&impl_->work.workLock);
        WakeAllConditionVariable(&impl_->work.cvWork);
    }

    // Calling thread participates as worker 0 so it never sits idle.
    impl_->drainSlices(0);

    if (impl_->done.remainingWorkers.load(std::memory_order_acquire) > 0) {
        const uint64_t start = impl_->useTsc ? rdtscNow() : static_cast<uint64_t>(qpcNow());
        const uint64_t limit = impl_->useTsc ? impl_->tscMainSpin : static_cast<uint64_t>(impl_->mainSpinTicks);
        while (impl_->done.remainingWorkers.load(std::memory_order_acquire) > 0) {
            for (int p = 0; p < 64; ++p) {
                _mm_pause();
                if ((p & 15) == 15 && impl_->done.remainingWorkers.load(std::memory_order_acquire) == 0) break;
            }
            if (impl_->done.remainingWorkers.load(std::memory_order_acquire) == 0) break;
            const uint64_t now = impl_->useTsc ? rdtscNow() : static_cast<uint64_t>(qpcNow());
            if ((now - start) >= limit) break;
        }
        if (impl_->done.remainingWorkers.load(std::memory_order_acquire) > 0) {
            AcquireSRWLockExclusive(&impl_->done.doneLock);
            impl_->done.mainWaiting.store(true, std::memory_order_seq_cst);
            while (impl_->done.remainingWorkers.load(std::memory_order_seq_cst) > 0) {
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
