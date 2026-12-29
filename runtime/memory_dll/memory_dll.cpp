// Drop-in thread-safe replacement for retail BF2/PR Memory.dll (Phase 0).
//
// Exports the exact 32-symbol MSVC-mangled ABI via Memory.def.
// Small allocations (<= 1024 byte payload + 8-byte header) are served from
// per-thread lock-free TLS magazines backed by per-size-class central slab pools.
// Larger allocations go directly to a dedicated Win32 LFH heap.
//
// Any thread may freely allocate or deallocate blocks created on any other thread
// without locks on the fast path and without triggering retail's main-thread abort.

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>

namespace {

constexpr uint32_t kHeaderSize = 8;
constexpr uint32_t kHeapTag = 0x7FFFFFFFu;
constexpr uint32_t kFreedTagBit = 0x80000000u;
constexpr uint32_t kNumClasses = 10;
// Block sizes = exact power-of-two/stepped payloads (16, 32, 48, 64, 96, 128, 192, 256, 512, 1024) + 8B header.
constexpr uint32_t kClassBlockSizes[kNumClasses] = {
    24, 40, 56, 72, 104, 136, 200, 264, 520, 1032
};
constexpr uint32_t kClassMagazineCap[kNumClasses] = {
    128, 128, 128, 128, 64, 64, 64, 64, 32, 32
};
constexpr uint32_t kClassBatchCount[kNumClasses] = {
    64, 64, 64, 64, 32, 32, 32, 32, 16, 16
};
constexpr uint32_t kMaxSmallTotal = kClassBlockSizes[kNumClasses - 1];
constexpr uint32_t kMaxSmallPayload = kMaxSmallTotal - kHeaderSize;
static_assert(kMaxSmallPayload == 1024, "Slab classes must cover up to 1024B payload");

constexpr uint32_t kSlabBytes = 64 * 1024; // 64 KiB VirtualAlloc slabs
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
    if (payload <= 16u)  return 0;
    if (payload <= 32u)  return 1;
    if (payload <= 48u)  return 2;
    if (payload <= 64u)  return 3;
    if (payload <= 96u)  return 4;
    if (payload <= 128u) return 5;
    if (payload <= 192u) return 6;
    if (payload <= 256u) return 7;
    if (payload <= 512u) return 8;
    return 9;
}

struct SizeClassLut {
    uint8_t entries[kLutSize]{};
    constexpr SizeClassLut() {
        for (uint32_t i = 0; i < kLutSize; ++i) {
            const uint32_t p = (i == 0) ? 1u : (i * 16u);
            entries[i] = computeClassForPayload(p);
        }
    }
};
constexpr SizeClassLut kSizeClassLut{};

// Keep classTag at +4 so FreeNode::next at raw + 0 never clobbers the freed-state bit.
struct BlockHeader {
    uint32_t reqSize;  // original requested size (>= 1), at raw + 0
    uint32_t classTag; // 0..kNumClasses-1 for slab, kHeapTag for HeapAlloc; bit 31 = freed sentinel
};
static_assert(sizeof(BlockHeader) == kHeaderSize, "BlockHeader must be 8 bytes");
static_assert(offsetof(BlockHeader, classTag) == 4u, "classTag must sit at raw + 4");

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

// Hot read-only globals (written once during process attach)
alignas(64) HANDLE g_heap = nullptr;
DWORD g_tlsIdx = TLS_OUT_OF_INDEXES;
std::atomic<bool> g_initialized{false};
static_assert(TLS_OUT_OF_INDEXES >= 64u, "TLS_OUT_OF_INDEXES must be >= 64");

CentralPool g_central[kNumClasses];

// Cold / write-mostly globals (isolated from hot read-only line)
alignas(64) std::atomic<uint32_t> g_maxAllocSize{0x1000000u};

// Named resource counters (matching retail's 16-slot table, guarded by SRWLOCK)
struct ResourceSlot {
    char name[64];
    int numAllocs;
    int peakNumAllocs;
    int bytes;
    int peakBytes;
    int minBlock;
    int maxBlock;
};

SRWLOCK g_resLock = SRWLOCK_INIT;
ResourceSlot g_resSlots[16] = {};
int g_resCount = 0;

char g_statusBuf[128] = "Memory.dll Ver:1.01 (pr_opti thread-safe slab)\n";
const char* kNotActive = "no active in final build";

inline uint32_t payloadToClass(uint32_t payload) {
    return kSizeClassLut.entries[(payload + 15u) >> 4];
}

inline ThreadCache* detachedSentinel() noexcept {
    return reinterpret_cast<ThreadCache*>(static_cast<uintptr_t>(1u));
}

