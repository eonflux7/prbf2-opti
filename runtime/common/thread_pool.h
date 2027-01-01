#pragma once

#include <cstddef>
#include <cstdint>

namespace propti {

// Persistent zero-allocation-per-frame worker pool for short per-frame CPU slices
// (cullPrep, parallel mesh enqueue, OverGrowth prep). Uses Win32 SRWLOCK/CONDITION_VARIABLE
// on Windows (or single-threaded inline fallback if numWorkers == 0).
class ThreadPool {
public:
    using SliceFn = void (*)(uint32_t begin, uint32_t end, uint32_t workerIdx, void* userCtx);

    ThreadPool() = default;
    ~ThreadPool();

    ThreadPool(const ThreadPool&) = delete;
    ThreadPool& operator=(const ThreadPool&) = delete;

    void start(uint32_t numWorkers);
    void stop();
    // Process-exit teardown under OS loader lock: drop impl_/workerCount_ without locking,
    // waiting on handles, freeing TLS, or deleting impl_ so ~ThreadPool() is a no-op.
    void abandonForProcessExit() noexcept;

    uint32_t workerCount() const { return workerCount_; }
    bool active() const { return workerCount_ > 0; }

    // Partition [0, count) across workers + calling thread and block until complete.
    // Inline fallback when count < minGrain * 2 or pool is inactive.
    void parallelFor(uint32_t count, uint32_t minGrain, SliceFn fn, void* userCtx);

private:
    struct Impl;
    Impl* impl_ = nullptr;
    uint32_t workerCount_ = 0;
};

} // namespace propti
