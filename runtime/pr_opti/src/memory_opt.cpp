// Runtime-integrated thread-safe replacement allocator for stock retail Memory.dll.
//
// Leaves stock Memory.dll 100% untouched on disk (preserving PRLauncher file hash
// verification) while eliminating Refractor 2's main-thread-only ChunkPools cross-thread
// free abort so all Tier 2 worker threads run safely.
//
// Header discrimination invariant (verified directly in retail Memory.dll v1.9.0.1):
//   - Stock bf_malloc (RVA 0x1F10) unconditionally clears bit 0 of the 4-byte header
//     at *(uint32_t*)(ptr - 4) via `and esi, 0xfffffffe` (RVA 0x1F8F) for BOTH
//     ChunkPools (bit 1 = 1) and MSVCR71!malloc (bit 1 = 0) allocations.
//   - Post-hook allocations place an 8-byte BlockHeader { reqSize, classTag } right
//     before ptr so classTag sits at ptr - 4 with bit 0 ALWAYS set to 1:
//       * Live slab classes 0..9:  classTag = (cls << 1) | 1u        (bit 31 == 0)
//       * Live LFH Win32 heap:     classTag = 0x7FFFFFFFu            (bit 31 == 0)
//       * Freed slab / LFH block:  classTag |= 0x80000000u           (bit 31 == 1)
//   - bf_free checks bit 31 before pushing back onto any freelist or HeapFree, so a
//     double-free is dropped and counted instead of silently aliasing two live objects.
//   - bf_free and getSizeOfAllocation check (*(uint32_t*)(p - 4) & 1u) BEFORE ever
//     reading p - 8, guaranteeing O(1) ownership discrimination with zero risk of
//     faulting before a 4-byte stock header at a page boundary.
//   - Pre-hook stock blocks (bit 0 == 0):
//       * bit 1 == 0 (MSVCR71!malloc): forwarded directly to orig_bf_free (thread-safe).
//       * bit 1 == 1 (ChunkPools): freed directly on main thread, or queued onto a
//         small SRWLOCK-protected deferred list when freed from a worker thread and
//         drained strictly on Memory.dll's main thread.

#include "memory_opt.h"
#include "slab_allocator.h"

#include <atomic>
#include <cstdint>
#include <cstring>

