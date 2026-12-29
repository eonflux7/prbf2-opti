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

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>

namespace propti {
namespace {

constexpr uint32_t kHeaderSize = 8u;
constexpr uint32_t kHeapTag = 0x7FFFFFFFu;
constexpr uint32_t kFreedTagBit = 0x80000000u;
constexpr uint32_t kNumClasses = 10u;
// Block sizes = payloads (16, 32, 48, 64, 96, 128, 192, 256, 512, 1024) + 8B header.
// Every block size is a multiple of 8 bytes, so all returned pointers are 8-byte aligned.
constexpr uint32_t kClassBlockSizes[kNumClasses] = {
    24u, 40u, 56u, 72u, 104u, 136u, 200u, 264u, 520u, 1032u
};
constexpr uint32_t kClassMagazineCap[kNumClasses] = {
    128u, 128u, 128u, 128u, 64u, 64u, 64u, 64u, 32u, 32u
};
constexpr uint32_t kClassBatchCount[kNumClasses] = {
    64u, 64u, 64u, 64u, 32u, 32u, 32u, 32u, 16u, 16u
};
constexpr uint32_t kMaxSmallTotal = kClassBlockSizes[kNumClasses - 1];
constexpr uint32_t kMaxSmallPayload = kMaxSmallTotal - kHeaderSize;
static_assert(kMaxSmallPayload == 1024u, "Slab classes must cover up to 1024B payload");

constexpr uint32_t kSlabBytes = 64u * 1024u; // 64 KiB VirtualAlloc slabs
constexpr uint32_t kSlabMask = kSlabBytes - 1u;
constexpr uint32_t kSlabMagic = 0x534C4142u;        // 'SLAB'
constexpr uint32_t kSlabReclaimMagic = 0x46524545u; // 'FREE'
constexpr uint32_t kAutoReclaimHighWater = 16u;
constexpr uint32_t kAutoReclaimKeepEmpty = 8u;
constexpr uint32_t kLutSize = (kMaxSmallPayload + 15u) / 16u + 1u; // 65

constexpr uint8_t kSlabStateFull = 0u;
constexpr uint8_t kSlabStatePartial = 1u;
constexpr uint8_t kSlabStateEmpty = 2u;

struct FreeNode {
    FreeNode* next;
};

struct SlabHeader {
    uint32_t magic;
    uint32_t cls;
    uint32_t capacity;
    uint32_t freeCount; // number of blocks currently residing in this slab's freeHead list
    FreeNode* freeHead;
    SlabHeader* prev;
    SlabHeader* next;
    uint8_t listState;  // 0 = full, 1 = partial (on pool.partialHead), 2 = empty (on pool.emptyHead)
    uint8_t pad[3];
};
static_assert(sizeof(SlabHeader) == 32u, "SlabHeader must be 32 bytes for 8B block alignment");

inline SlabHeader* slabOf(void* node) noexcept {
    return reinterpret_cast<SlabHeader*>(reinterpret_cast<uintptr_t>(node) & ~static_cast<uintptr_t>(kSlabMask));
}

constexpr uint8_t computeClassForPayload(uint32_t payload) {
    if (payload <= 16u)  return 0u;
    if (payload <= 32u)  return 1u;
    if (payload <= 48u)  return 2u;
    if (payload <= 64u)  return 3u;
    if (payload <= 96u)  return 4u;
    if (payload <= 128u) return 5u;
    if (payload <= 192u) return 6u;
    if (payload <= 256u) return 7u;
    if (payload <= 512u) return 8u;
    return 9u;
}

struct SizeClassLut {
    uint8_t entries[kLutSize]{};
    constexpr SizeClassLut() {
        for (uint32_t i = 0; i < kLutSize; ++i) {
            const uint32_t p = (i == 0u) ? 1u : (i * 16u);
            entries[i] = computeClassForPayload(p);
        }
    }
};
constexpr SizeClassLut kSizeClassLut{};

// NOTE: classTag MUST remain at offset +4 (i.e. ptr - 4) so bit 0 is checked
// before ever touching reqSize at ptr - 8 (stock Memory.dll headers are 4 bytes),
// and so FreeNode::next at raw + 0 never clobbers the freed-state bit in classTag.
struct BlockHeader {
    uint32_t reqSize;  // original requested size (>= 1), at ptr - 8
    uint32_t classTag; // bit 0 ALWAYS 1; bit 31 = freed sentinel; live: (cls<<1)|1 or kHeapTag
};
static_assert(sizeof(BlockHeader) == kHeaderSize, "BlockHeader must be 8 bytes");
static_assert(offsetof(BlockHeader, classTag) == 4u, "classTag must sit at ptr - 4");

struct alignas(64) CentralPool {
    SRWLOCK lock = SRWLOCK_INIT;
    SlabHeader* partialHead = nullptr;
    SlabHeader* emptyHead = nullptr;
    uint32_t partialSlabCount = 0u;
    uint32_t emptySlabCount = 0u;
};

struct alignas(64) ThreadCache {
    struct Mag {
        FreeNode* head;
        uint32_t count;
    };
    Mag mags[kNumClasses] = {};
    void* rawAlloc = nullptr;
};

using FnBfMalloc = void* (__cdecl *)(unsigned int, int);
using FnBfFree = void (__cdecl *)(void*);
using FnGetSizeOfAllocation = int (__cdecl *)(void*);

// Hot read-only globals (written once during hook installation)
alignas(64) HANDLE g_heap = nullptr;
DWORD g_tlsIdx = TLS_OUT_OF_INDEXES;
DWORD g_mainTid = 0u;
FnBfMalloc g_origBfMalloc = nullptr;
FnBfFree g_origBfFree = nullptr;
FnGetSizeOfAllocation g_origGetSize = nullptr;
std::atomic<bool> g_hooksActive{false};
std::atomic<bool> g_reclaimEnabled{true};
static_assert(TLS_OUT_OF_INDEXES >= 64u, "TLS_OUT_OF_INDEXES must be >= 64");

CentralPool g_central[kNumClasses];

// Deferred free list for rare worker-thread frees of pre-hook ChunkPools blocks.
alignas(64) SRWLOCK g_deferredLock = SRWLOCK_INIT;
void** g_deferredBuf = nullptr;
uint32_t g_deferredLen = 0u;
uint32_t g_deferredCap = 0u;
std::atomic<uint32_t> g_deferredPending{0u};

// Write-mostly diagnostics counters (isolated from hot read-only globals)
alignas(64) std::atomic<uint64_t> g_slabsAllocated{0u};
std::atomic<uint64_t> g_slabsReclaimed{0u};
std::atomic<uint64_t> g_peakSlabs{0u};
std::atomic<uint64_t> g_legacyCrtFrees{0u};
std::atomic<uint64_t> g_legacyPoolFrees{0u};
std::atomic<uint64_t> g_legacyDeferredEnq{0u};
std::atomic<uint64_t> g_legacyDeferredDrained{0u};
std::atomic<uint64_t> g_doubleFreesBlocked{0u};

inline uint32_t payloadToClass(uint32_t payload) noexcept {
    return kSizeClassLut.entries[(payload + 15u) >> 4u];
}

inline ThreadCache* detachedSentinel() noexcept {
    return reinterpret_cast<ThreadCache*>(static_cast<uintptr_t>(1u));
}

inline bool isValidThreadCache(const ThreadCache* tc) noexcept {
    return reinterpret_cast<uintptr_t>(tc) > 1u;
}

inline void* fastTlsGetValue(DWORD idx) noexcept {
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

bool initAllocatorState() {
    if (!g_heap) {
        HANDLE h = HeapCreate(0, 0, 0);
        if (h) {
            ULONG lfh = 2u;
            HeapSetInformation(h, HeapCompatibilityInformation, &lfh, sizeof(lfh));
            g_heap = h;
        } else {
            g_heap = GetProcessHeap();
        }
    }
    if (!g_heap) return false;
    if (g_tlsIdx == TLS_OUT_OF_INDEXES) {
        g_tlsIdx = TlsAlloc();
        if (g_tlsIdx == TLS_OUT_OF_INDEXES) return false;
    }
    return true;
}

ThreadCache* allocThreadCache() noexcept {
    if (!g_heap) return nullptr;
    constexpr SIZE_T allocSize = sizeof(ThreadCache) + 63u;
    void* raw = HeapAlloc(g_heap, HEAP_ZERO_MEMORY, allocSize);
    if (!raw) return nullptr;
    const uintptr_t addr = (reinterpret_cast<uintptr_t>(raw) + 63u) & ~static_cast<uintptr_t>(63u);
    auto* tc = reinterpret_cast<ThreadCache*>(addr);
    tc->rawAlloc = raw;
    return tc;
}

ThreadCache* getThreadCacheSlow() noexcept {
    DWORD lastErr = GetLastError();
    auto* tc = static_cast<ThreadCache*>(TlsGetValue(g_tlsIdx));
    if (tc == detachedSentinel()) {
        SetLastError(lastErr);
        return nullptr;
    }
    if (!tc && g_heap) {
        tc = allocThreadCache();
        if (tc) {
            TlsSetValue(g_tlsIdx, tc);
        }
    }
    SetLastError(lastErr);
    return tc;
}

inline ThreadCache* getThreadCache() noexcept {
    if (__builtin_expect(g_tlsIdx < 64u, 1)) {
        auto* tc = static_cast<ThreadCache*>(fastTlsGetValue(g_tlsIdx));
        if (__builtin_expect(isValidThreadCache(tc), 1)) return tc;
        if (tc == detachedSentinel()) return nullptr;
    } else if (g_tlsIdx == TLS_OUT_OF_INDEXES) {
        return nullptr;
    }
    return getThreadCacheSlow();
}

void reclaimEmptySlabsForClass(uint32_t cls, uint32_t keepEmpty, bool force = false) noexcept;

FreeNode* carveSlabUnlocked(uint32_t cls, SlabHeader*& outSlab, uint32_t& outCount) noexcept {
    const uint32_t blockSize = kClassBlockSizes[cls];
    DWORD lastErr = GetLastError();
    void* mem = VirtualAlloc(nullptr, kSlabBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (__builtin_expect(!mem, 0)) {
        // Emergency OOM reclaim: release all parked empty slabs across all 10 classes and retry once.
        for (uint32_t c = 0u; c < kNumClasses; ++c) {
            reclaimEmptySlabsForClass(c, /*keepEmpty=*/0u, /*force=*/true);
        }
        mem = VirtualAlloc(nullptr, kSlabBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    if (!mem) {
        SetLastError(lastErr);
        outSlab = nullptr;
        outCount = 0u;
        return nullptr;
    }
    if ((reinterpret_cast<uintptr_t>(mem) & kSlabMask) != 0u) {
        VirtualFree(mem, 0, MEM_RELEASE);
        SetLastError(lastErr);
        outSlab = nullptr;
        outCount = 0u;
        return nullptr;
    }
    SetLastError(lastErr);

    auto* slab = static_cast<SlabHeader*>(mem);
    const uint32_t numBlocks = (kSlabBytes - static_cast<uint32_t>(sizeof(SlabHeader))) / blockSize;
    slab->magic = kSlabMagic;
    slab->cls = cls;
    slab->capacity = numBlocks;
    slab->freeCount = 0u;
    slab->freeHead = nullptr;
    slab->prev = nullptr;
    slab->next = nullptr;
    slab->listState = kSlabStateFull;
    slab->pad[0] = 0u;
    slab->pad[1] = 0u;
    slab->pad[2] = 0u;

    char* base = static_cast<char*>(mem) + sizeof(SlabHeader);
    for (uint32_t i = 0; i + 1u < numBlocks; ++i) {
        auto* node = reinterpret_cast<FreeNode*>(base + i * blockSize);
        node->next = reinterpret_cast<FreeNode*>(base + (i + 1u) * blockSize);
    }
    auto* tail = reinterpret_cast<FreeNode*>(base + (numBlocks - 1u) * blockSize);
    tail->next = nullptr;

    const uint64_t alloc = g_slabsAllocated.fetch_add(1u, std::memory_order_relaxed) + 1u;
    const uint64_t recl = g_slabsReclaimed.load(std::memory_order_relaxed);
    const uint64_t live = (alloc > recl) ? (alloc - recl) : 0u;
    uint64_t prevPeak = g_peakSlabs.load(std::memory_order_relaxed);
    while (live > prevPeak &&
           !g_peakSlabs.compare_exchange_weak(prevPeak, live, std::memory_order_relaxed)) {
    }

    outSlab = slab;
    outCount = numBlocks;
    return reinterpret_cast<FreeNode*>(base);
}

inline void slabListPush(SlabHeader*& head, uint32_t& count, SlabHeader* s, uint8_t state) noexcept {
    s->prev = nullptr;
    s->next = head;
    if (head) head->prev = s;
    head = s;
    s->listState = state;
    ++count;
}

inline void slabListUnlink(SlabHeader*& head, uint32_t& count, SlabHeader* s) noexcept {
    if (s->prev) s->prev->next = s->next;
    else head = s->next;
    if (s->next) s->next->prev = s->prev;
    s->prev = nullptr;
    s->next = nullptr;
    if (count > 0u) --count;
}

inline void returnNodeToSlabLocked(CentralPool& pool, FreeNode* node) noexcept {
    SlabHeader* s = slabOf(node);
    if (__builtin_expect(s->magic != kSlabMagic, 0)) return;
    node->next = s->freeHead;
    s->freeHead = node;
    const uint32_t fc = ++s->freeCount;
    if (s->listState == kSlabStateFull) {
        if (__builtin_expect(fc == s->capacity, 0)) {
            slabListPush(pool.emptyHead, pool.emptySlabCount, s, kSlabStateEmpty);
        } else {
            slabListPush(pool.partialHead, pool.partialSlabCount, s, kSlabStatePartial);
        }
    } else if (s->listState == kSlabStatePartial && fc == s->capacity) {
        slabListUnlink(pool.partialHead, pool.partialSlabCount, s);
        slabListPush(pool.emptyHead, pool.emptySlabCount, s, kSlabStateEmpty);
    }
}

void reclaimEmptySlabsForClass(uint32_t cls, uint32_t keepEmpty, bool force) noexcept {
    if (cls >= kNumClasses) return;
    if (!force && !g_reclaimEnabled.load(std::memory_order_acquire)) return;

    CentralPool& pool = g_central[cls];
    constexpr uint32_t kMaxBatch = 32u;
    void* toFree[kMaxBatch];

    for (;;) {
        uint32_t victimCount = 0u;
        AcquireSRWLockExclusive(&pool.lock);
        while (pool.emptySlabCount > keepEmpty && pool.emptyHead && victimCount < kMaxBatch) {
            SlabHeader* s = pool.emptyHead;
            slabListUnlink(pool.emptyHead, pool.emptySlabCount, s);
            s->magic = kSlabReclaimMagic;
            s->listState = kSlabStateFull;
            toFree[victimCount++] = s;
        }
        ReleaseSRWLockExclusive(&pool.lock);

        if (victimCount == 0u) break;

        DWORD lastErr = GetLastError();
        for (uint32_t i = 0u; i < victimCount; ++i) {
            VirtualFree(toFree[i], 0, MEM_RELEASE);
        }
        SetLastError(lastErr);
        g_slabsReclaimed.fetch_add(victimCount, std::memory_order_relaxed);
        if (victimCount < kMaxBatch) break;
    }
}

inline uint32_t splitBatch(FreeNode* start, uint32_t maxCount, FreeNode*& outTail, FreeNode*& outRest) noexcept {
    FreeNode* tail = start;
    uint32_t taken = 1u;
    while (taken < maxCount && tail->next) {
        tail = tail->next;
        ++taken;
    }
    outTail = tail;
    outRest = tail->next;
    return taken;
}

void* allocFromCentral(uint32_t cls, ThreadCache* tc) noexcept {
    CentralPool& pool = g_central[cls];
    const uint32_t batchCount = kClassBatchCount[cls];

    AcquireSRWLockExclusive(&pool.lock);
    if (!pool.partialHead && pool.emptyHead) {
        SlabHeader* promoted = pool.emptyHead;
        slabListUnlink(pool.emptyHead, pool.emptySlabCount, promoted);
        slabListPush(pool.partialHead, pool.partialSlabCount, promoted, kSlabStatePartial);
    }
    SlabHeader* s = pool.partialHead;
    if (s && s->freeHead) {
        FreeNode* ret = s->freeHead;
        FreeNode* batchHead = nullptr;
        FreeNode* batchTail = nullptr;
        uint32_t batchTaken = 0u;
        if (tc && batchCount > 1u && ret->next) {
            batchHead = ret->next;
            FreeNode* rest = nullptr;
            batchTaken = splitBatch(batchHead, batchCount - 1u, batchTail, rest);
            s->freeHead = rest;
            s->freeCount -= (1u + batchTaken);
        } else {
            s->freeHead = ret->next;
            s->freeCount -= 1u;
        }
        if (s->freeCount == 0u) {
            slabListUnlink(pool.partialHead, pool.partialSlabCount, s);
            s->listState = kSlabStateFull;
        }
        ReleaseSRWLockExclusive(&pool.lock);

        if (batchHead) {
            ThreadCache::Mag& mag = tc->mags[cls];
            batchTail->next = mag.head;
            mag.head = batchHead;
            mag.count += batchTaken;
        }
        return ret;
    }
    ReleaseSRWLockExclusive(&pool.lock);

    SlabHeader* slab = nullptr;
    uint32_t numBlocks = 0u;
    FreeNode* slabHead = carveSlabUnlocked(cls, slab, numBlocks);
    if (!slabHead || !slab) return nullptr;

    FreeNode* ret = slabHead;
    FreeNode* cur = ret->next;
    uint32_t rem = numBlocks - 1u;

    if (tc && batchCount > 1u && cur) {
        FreeNode* batchHead = cur;
        FreeNode* batchTail = nullptr;
        FreeNode* rest = nullptr;
        const uint32_t batchTaken = splitBatch(batchHead, batchCount - 1u, batchTail, rest);
        cur = rest;
        rem -= batchTaken;
        ThreadCache::Mag& mag = tc->mags[cls];
        batchTail->next = mag.head;
        mag.head = batchHead;
        mag.count += batchTaken;
    }

    // Always register the slab with its remaining free list so future flushes track it.
    AcquireSRWLockExclusive(&pool.lock);
    slab->freeHead = cur;
    slab->freeCount = rem;
    slab->prev = nullptr;
    slab->next = nullptr;
    if (rem == 0u) {
        slab->listState = kSlabStateFull;
    } else if (rem == numBlocks) {
        slabListPush(pool.emptyHead, pool.emptySlabCount, slab, kSlabStateEmpty);
    } else {
        slabListPush(pool.partialHead, pool.partialSlabCount, slab, kSlabStatePartial);
    }
    ReleaseSRWLockExclusive(&pool.lock);
    return ret;
}

void flushToCentral(uint32_t cls, ThreadCache* tc, uint32_t countToFlush, bool allowAutoReclaim = true) noexcept {
    ThreadCache::Mag& mag = tc->mags[cls];
    if (countToFlush == 0u || !mag.head) return;
    FreeNode* batchHead = mag.head;
    FreeNode* batchTail = batchHead;
    uint32_t moved = 1u;
    while (moved < countToFlush && batchTail->next) {
        batchTail = batchTail->next;
        ++moved;
    }
    mag.head = batchTail->next;
    batchTail->next = nullptr;
    mag.count -= moved;

    CentralPool& pool = g_central[cls];
    bool shouldReclaim = false;
    AcquireSRWLockExclusive(&pool.lock);
    for (FreeNode* n = batchHead; n; ) {
        FreeNode* next = n->next;
        returnNodeToSlabLocked(pool, n);
        n = next;
    }
    if (allowAutoReclaim && g_reclaimEnabled.load(std::memory_order_relaxed) && pool.emptySlabCount > kAutoReclaimHighWater) {
        shouldReclaim = true;
    }
    ReleaseSRWLockExclusive(&pool.lock);

    if (shouldReclaim) {
        reclaimEmptySlabsForClass(cls, kAutoReclaimKeepEmpty);
    }
}

void detachThreadCache() noexcept {
    if (g_tlsIdx == TLS_OUT_OF_INDEXES) return;
    DWORD lastErr = GetLastError();
    auto* tc = static_cast<ThreadCache*>(TlsGetValue(g_tlsIdx));
    if (tc == detachedSentinel()) {
        SetLastError(lastErr);
        return;
    }
    TlsSetValue(g_tlsIdx, detachedSentinel());
    if (!tc) {
        SetLastError(lastErr);
        return;
    }
    for (uint32_t cls = 0u; cls < kNumClasses; ++cls) {
        if (tc->mags[cls].count > 0u) {
            flushToCentral(cls, tc, tc->mags[cls].count, /*allowAutoReclaim=*/false);
        }
    }
    if (g_heap) {
        HeapFree(g_heap, 0, tc->rawAlloc ? tc->rawAlloc : tc);
    }
    SetLastError(lastErr);
}

void enqueueDeferredLegacyFree(void* p) noexcept {
    DWORD lastErr = GetLastError();
    AcquireSRWLockExclusive(&g_deferredLock);
    if (g_deferredLen >= g_deferredCap) {
        const uint32_t newCap = (g_deferredCap == 0u) ? 64u : (g_deferredCap * 2u);
        void** newBuf = nullptr;
        if (g_heap) {
            if (g_deferredBuf) {
                newBuf = static_cast<void**>(HeapReAlloc(g_heap, 0, g_deferredBuf, newCap * sizeof(void*)));
            } else {
                newBuf = static_cast<void**>(HeapAlloc(g_heap, 0, newCap * sizeof(void*)));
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
    if (g_heap) {
        DWORD lastErr = GetLastError();
        HeapFree(g_heap, 0, batch);
        SetLastError(lastErr);
    }
}

// ---------------------------------------------------------------------------
// Detoured Memory.dll exports
// ---------------------------------------------------------------------------
PR_HOOK_ALIGN void* __cdecl hookBfMalloc(unsigned int size, int /*unused*/) {
    if (size == 0u) size = 1u;

    if (size <= kMaxSmallPayload) {
        const uint32_t cls = payloadToClass(size);
        ThreadCache* tc = getThreadCache();
        void* raw = nullptr;
        if (tc && tc->mags[cls].head) {
            ThreadCache::Mag& mag = tc->mags[cls];
            FreeNode* node = mag.head;
            mag.head = node->next;
            mag.count--;
            raw = node;
        } else {
            raw = allocFromCentral(cls, tc);
        }
        if (raw) {
            auto* hdr = static_cast<BlockHeader*>(raw);
            hdr->reqSize = size;
            hdr->classTag = (cls << 1u) | 1u; // bit 0 == 1 -> owned by runtime allocator
            return static_cast<char*>(raw) + kHeaderSize;
        }
    }

    if (size > std::numeric_limits<uint32_t>::max() - kHeaderSize) return nullptr;
    if (!g_heap) return nullptr;
    DWORD lastErr = GetLastError();
    void* raw = HeapAlloc(g_heap, 0, static_cast<SIZE_T>(size) + kHeaderSize);
    SetLastError(lastErr);
    if (!raw) return nullptr;
    auto* hdr = static_cast<BlockHeader*>(raw);
    hdr->reqSize = size;
    hdr->classTag = kHeapTag; // 0x7FFFFFFFu (bit 0 == 1, bit 31 == 0)
    return static_cast<char*>(raw) + kHeaderSize;
}

PR_HOOK_ALIGN void __cdecl hookBfFree(void* p) {
    if (!p) return;

    // Read only the 4-byte tag right before p first; safe for both 4B stock headers
    // and 8B post-hook headers.
    const uint32_t tag = reinterpret_cast<const uint32_t*>(p)[-1];
    if (__builtin_expect((tag & 1u) != 0u, 1)) {
        if (__builtin_expect((tag & kFreedTagBit) != 0u, 0)) {
            // Double-free guard: never push an already-freed block back onto a freelist
            // (which would silently alias two live allocations at the same address).
            g_doubleFreesBlocked.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        char* raw = static_cast<char*>(p) - kHeaderSize;
        if (__builtin_expect(tag != kHeapTag, 1)) {
            const uint32_t cls = tag >> 1u;
            if (__builtin_expect(cls >= kNumClasses, 0)) return;
            reinterpret_cast<BlockHeader*>(raw)->classTag = tag | kFreedTagBit;
            ThreadCache* tc = nullptr;
            if (__builtin_expect(g_tlsIdx < 64u, 1)) {
                tc = static_cast<ThreadCache*>(fastTlsGetValue(g_tlsIdx));
            } else if (g_tlsIdx != TLS_OUT_OF_INDEXES) {
                DWORD lastErr = GetLastError();
                tc = static_cast<ThreadCache*>(TlsGetValue(g_tlsIdx));
                SetLastError(lastErr);
            }
            if (__builtin_expect(isValidThreadCache(tc), 1)) {
                ThreadCache::Mag& mag = tc->mags[cls];
                auto* node = reinterpret_cast<FreeNode*>(raw);
                node->next = mag.head;
                mag.head = node;
                mag.count++;
                if (mag.count > kClassMagazineCap[cls]) {
                    flushToCentral(cls, tc, kClassBatchCount[cls]);
                }
                return;
            }
            CentralPool& pool = g_central[cls];
            auto* node = reinterpret_cast<FreeNode*>(raw);
            AcquireSRWLockExclusive(&pool.lock);
            returnNodeToSlabLocked(pool, node);
            ReleaseSRWLockExclusive(&pool.lock);
            return;
        }
        if (g_heap) {
            reinterpret_cast<BlockHeader*>(raw)->classTag = tag | kFreedTagBit;
            DWORD lastErr = GetLastError();
            HeapFree(g_heap, 0, raw);
            SetLastError(lastErr);
        }
        return;
    }

    // Legacy pre-hook stock Memory.dll allocation (bit 0 == 0).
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
    if (__builtin_expect((tag & 1u) != 0u, 1)) {
        const auto* hdr = reinterpret_cast<const BlockHeader*>(static_cast<const char*>(p) - kHeaderSize);
        return static_cast<int>(hdr->reqSize);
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

    if (!initAllocatorState()) {
        if (logFn) logFn("memory_opt: failed initializing Win32 LFH heap / TLS slot");
        return false;
    }

    // Build executable trampoline page for the 3 original functions.
    uint8_t* stubPage = nullptr;
    size_t stubUsed = 0u;
    uint8_t* trampFree = allocExecStub(stubPage, stubUsed, 9u + 5u);
    uint8_t* trampGetSize = allocExecStub(stubPage, stubUsed, 6u + 5u);
    uint8_t* trampMalloc = allocExecStub(stubPage, stubUsed, 9u + 5u);
    if (!trampFree || !trampGetSize || !trampMalloc) {
        if (stubPage) VirtualFree(stubPage, 0, MEM_RELEASE);
        if (logFn) logFn("memory_opt: failed allocating trampoline stub page");
        return false;
    }

    std::memcpy(trampFree, kFreePrologue, 9u);
    writeRel32Instr(trampFree + 9u, 0xE9u, 5u, fnFree + 9u);

    std::memcpy(trampGetSize, kGetSizePrologue, 6u);
    writeRel32Instr(trampGetSize + 6u, 0xE9u, 5u, fnGetSize + 6u);

    std::memcpy(trampMalloc, kMallocPrologue, 9u);
    writeRel32Instr(trampMalloc + 9u, 0xE9u, 5u, fnMalloc + 9u);

    FlushInstructionCache(GetCurrentProcess(), stubPage, 4096u);
    protectExecStubReadOnly(stubPage, 4096u);

    g_origBfFree = reinterpret_cast<FnBfFree>(trampFree);
    g_origGetSize = reinterpret_cast<FnGetSizeOfAllocation>(trampGetSize);
    g_origBfMalloc = reinterpret_cast<FnBfMalloc>(trampMalloc);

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
        g_origBfMalloc = nullptr;
        VirtualFree(stubPage, 0, MEM_RELEASE);
        return false;
    }
    if (!patchAtomic8Jump(fnGetSize, kGetSizePrologue, getSizePatch, logFn, "Memory.dll!getSizeOfAllocation")) {
        if (patchAtomic8Jump(fnFree, freePatch, kFreePrologue, logFn, "Memory.dll!bf_free rollback")) {
            g_origBfFree = nullptr;
            g_origGetSize = nullptr;
            g_origBfMalloc = nullptr;
            VirtualFree(stubPage, 0, MEM_RELEASE);
        }
        return false;
    }
    // Enable DLL_THREAD_DETACH cleanup right before publishing bf_malloc.
    g_hooksActive.store(true, std::memory_order_release);
    if (!patchAtomic8Jump(fnMalloc, kMallocPrologue, mallocPatch, logFn, "Memory.dll!bf_malloc")) {
        g_hooksActive.store(false, std::memory_order_release);
        const bool rbGetSize = patchAtomic8Jump(fnGetSize, getSizePatch, kGetSizePrologue,
                                                logFn, "Memory.dll!getSizeOfAllocation rollback");
        const bool rbFree = patchAtomic8Jump(fnFree, freePatch, kFreePrologue,
                                             logFn, "Memory.dll!bf_free rollback");
        if (rbGetSize && rbFree) {
            g_origBfFree = nullptr;
            g_origGetSize = nullptr;
            g_origBfMalloc = nullptr;
            VirtualFree(stubPage, 0, MEM_RELEASE);
        }
        return false;
    }
    if (logFn) {
        logFn("memory_opt: integrated thread-safe TLS slab+LFH allocator into stock Memory.dll "
              "(malloc=%p free=%p getSize=%p mainTid=%lu tls=%lu)",
              fnMalloc, fnFree, fnGetSize,
              static_cast<unsigned long>(g_mainTid),
              static_cast<unsigned long>(g_tlsIdx));
    }
    return true;
}

void onMemoryOptThreadDetach() noexcept {
    if (!g_hooksActive.load(std::memory_order_acquire)) return;
    detachThreadCache();
}

void drainMemoryOptDeferredFrees() noexcept {
    if (!g_hooksActive.load(std::memory_order_acquire)) return;
    if (GetCurrentThreadId() != g_mainTid) return;
    drainDeferredLegacyFreesOnMain();
}

void setMemoryOptReclaimEnabled(bool enabled) noexcept {
    g_reclaimEnabled.store(enabled, std::memory_order_release);
}

void flushCurrentThreadMemoryCache() noexcept {
    if (!g_hooksActive.load(std::memory_order_acquire)) return;
    if (g_tlsIdx == TLS_OUT_OF_INDEXES) return;
    DWORD lastErr = GetLastError();
    auto* tc = static_cast<ThreadCache*>(TlsGetValue(g_tlsIdx));
    if (isValidThreadCache(tc)) {
        for (uint32_t cls = 0u; cls < kNumClasses; ++cls) {
            if (tc->mags[cls].count > 0u) {
                flushToCentral(cls, tc, tc->mags[cls].count);
            }
        }
    }
    SetLastError(lastErr);
}

void reclaimEmptyMemorySlabs(bool forceAll) noexcept {
    if (!g_hooksActive.load(std::memory_order_acquire)) return;
    if (!g_reclaimEnabled.load(std::memory_order_acquire)) return;
    const uint32_t keepEmpty = forceAll ? 0u : kAutoReclaimKeepEmpty;
    for (uint32_t cls = 0u; cls < kNumClasses; ++cls) {
        reclaimEmptySlabsForClass(cls, keepEmpty);
    }
}

void logMemoryOptStats(LogFn logFn) {
    if (!logFn || !g_hooksActive.load(std::memory_order_acquire)) return;
    const uint64_t alloc = g_slabsAllocated.load(std::memory_order_relaxed);
    const uint64_t recl = g_slabsReclaimed.load(std::memory_order_relaxed);
    const uint64_t live = (alloc > recl) ? (alloc - recl) : 0u;
    const uint64_t peak = g_peakSlabs.load(std::memory_order_relaxed);
    const double freedMB = static_cast<double>(recl * static_cast<uint64_t>(kSlabBytes)) / (1024.0 * 1024.0);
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
          static_cast<unsigned long long>(g_doubleFreesBlocked.load(std::memory_order_relaxed)));
}

} // namespace propti
