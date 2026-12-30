#pragma once

#include <windows.h>

#include "pr_patch.h"

namespace propti {

// Integrates a thread-safe TLS slab + Win32 LFH allocator directly into stock
// retail Memory.dll at runtime via atomic inline detours on bf_free,
// getSizeOfAllocation, and bf_malloc. Leaves stock Memory.dll untouched on disk.
//
// Returns true if runtime allocator hooks were installed and verified.
bool installRuntimeMemoryAllocator(HMODULE memMod, HMODULE selfMod, LogFn logFn);

// Flushes the exiting thread's TLS slab magazine back to the central pools.
// Safe to call even if runtime allocator hooks are inactive.
void onMemoryOptThreadDetach() noexcept;

// Drains any pre-hook stock ChunkPools frees deferred from worker threads.
// Safe to call from any thread (no-op unless called on Memory.dll's main thread).
void drainMemoryOptDeferredFrees() noexcept;

// Enables or disables empty-slab VirtualFree reclamation (enabled by default).
void setMemoryOptReclaimEnabled(bool enabled) noexcept;

// Flushes the calling thread's TLS slab magazine back to the central pools
// without detaching/disabling TLS caching for subsequent allocations.
void flushCurrentThreadMemoryCache() noexcept;

// Reclaims completely empty 64 KiB slabs back to the OS via VirtualFree(MEM_RELEASE).
// Safe to call concurrently with active threads (only frees slabs whose every block
// resides in the central pool). When forceAll is true (e.g. on level reset), reclaims
// all empty slabs; otherwise trims above a per-class warm reserve.
void reclaimEmptyMemorySlabs(bool forceAll = false) noexcept;

// Emits compact summary counters to pr_opti.log on shutdown.
void logMemoryOptStats(LogFn logFn);

} // namespace propti