namespace propti {
namespace {

using RuntimeSlabAlloc = slab::SlabAllocator<slab::Bit0OwnedTagPolicy,
                                             /*EnableStats=*/true,
                                             /*EnableReclaimToggle=*/true>;

using FnBfFree = void (__cdecl *)(void*);
using FnGetSizeOfAllocation = int (__cdecl *)(void*);

RuntimeSlabAlloc g_alloc;

// Hot read-only globals (written once during hook installation)
alignas(64) DWORD g_mainTid = 0u;
FnBfFree g_origBfFree = nullptr;
FnGetSizeOfAllocation g_origGetSize = nullptr;
std::atomic<bool> g_hooksActive{false};

// Deferred free list for rare worker-thread frees of pre-hook ChunkPools blocks.
alignas(64) SRWLOCK g_deferredLock = SRWLOCK_INIT;
void** g_deferredBuf = nullptr;
uint32_t g_deferredLen = 0u;
uint32_t g_deferredCap = 0u;
std::atomic<uint32_t> g_deferredPending{0u};

// Write-mostly legacy-free diagnostics counters (isolated from hot read-only globals)
alignas(64) std::atomic<uint64_t> g_legacyCrtFrees{0u};
std::atomic<uint64_t> g_legacyPoolFrees{0u};
std::atomic<uint64_t> g_legacyDeferredEnq{0u};
std::atomic<uint64_t> g_legacyDeferredDrained{0u};

void enqueueDeferredLegacyFree(void* p) noexcept {
    HANDLE heap = g_alloc.heap();
    DWORD lastErr = GetLastError();
    AcquireSRWLockExclusive(&g_deferredLock);
    if (g_deferredLen >= g_deferredCap) {
        const uint32_t newCap = (g_deferredCap == 0u) ? 64u : (g_deferredCap * 2u);
        void** newBuf = nullptr;
        if (heap) {
            if (g_deferredBuf) {
                newBuf = static_cast<void**>(HeapReAlloc(heap, 0, g_deferredBuf, newCap * sizeof(void*)));
            } else {
                newBuf = static_cast<void**>(HeapAlloc(heap, 0, newCap * sizeof(void*)));
            }
        }
        if (newBuf) {
            g_deferredBuf = newBuf;
            g_deferredCap = newCap;
        }
    }
    if (g_deferredLen < g_deferredCap) {
        g_deferredBuf[g_deferredLen++] = p;
        g_deferredPending.store(g_deferredLen, std::memory_order_release);
        g_legacyDeferredEnq.fetch_add(1u, std::memory_order_relaxed);
    }
    // If OOM prevented growing the deferred list, leaking one legacy pre-hook block is
    // strictly safer than calling ChunkPools::free off the main thread and aborting.
    ReleaseSRWLockExclusive(&g_deferredLock);
    SetLastError(lastErr);
}

void drainDeferredLegacyFreesOnMain() noexcept {
    if (g_deferredPending.load(std::memory_order_acquire) == 0u) return;
    if (!g_origBfFree) return;

    void** batch = nullptr;
    uint32_t count = 0u;
    AcquireSRWLockExclusive(&g_deferredLock);
    if (g_deferredLen > 0u) {
        batch = g_deferredBuf;
        count = g_deferredLen;
        g_deferredBuf = nullptr;
        g_deferredLen = 0u;
        g_deferredCap = 0u;
        g_deferredPending.store(0u, std::memory_order_release);
    }
    ReleaseSRWLockExclusive(&g_deferredLock);

    if (!batch) return;
    for (uint32_t i = 0u; i < count; ++i) {
        g_origBfFree(batch[i]);
    }
    g_legacyDeferredDrained.fetch_add(count, std::memory_order_relaxed);
    if (HANDLE heap = g_alloc.heap()) {
        DWORD lastErr = GetLastError();
        HeapFree(heap, 0, batch);
        SetLastError(lastErr);
    }
}

// ---------------------------------------------------------------------------
// Detoured Memory.dll exports
// ---------------------------------------------------------------------------
PR_HOOK_ALIGN void* __cdecl hookBfMalloc(unsigned int size, int /*unused*/) {
    return g_alloc.alloc(size);
}

PR_HOOK_ALIGN void __cdecl hookBfFree(void* p) {
    if (__builtin_expect(g_alloc.tryFree(p), 1)) {
        return;
    }

    // Legacy pre-hook stock Memory.dll allocation (bit 0 == 0).
    const uint32_t tag = reinterpret_cast<const uint32_t*>(p)[-1];
    if ((tag & 2u) == 0u) {
        // Stock MSVCR71!malloc allocation (pooled == 0) -> already thread-safe.
        g_legacyCrtFrees.fetch_add(1u, std::memory_order_relaxed);
        g_origBfFree(p);
        return;
    }

    // Stock main-thread ChunkPools allocation (pooled == 1).
    if (GetCurrentThreadId() == g_mainTid) {
        drainDeferredLegacyFreesOnMain();
        g_legacyPoolFrees.fetch_add(1u, std::memory_order_relaxed);
        g_origBfFree(p);
        return;
    }

    // Worker thread freeing a pre-hook ChunkPools block: defer safely to main thread.
    enqueueDeferredLegacyFree(p);
}

PR_HOOK_ALIGN int __cdecl hookGetSizeOfAllocation(void* p) {
    if (!p) return 0;
    const uint32_t tag = reinterpret_cast<const uint32_t*>(p)[-1];
    if (__builtin_expect(slab::Bit0OwnedTagPolicy::isOwned(tag), 1)) {
        return RuntimeSlabAlloc::getSizeOwned(p);
    }
    return g_origGetSize(p);
}

// Atomically replaces the first 8 bytes of an 8-byte-aligned function prologue
// with a 5-byte rel32 JMP + trailing bytes via a single lock cmpxchg8b.
bool patchAtomic8Jump(uint8_t* site, const uint8_t expected8[8],
                      const uint8_t replacement8[8], LogFn logFn, const char* label) {
    if (!site || (reinterpret_cast<uintptr_t>(site) & 7u) != 0u) {
        if (logFn) logFn("memory_opt: skip %s: unaligned site %p", label, site);
        return false;
    }
    ScopedProtect guard(site, 8u, PAGE_EXECUTE_READWRITE);
    if (!guard.ok()) {
        if (logFn) logFn("memory_opt: skip %s: VirtualProtect failed at %p", label, site);
        return false;
    }
    LONGLONG expVal = 0;
    LONGLONG newVal = 0;
    std::memcpy(&expVal, expected8, 8u);
    std::memcpy(&newVal, replacement8, 8u);
    const LONGLONG prev = InterlockedCompareExchange64(
        reinterpret_cast<volatile LONGLONG*>(site), newVal, expVal);
    if (prev != expVal) {
        if (logFn) logFn("memory_opt: skip %s: atomic CAS mismatch at %p", label, site);
        return false;
    }
    guard.flushCode();
    return true;
}

} // namespace

bool installRuntimeMemoryAllocator(HMODULE memMod, HMODULE selfMod, LogFn logFn) {
    if (g_hooksActive) return true;
    if (!memMod) {
        if (logFn) logFn("memory_opt: Memory.dll handle is null");
        return false;
    }

    auto* fnMalloc = reinterpret_cast<uint8_t*>(
        reinterpret_cast<void*>(GetProcAddress(memMod, "?bf_malloc@memory@hfe@dice@@YAPAXIH@Z")));
    auto* fnGetSize = reinterpret_cast<uint8_t*>(
        reinterpret_cast<void*>(GetProcAddress(memMod, "?getSizeOfAllocation@memory@hfe@dice@@YAHPAX@Z")));
    auto* fnFree = reinterpret_cast<uint8_t*>(
        reinterpret_cast<void*>(GetProcAddress(memMod, "?bf_free@memory@hfe@dice@@YAXPAX@Z")));

    if (!fnMalloc || !fnGetSize || !fnFree) {
        if (logFn) logFn("memory_opt: missing expected exports in Memory.dll");
        return false;
    }

    if ((reinterpret_cast<uintptr_t>(fnMalloc) & 7u) != 0u ||
        (reinterpret_cast<uintptr_t>(fnGetSize) & 7u) != 0u ||
        (reinterpret_cast<uintptr_t>(fnFree) & 7u) != 0u) {
        if (logFn) logFn("memory_opt: unexpected export alignment (malloc=%p getSize=%p free=%p)",
                         fnMalloc, fnGetSize, fnFree);
        return false;
    }

    // Verified retail PR:BF2 / BF2 1.50 Memory.dll (49,528 bytes) prologues & invariants:
    //   bf_malloc (+0x1F10):            55 8B EC 81 EC 84 00 00 00  (push ebp; mov ebp,esp; sub esp,0x84)
    //   bf_malloc + 0x7F (+0x1F8F):     83 E6 FE                    (and esi, 0xfffffffe -> bit 0 == 0!)
    //   getSizeOfAllocation (+0x2030):  55 8B EC 8B 45 08 85 C0     (push ebp; mov ebp,esp; mov eax,[ebp+8]; test eax,eax)
    //   bf_free (+0x2060):              55 8B EC 81 EC 80 00 00 00  (push ebp; mov ebp,esp; sub esp,0x80)
    //   bf_free + 0x35 (+0x2095):       3B 05 <g_mainThreadId>      (cmp eax, [g_mainThreadId])
    static constexpr uint8_t kMallocPrologue[9] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x84, 0x00, 0x00, 0x00 };
    static constexpr uint8_t kMallocBit0Clear[3] = { 0x83, 0xE6, 0xFE };
    static constexpr uint8_t kGetSizePrologue[8] = { 0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x85, 0xC0 };
    static constexpr uint8_t kFreePrologue[9] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x80, 0x00, 0x00, 0x00 };

    if (!isReadable(fnMalloc, 0x82u) || !isReadable(fnGetSize, 8u) || !isReadable(fnFree, 0x3Bu)) {
        if (logFn) logFn("memory_opt: Memory.dll code pages unreadable");
        return false;
    }
    if (std::memcmp(fnMalloc, kMallocPrologue, sizeof(kMallocPrologue)) != 0 ||
        std::memcmp(fnMalloc + 0x7Fu, kMallocBit0Clear, sizeof(kMallocBit0Clear)) != 0 ||
        std::memcmp(fnGetSize, kGetSizePrologue, sizeof(kGetSizePrologue)) != 0 ||
        std::memcmp(fnFree, kFreePrologue, sizeof(kFreePrologue)) != 0) {
        if (logFn) logFn("memory_opt: prologue/invariant mismatch on Memory.dll; refusing to hook");
        return false;
    }

    // Resolve exact main thread ID that stock Memory.dll compares against in bf_free.
    g_mainTid = GetCurrentThreadId();
    if (fnFree[0x35u] == 0x3Bu && fnFree[0x36u] == 0x05u) {
        const DWORD* pMainTid = nullptr;
        std::memcpy(&pMainTid, fnFree + 0x37u, sizeof(pMainTid));
        if (pMainTid && isReadable(pMainTid, sizeof(DWORD)) && *pMainTid != 0u) {
            g_mainTid = *pMainTid;
        }
    }

    if (!g_alloc.init()) {
        if (logFn) logFn("memory_opt: failed initializing Win32 LFH heap / TLS slot");
        return false;
    }

    // Build executable trampoline page for the 2 original functions invoked on legacy blocks.
    uint8_t* stubPage = nullptr;
    size_t stubUsed = 0u;
    uint8_t* trampFree = allocExecStub(stubPage, stubUsed, 9u + 5u);
    uint8_t* trampGetSize = allocExecStub(stubPage, stubUsed, 6u + 5u);
    if (!trampFree || !trampGetSize) {
        if (stubPage) VirtualFree(stubPage, 0, MEM_RELEASE);
        if (logFn) logFn("memory_opt: failed allocating trampoline stub page");
        return false;
    }

    std::memcpy(trampFree, kFreePrologue, 9u);
    writeRel32Instr(trampFree + 9u, 0xE9u, 5u, fnFree + 9u);

    std::memcpy(trampGetSize, kGetSizePrologue, 6u);
    writeRel32Instr(trampGetSize + 6u, 0xE9u, 5u, fnGetSize + 6u);

    FlushInstructionCache(GetCurrentProcess(), stubPage, 4096u);
    protectExecStubReadOnly(stubPage, 4096u);

    g_origBfFree = reinterpret_cast<FnBfFree>(trampFree);
    g_origGetSize = reinterpret_cast<FnGetSizeOfAllocation>(trampGetSize);

    // Pin pr_opti.dll in memory so late static destructors in PRBF2.exe / RendDX9.dll
    // can safely call our hooked bf_free all the way through OS process teardown.
    HMODULE pinnedMod = nullptr;
    const LPCSTR pinAddr = selfMod
        ? reinterpret_cast<LPCSTR>(selfMod)
        : reinterpret_cast<LPCSTR>(&hookBfFree);
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                            pinAddr, &pinnedMod)) {
        if (logFn) {
            logFn("memory_opt: GetModuleHandleExA(PIN) failed (err=%lu); refusing to hook",
                  static_cast<unsigned long>(GetLastError()));
        }
        VirtualFree(stubPage, 0, MEM_RELEASE);
        return false;
    }

    // Prepare 8-byte atomic JMP patches.
    // For bf_free / bf_malloc (9B prologue), byte 8 sits after the unconditional JMP
    // and is unreachable; leaving it alone avoids any partial-instruction hazard.
    // For getSizeOfAllocation (6B prologue), bytes 6..7 (85 C0) are preserved verbatim.
    auto makeRel32 = [](const uint8_t* site, const void* target) -> int32_t {
        return static_cast<int32_t>(
            static_cast<intptr_t>(reinterpret_cast<uintptr_t>(target)) -
            static_cast<intptr_t>(reinterpret_cast<uintptr_t>(site + 5u)));
    };

    uint8_t freePatch[8] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90 };
    const int32_t freeRel = makeRel32(fnFree, reinterpret_cast<const void*>(&hookBfFree));
    std::memcpy(freePatch + 1, &freeRel, 4u);

    uint8_t getSizePatch[8] = { 0xE9, 0, 0, 0, 0, 0x90, 0x85, 0xC0 };
    const int32_t getSizeRel = makeRel32(fnGetSize, reinterpret_cast<const void*>(&hookGetSizeOfAllocation));
    std::memcpy(getSizePatch + 1, &getSizeRel, 4u);

    uint8_t mallocPatch[8] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90 };
    const int32_t mallocRel = makeRel32(fnMalloc, reinterpret_cast<const void*>(&hookBfMalloc));
    std::memcpy(mallocPatch + 1, &mallocRel, 4u);

    // CRITICAL ORDER: hook bf_free and getSizeOfAllocation BEFORE bf_malloc so no
    // post-hook allocation (bit 0 == 1) can ever reach unhooked stock bf_free/getSize.
    if (!patchAtomic8Jump(fnFree, kFreePrologue, freePatch, logFn, "Memory.dll!bf_free")) {
        g_origBfFree = nullptr;
        g_origGetSize = nullptr;
        VirtualFree(stubPage, 0, MEM_RELEASE);
        return false;
    }
    if (!patchAtomic8Jump(fnGetSize, kGetSizePrologue, getSizePatch, logFn, "Memory.dll!getSizeOfAllocation")) {
        patchAtomic8Jump(fnFree, freePatch, kFreePrologue, logFn, "Memory.dll!bf_free rollback");
        // Keep g_orig* and the 4 KiB stubPage intact: sibling threads that already entered
        // hookBfFree may still be executing the trampoline after rollback.
        if (logFn) logFn("memory_opt: partial rollback retained trampoline page for in-flight threads");
        return false;
    }
    // Enable DLL_THREAD_DETACH cleanup right before publishing bf_malloc.
    g_hooksActive.store(true, std::memory_order_release);
    if (!patchAtomic8Jump(fnMalloc, kMallocPrologue, mallocPatch, logFn, "Memory.dll!bf_malloc")) {
        g_hooksActive.store(false, std::memory_order_release);
        patchAtomic8Jump(fnGetSize, getSizePatch, kGetSizePrologue,
                         logFn, "Memory.dll!getSizeOfAllocation rollback");
        patchAtomic8Jump(fnFree, freePatch, kFreePrologue,
                         logFn, "Memory.dll!bf_free rollback");
        // Keep g_orig* and the 4 KiB stubPage intact: sibling threads that already entered
        // hookBfFree/hookGetSizeOfAllocation may still be executing the trampolines.
        if (logFn) logFn("memory_opt: partial rollback retained trampoline page for in-flight threads");
        return false;
    }
    if (logFn) {
        logFn("memory_opt: integrated thread-safe TLS slab+LFH allocator into stock Memory.dll "
              "(malloc=%p free=%p getSize=%p mainTid=%lu tls=%lu)",
              fnMalloc, fnFree, fnGetSize,
              static_cast<unsigned long>(g_mainTid),
              static_cast<unsigned long>(g_alloc.tlsIndex()));
    }
    return true;
}