inline bool isValidThreadCache(const ThreadCache* tc) noexcept {
    return reinterpret_cast<uintptr_t>(tc) > 1u;
}

inline void* fastTlsGetValue(DWORD idx) {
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

void ensureInit() {
    if (g_initialized.load(std::memory_order_acquire)) return;
    DWORD lastErr = GetLastError();
    // Note: DllMain(DLL_PROCESS_ATTACH) runs single-threaded before any importer runs,
    // so this is a safe fallback only if called extraordinarily early.
    if (!g_heap) {
        HANDLE h = HeapCreate(0, 0, 0);
        if (h) {
            ULONG lfh = 2;
            HeapSetInformation(h, HeapCompatibilityInformation, &lfh, sizeof(lfh));
            g_heap = h;
        } else {
            g_heap = GetProcessHeap();
        }
    }
    if (g_tlsIdx == TLS_OUT_OF_INDEXES) {
        g_tlsIdx = TlsAlloc();
    }
    g_initialized.store(true, std::memory_order_release);
    SetLastError(lastErr);
}

ThreadCache* allocThreadCache() {
    if (!g_heap) return nullptr;
    constexpr SIZE_T allocSize = sizeof(ThreadCache) + 63u;
    void* raw = HeapAlloc(g_heap, HEAP_ZERO_MEMORY, allocSize);
    if (!raw) return nullptr;
    const uintptr_t addr = (reinterpret_cast<uintptr_t>(raw) + 63u) & ~static_cast<uintptr_t>(63u);
    auto* tc = reinterpret_cast<ThreadCache*>(addr);
    tc->rawAlloc = raw;
    return tc;
}

ThreadCache* getThreadCacheSlow() {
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

inline ThreadCache* getThreadCache() {
    if (__builtin_expect(g_tlsIdx < 64u, 1)) {
        auto* tc = static_cast<ThreadCache*>(fastTlsGetValue(g_tlsIdx));
        if (__builtin_expect(isValidThreadCache(tc), 1)) return tc;
        if (tc == detachedSentinel()) return nullptr;
    } else if (g_tlsIdx == TLS_OUT_OF_INDEXES) {
        return nullptr;
    }
    return getThreadCacheSlow();
}

void reclaimEmptySlabsForClass(uint32_t cls, uint32_t keepEmpty) noexcept;

FreeNode* carveSlabUnlocked(uint32_t cls, SlabHeader*& outSlab, uint32_t& outCount) {
    const uint32_t blockSize = kClassBlockSizes[cls];
    DWORD lastErr = GetLastError();
    void* mem = VirtualAlloc(nullptr, kSlabBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (__builtin_expect(!mem, 0)) {
        // Emergency OOM reclaim: release all parked empty slabs across all 10 classes and retry once.
        for (uint32_t c = 0u; c < kNumClasses; ++c) {
            reclaimEmptySlabsForClass(c, /*keepEmpty=*/0u);
        }
        mem = VirtualAlloc(nullptr, kSlabBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    }
    if (!mem) {
        SetLastError(lastErr);
        outSlab = nullptr;
        outCount = 0;
        return nullptr;
    }
    if ((reinterpret_cast<uintptr_t>(mem) & kSlabMask) != 0u) {
        VirtualFree(mem, 0, MEM_RELEASE);
        SetLastError(lastErr);
        outSlab = nullptr;
        outCount = 0;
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
    // Link ascending so consecutive pops walk forward in memory (cache-friendly).
    for (uint32_t i = 0; i + 1 < numBlocks; ++i) {
        auto* node = reinterpret_cast<FreeNode*>(base + i * blockSize);
        node->next = reinterpret_cast<FreeNode*>(base + (i + 1) * blockSize);
    }
    auto* tail = reinterpret_cast<FreeNode*>(base + (numBlocks - 1) * blockSize);
    tail->next = nullptr;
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

void reclaimEmptySlabsForClass(uint32_t cls, uint32_t keepEmpty) noexcept {
    if (cls >= kNumClasses) return;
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
        if (victimCount < kMaxBatch) break;
    }
}

inline uint32_t splitBatch(FreeNode* start, uint32_t maxCount, FreeNode*& outTail, FreeNode*& outRest) {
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

void* allocFromCentral(uint32_t cls, ThreadCache* tc) {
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

    // Carve outside the central lock to avoid holding the SRWLOCK across VirtualAlloc.
    SlabHeader* slab = nullptr;
    uint32_t numBlocks = 0;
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

void flushToCentral(uint32_t cls, ThreadCache* tc, uint32_t countToFlush, bool allowAutoReclaim = true) {
    ThreadCache::Mag& mag = tc->mags[cls];
    if (countToFlush == 0 || !mag.head) return;
    FreeNode* batchHead = mag.head;
    FreeNode* batchTail = batchHead;
    uint32_t moved = 1;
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
    if (allowAutoReclaim && pool.emptySlabCount > kAutoReclaimHighWater) {
        shouldReclaim = true;
    }
    ReleaseSRWLockExclusive(&pool.lock);

    if (shouldReclaim) {
        reclaimEmptySlabsForClass(cls, kAutoReclaimKeepEmpty);
    }
}

void detachThreadCache() {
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
    for (uint32_t cls = 0; cls < kNumClasses; ++cls) {
        if (tc->mags[cls].count > 0) {
            flushToCentral(cls, tc, tc->mags[cls].count, /*allowAutoReclaim=*/false);
        }
    }
    if (g_heap) {
        HeapFree(g_heap, 0, tc->rawAlloc ? tc->rawAlloc : tc);
    }
    SetLastError(lastErr);
}

bool stricmpAscii(const char* a, const char* b) {
    if (!a || !b) return a == b;
    while (*a && *b) {
        if (std::tolower(static_cast<unsigned char>(*a)) !=
            std::tolower(static_cast<unsigned char>(*b))) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == *b;
}

int resolveResourceSlotLocked(int& id, const char* name) {
    if (id >= 0 && id < g_resCount) return id;
    if (!name) return -1;
    for (int i = 0; i < g_resCount; ++i) {
        if (stricmpAscii(g_resSlots[i].name, name)) {
            id = i;
            return i;
        }
    }
    if (g_resCount >= 16) return -1;
    int slot = g_resCount++;
    std::memset(&g_resSlots[slot], 0, sizeof(ResourceSlot));
    std::strncpy(g_resSlots[slot].name, name, sizeof(g_resSlots[slot].name) - 1);
    id = slot;
    return slot;
}

} // namespace

#pragma GCC visibility push(default)
extern "C" {

void* __cdecl mem_bf_malloc(unsigned int size, int /*unused*/) {
    if (!g_initialized.load(std::memory_order_acquire)) ensureInit();
    if (size == 0) size = 1;

    if (size <= kMaxSmallPayload) {
        uint32_t cls = payloadToClass(size);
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
            hdr->classTag = cls;
            hdr->reqSize = size;
            return static_cast<char*>(raw) + kHeaderSize;
        }
    }

    if (size > std::numeric_limits<uint32_t>::max() - kHeaderSize) return nullptr;

    // Large allocation (or VirtualAlloc fallback) -> dedicated LFH Win32 heap
    if (!g_heap) return nullptr;
    DWORD lastErr = GetLastError();
    void* raw = HeapAlloc(g_heap, 0, static_cast<SIZE_T>(size) + kHeaderSize);
    SetLastError(lastErr);
    if (!raw) return nullptr;
    auto* hdr = static_cast<BlockHeader*>(raw);
    hdr->classTag = kHeapTag;
    hdr->reqSize = size;
    return static_cast<char*>(raw) + kHeaderSize;
}

void __cdecl mem_bf_free(void* p) {
    if (!p) return;
    char* raw = static_cast<char*>(p) - kHeaderSize;
    auto* hdr = reinterpret_cast<BlockHeader*>(raw);
    uint32_t tag = hdr->classTag;

    if (__builtin_expect((tag & kFreedTagBit) != 0u, 0)) return; // double-free guard

    if (tag < kNumClasses) {
        hdr->classTag = tag | kFreedTagBit;
        ThreadCache* tc = nullptr;
        if (__builtin_expect(g_tlsIdx < 64u, 1)) {
            tc = static_cast<ThreadCache*>(fastTlsGetValue(g_tlsIdx));
        } else if (g_tlsIdx != TLS_OUT_OF_INDEXES) {
            DWORD lastErr = GetLastError();
            tc = static_cast<ThreadCache*>(TlsGetValue(g_tlsIdx));
            SetLastError(lastErr);
        }
        if (__builtin_expect(isValidThreadCache(tc), 1)) {
            ThreadCache::Mag& mag = tc->mags[tag];
            auto* node = reinterpret_cast<FreeNode*>(raw);
            node->next = mag.head;
            mag.head = node;
            mag.count++;
            if (mag.count > kClassMagazineCap[tag]) {
                flushToCentral(tag, tc, kClassBatchCount[tag]);
            }
            return;
        }
        // Fallback if TLS unavailable or thread detached: return straight to central pool
        CentralPool& pool = g_central[tag];
        auto* node = reinterpret_cast<FreeNode*>(raw);
        AcquireSRWLockExclusive(&pool.lock);
        returnNodeToSlabLocked(pool, node);
        ReleaseSRWLockExclusive(&pool.lock);
        return;
    }

    if (tag != kHeapTag || !g_heap) return;
    hdr->classTag = tag | kFreedTagBit;
    DWORD lastErr = GetLastError();
    HeapFree(g_heap, 0, raw);
    SetLastError(lastErr);
}

int __cdecl mem_getSizeOfAllocation(void* p) {
    if (!p) return 0;
    auto* hdr = reinterpret_cast<BlockHeader*>(static_cast<char*>(p) - kHeaderSize);
    return static_cast<int>(hdr->reqSize);
}

void __cdecl mem_set_max_alloc_size(unsigned int size) {
    g_maxAllocSize.store(size, std::memory_order_relaxed);
}

unsigned int __cdecl mem_get_max_alloc_size() {
    return g_maxAllocSize.load(std::memory_order_relaxed);
}

void __cdecl mem_reset_max_alloc_size() {
    g_maxAllocSize.store(0x1000000u, std::memory_order_relaxed);
}

void __cdecl mem_register_err_callback(void (* /*callback*/)(bool, const char*)) {}

char* __cdecl mem_getStatus(const char* /*unused*/) {
    return g_statusBuf;
}

int __cdecl mem_get_total_bytes_allocated() { return 0; }
long long __cdecl mem_get_accumulated_bytes_allocated() { return 0; }
int __cdecl mem_get_total_allocation_call_count() { return 0; }
int __cdecl mem_get_accumulated_allocation_call_count() { return 0; }

void __cdecl mem_get_callstack_debug_str(char* buffer, int /*size*/, int /*depth*/) {
    if (buffer) std::strcpy(buffer, "Only available in DEBUG builds");
}

unsigned int __cdecl mem_histogramCurrentUsedMemory() { return 0; }
unsigned int __cdecl mem_histogramPeakUsedMemory() { return 0; }
void __cdecl mem_histogramDumpToFile(const char* /*fileName*/) {}
void __cdecl mem_histogramClearPeaks() {}
void __cdecl mem_histogramClearCurrent() {}

int __cdecl mem_addMemoryName(const char* /*name*/) { return 0; }
void __cdecl mem_startMemoryTrace(int& /*id*/, const char* /*name*/) {}
void __cdecl mem_endMemoryTrace(int /*id*/) {}
void __cdecl mem_memoryTraceReset() {}
const char* __cdecl mem_memoryTraceReport() { return "use_traceIdentifiers not enabled"; }
void __cdecl mem_memoryTraceReportToFile(const char* /*fileName*/) {}
void __cdecl mem_nextVisualFrame() {}
void __cdecl mem_nextPhysicFrame() {}
const char* __cdecl mem_dump_allocations_to_file(const char* /*fileName*/, int /*includeAll*/) { return kNotActive; }
const char* __cdecl mem_dump_active_allocations_to_file(const char* /*fileName*/) { return kNotActive; }
void __cdecl mem_memory_update_modules(const char* /*unused*/) {}
void __cdecl mem_set_all_allocations_to_zero() {}

void __cdecl mem_resourceTraceAllocate(int& id, const char* name, int size) {
    AcquireSRWLockExclusive(&g_resLock);
    int slot = resolveResourceSlotLocked(id, name);
    if (slot >= 0) {
        ResourceSlot& s = g_resSlots[slot];
        ++s.numAllocs;
        if (s.numAllocs > s.peakNumAllocs) s.peakNumAllocs = s.numAllocs;
        if (size > 0) {
            s.bytes += size;
            if (size < s.minBlock || s.peakBytes == 0) s.minBlock = size;
            if (size > s.maxBlock) s.maxBlock = size;
            if (s.bytes > s.peakBytes) s.peakBytes = s.bytes;
        }
    }
    ReleaseSRWLockExclusive(&g_resLock);
}

void __cdecl mem_resourceTraceFree(int& id, const char* name, int size) {
    AcquireSRWLockExclusive(&g_resLock);
    int slot = resolveResourceSlotLocked(id, name);
    if (slot >= 0) {
        ResourceSlot& s = g_resSlots[slot];
        --s.numAllocs;
        s.bytes -= size;
    }
    ReleaseSRWLockExclusive(&g_resLock);
}

} // extern "C"
#pragma GCC visibility pop

BOOL WINAPI DllMain(HINSTANCE /*hinstDLL*/, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    switch (fdwReason) {
    case DLL_PROCESS_ATTACH:
        ensureInit();
        break;
    case DLL_THREAD_DETACH:
        detachThreadCache();
        break;
    case DLL_PROCESS_DETACH:
        // Intentionally leave slabs/heap to OS teardown so late static destructors
        // in PRBF2.exe / RendDX9.dll can still safely call bf_free during process exit.
        break;
    }
    return TRUE;
}
