#include "thread_pool.h"

#include <algorithm>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#endif

namespace propti {

struct ThreadPool::Impl {
#ifdef _WIN32
    std::vector<HANDLE> threads;
    SRWLOCK lock = SRWLOCK_INIT;
    CONDITION_VARIABLE cvWork = CONDITION_VARIABLE_INIT;
    CONDITION_VARIABLE cvDone = CONDITION_VARIABLE_INIT;

    bool stopFlag = false;
    uint64_t generation = 0;
    uint32_t activeWorkers = 0;

    SliceFn currentFn = nullptr;
    void* currentCtx = nullptr;
    uint32_t totalCount = 0;
    uint32_t grain = 64;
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
    for (;;) {
        uint32_t begin = nextIndex.fetch_add(grain, std::memory_order_relaxed);
        if (begin >= totalCount) break;
        uint32_t end = std::min(begin + grain, totalCount);
        currentFn(begin, end, workerIdx, currentCtx);
    }
}

void ThreadPool::Impl::runWorker(uint32_t workerIdx) {
    uint64_t seenGen = 0;
    for (;;) {
        AcquireSRWLockExclusive(&lock);
        while (!stopFlag && generation == seenGen) {
            SleepConditionVariableSRW(&cvWork, &lock, INFINITE, 0);
        }
        if (stopFlag) {
            ReleaseSRWLockExclusive(&lock);
            return;
        }
        seenGen = generation;
        ReleaseSRWLockExclusive(&lock);

        drainSlices(workerIdx);

        AcquireSRWLockExclusive(&lock);
        if (--activeWorkers == 0) {
            WakeConditionVariable(&cvDone);
        }
        ReleaseSRWLockExclusive(&lock);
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
    workerCount_ = numWorkers;
    impl_->threads.reserve(numWorkers);
    for (uint32_t i = 0; i < numWorkers; ++i) {
        auto* arg = new Impl::WorkerStartArg{impl_, i + 1};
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
#ifdef _WIN32
    AcquireSRWLockExclusive(&impl_->lock);
    impl_->stopFlag = true;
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
    AcquireSRWLockExclusive(&impl_->lock);
    impl_->currentFn = fn;
    impl_->currentCtx = userCtx;
    impl_->totalCount = count;
    impl_->grain = std::max<uint32_t>(1, minGrain);
    impl_->nextIndex.store(0, std::memory_order_relaxed);
    impl_->activeWorkers = workerCount_;
    impl_->generation++;
    WakeAllConditionVariable(&impl_->cvWork);
    ReleaseSRWLockExclusive(&impl_->lock);

    // Calling thread participates as worker 0 so it never sits idle.
    impl_->drainSlices(0);

    AcquireSRWLockExclusive(&impl_->lock);
    while (impl_->activeWorkers > 0) {
        SleepConditionVariableSRW(&impl_->cvDone, &impl_->lock, INFINITE, 0);
    }
    ReleaseSRWLockExclusive(&impl_->lock);
#else
    fn(0, count, 0, userCtx);
#endif
}

} // namespace propti