void onMemoryOptThreadDetach() noexcept {
    if (!g_hooksActive.load(std::memory_order_acquire)) return;
    g_alloc.detachThreadCache();
}

void drainMemoryOptDeferredFrees() noexcept {
    if (!g_hooksActive.load(std::memory_order_acquire)) return;
    if (GetCurrentThreadId() != g_mainTid) return;
    drainDeferredLegacyFreesOnMain();
}

void setMemoryOptReclaimEnabled(bool enabled) noexcept {
    g_alloc.setReclaimEnabled(enabled);
}

void flushCurrentThreadMemoryCache() noexcept {
    if (!g_hooksActive.load(std::memory_order_acquire)) return;
    g_alloc.flushCurrentThreadCache();
}

void reclaimEmptyMemorySlabs(bool forceAll) noexcept {
    if (!g_hooksActive.load(std::memory_order_acquire)) return;
    g_alloc.reclaimEmptySlabs(forceAll);
}

void logMemoryOptStats(LogFn logFn) {
    if (!logFn || !g_hooksActive.load(std::memory_order_acquire)) return;
    const uint64_t alloc = g_alloc.slabsAllocated();
    const uint64_t recl = g_alloc.slabsReclaimed();
    const uint64_t live = (alloc > recl) ? (alloc - recl) : 0u;
    const uint64_t peak = g_alloc.peakSlabs();
    const double freedMB = static_cast<double>(recl * static_cast<uint64_t>(slab::kSlabBytes)) / (1024.0 * 1024.0);
    logFn("memory_opt: active=1 slabs(alloc=%llu reclaimed=%llu live=%llu peak=%llu freedMB=%.2f) "
          "legacy_crt_free=%llu legacy_pool_free=%llu legacy_deferred=%llu legacy_drained=%llu pending=%u double_free_blocked=%llu",
          static_cast<unsigned long long>(alloc),
          static_cast<unsigned long long>(recl),
          static_cast<unsigned long long>(live),
          static_cast<unsigned long long>(peak),
          freedMB,
          static_cast<unsigned long long>(g_legacyCrtFrees.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_legacyPoolFrees.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_legacyDeferredEnq.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_legacyDeferredDrained.load(std::memory_order_relaxed)),
          static_cast<unsigned>(g_deferredPending.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_alloc.doubleFreesBlocked()));
}

} // namespace propti
