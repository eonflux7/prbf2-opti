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
#ifdef _WIN32
inline int64_t qpcNow() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}
#endif
} // namespace

struct ThreadPool::Impl {
#ifdef _WIN32
    std::vector<HANDLE> threads;
    SRWLOCK lock = SRWLOCK_INIT;
    CONDITION_VARIABLE cvWork = CONDITION_VARIABLE_INIT;
    CONDITION_VARIABLE cvDone = CONDITION_VARIABLE_INIT;

    std::atomic<bool> stopFlag{false};
    std::atomic<uint64_t> jobGen{0};
    std::atomic<uint32_t> remainingWorkers{0};
    std::atomic<uint32_t> sleepingWorkers{0};
    std::atomic<bool> mainWaiting{false};

    int64_t qpcFreq = 1;
    int64_t workerSpinTicks = 0;
    int64_t mainSpinTicks = 0;

    SliceFn currentFn = nullptr;
    void* currentCtx = nullptr;
    uint32_t totalCount = 0;
    uint32_t grain = 64;
    uint32_t totalThreads = 1;
    std::atomic<uint32_t> nextIndex{0};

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
    const uint32_t total = totalCount;
    const uint32_t baseGrain = grain;
    const uint32_t nThreads = totalThreads;
    const uint32_t tailThreshold = baseGrain * nThreads;
    const uint32_t minTailChunk = std::max<uint32_t>(4u, baseGrain >> 2);
    SliceFn fn = currentFn;
    void* ctx = currentCtx;

    for (;;) {
        const uint32_t approxCur = nextIndex.load(std::memory_order_relaxed);
        if (approxCur >= total) break;
        uint32_t chunk = baseGrain;
        const uint32_t rem = total - approxCur;
        if (rem < tailThreshold) {
            chunk = std::max<uint32_t>(minTailChunk, (rem + nThreads - 1u) / nThreads);
        }
        const uint32_t begin = nextIndex.fetch_add(chunk, std::memory_order_relaxed);
        if (begin >= total) break;
        const uint32_t end = std::min(begin + chunk, total);
        fn(begin, end, workerIdx, ctx);
    }
}

void ThreadPool::Impl::runWorker(uint32_t workerIdx) {
    uint64_t seenGen = 0;
    for (;;) {
        uint64_t curGen = jobGen.load(std::memory_order_acquire);
        if (curGen == seenGen && !stopFlag.load(std::memory_order_acquire)) {
            const int64_t deadline = qpcNow() + workerSpinTicks;
            for (;;) {
                for (int p = 0; p < 32; ++p) _mm_pause();
                curGen = jobGen.load(std::memory_order_acquire);
                if (curGen != seenGen || stopFlag.load(std::memory_order_acquire)) break;
                if (qpcNow() >= deadline) break;
            }
        }
        if (curGen == seenGen && !stopFlag.load(std::memory_order_acquire)) {
            AcquireSRWLockExclusive(&lock);
            sleepingWorkers.fetch_add(1, std::memory_order_seq_cst);
            while (!stopFlag.load(std::memory_order_seq_cst) &&
                   (curGen = jobGen.load(std::memory_order_seq_cst)) == seenGen) {
                SleepConditionVariableSRW(&cvWork, &lock, INFINITE, 0);
            }
            sleepingWorkers.fetch_sub(1, std::memory_order_seq_cst);
            ReleaseSRWLockExclusive(&lock);
        }
        if (stopFlag.load(std::memory_order_acquire) && curGen == seenGen) {
            return;
        }
        seenGen = curGen;

        drainSlices(workerIdx);

        if (remainingWorkers.fetch_sub(1, std::memory_order_seq_cst) == 1) {
            if (mainWaiting.load(std::memory_order_seq_cst)) {
                AcquireSRWLockExclusive(&lock);
                WakeConditionVariable(&cvDone);
                ReleaseSRWLockExclusive(&lock);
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
    // Stay warm ~250us across consecutive intra-frame dispatches; park with 0% CPU when idle.
    impl_->workerSpinTicks = std::max<int64_t>(1, impl_->qpcFreq / 4000);
    impl_->mainSpinTicks   = std::max<int64_t>(1, impl_->qpcFreq / 4000);

    workerCount_ = numWorkers;
    impl_->threads.reserve(numWorkers);
    for (uint32_t i = 0; i < numWorkers; ++i) {
        auto* arg = new Impl::WorkerStartArg{impl_, i + 1};
        HANDLE h = CreateThread(nullptr, 0, &Impl::workerMain, arg, 0, nullptr);
        if (h) {
            SetThreadPriority(h, THREAD_PRIORITY_ABOVE_NORMAL);
            impl_->threads.push_back(h);
        } else {
            delete arg;
        }
    }
    workerCount_ = static_cast<uint32_t>(impl_->threads.size());
    impl_->totalThreads = workerCount_ + 1u;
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
#ifdef _WIN32
    AcquireSRWLockExclusive(&impl_->lock);
    impl_->stopFlag.store(true, std::memory_order_seq_cst);
    WakeAllConditionVariable(&impl_->cvWork);
    ReleaseSRWLockExclusive(&impl_->lock);

    for (HANDLE h : impl_->threads) {
        WaitForSingleObject(h, 5000);
        CloseHandle(h);
    }
#endif
    delete impl_;
    impl_ = nullptr;
    workerCount_ = 0;
}

void ThreadPool::parallelFor(uint32_t count, uint32_t minGrain, SliceFn fn, void* userCtx) {
    if (count == 0 || !fn) return;
    if (!impl_ || workerCount_ == 0 || count < minGrain * 2) {
        fn(0, count, 0, userCtx);
        return;
    }

#ifdef _WIN32
    impl_->currentFn = fn;
    impl_->currentCtx = userCtx;
    impl_->totalCount = count;
    impl_->grain = std::max<uint32_t>(1, minGrain);
    impl_->nextIndex.store(0, std::memory_order_relaxed);
    impl_->remainingWorkers.store(workerCount_, std::memory_order_release);
    impl_->jobGen.fetch_add(1, std::memory_order_seq_cst);

    if (impl_->sleepingWorkers.load(std::memory_order_seq_cst) > 0) {
        AcquireSRWLockExclusive(&impl_->lock);
        WakeAllConditionVariable(&impl_->cvWork);
        ReleaseSRWLockExclusive(&impl_->lock);
    }

    // Calling thread participates as worker 0 so it never sits idle.
    impl_->drainSlices(0);

    if (impl_->remainingWorkers.load(std::memory_order_acquire) > 0) {
        const int64_t deadline = qpcNow() + impl_->mainSpinTicks;
        while (impl_->remainingWorkers.load(std::memory_order_acquire) > 0) {
            for (int p = 0; p < 16; ++p) _mm_pause();
            if (qpcNow() >= deadline) break;
        }
        if (impl_->remainingWorkers.load(std::memory_order_acquire) > 0) {
            AcquireSRWLockExclusive(&impl_->lock);
            impl_->mainWaiting.store(true, std::memory_order_seq_cst);
            while (impl_->remainingWorkers.load(std::memory_order_seq_cst) > 0) {
                SleepConditionVariableSRW(&impl_->cvDone, &impl_->lock, INFINITE, 0);
            }
            impl_->mainWaiting.store(false, std::memory_order_release);
            ReleaseSRWLockExclusive(&impl_->lock);
        }
    }
#else
    fn(0, count, 0, userCtx);
#endif
}

} // namespace propti
