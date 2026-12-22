// Drop-in thread-safe replacement for retail BF2/PR Memory.dll (Phase 0).
//
// Exports the exact 32-symbol MSVC-mangled ABI via Memory.def.
// Small allocations (<= 256 bytes total including 8-byte header) are served from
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

namespace {

constexpr uint32_t kHeaderSize = 8;
constexpr uint32_t kHeapTag = 0xFFFFFFFFu;
constexpr uint32_t kNumClasses = 9;
constexpr uint32_t kClassBlockSizes[kNumClasses] = {
    16, 32, 48, 64, 80, 96, 128, 192, 256
};
constexpr uint32_t kMaxSmallTotal = kClassBlockSizes[kNumClasses - 1];
constexpr uint32_t kMaxSmallPayload = kMaxSmallTotal - kHeaderSize;

constexpr uint32_t kSlabBytes = 64 * 1024; // 64 KiB VirtualAlloc slabs
constexpr uint32_t kMagazineCap = 64;
constexpr uint32_t kBatchCount = 32;

struct BlockHeader {
    uint32_t classTag; // 0..kNumClasses-1 for slab, kHeapTag for HeapAlloc
    uint32_t reqSize;  // original requested size (>= 1)
};
static_assert(sizeof(BlockHeader) == kHeaderSize, "BlockHeader must be 8 bytes");

struct FreeNode {
    FreeNode* next;
};

struct CentralPool {
    SRWLOCK lock = SRWLOCK_INIT;
    FreeNode* head = nullptr;
    uint32_t count = 0;
};

struct ThreadCache {
    FreeNode* heads[kNumClasses] = {};
    uint32_t counts[kNumClasses] = {};
};

HANDLE g_heap = nullptr;
DWORD g_tlsIdx = TLS_OUT_OF_INDEXES;
CentralPool g_central[kNumClasses];
std::atomic<uint32_t> g_maxAllocSize{0x1000000u};
std::atomic<bool> g_initialized{false};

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

inline uint32_t sizeToClass(uint32_t totalBytes) {
    // Fast lookup for totalBytes <= 256 (minimum 9 bytes -> class 0 = 16)
    if (totalBytes <= 16) return 0;
    if (totalBytes <= 32) return 1;
    if (totalBytes <= 48) return 2;
    if (totalBytes <= 64) return 3;
    if (totalBytes <= 80) return 4;
    if (totalBytes <= 96) return 5;
    if (totalBytes <= 128) return 6;
    if (totalBytes <= 192) return 7;
    return 8;
}

void ensureInit() {
    if (g_initialized.load(std::memory_order_acquire)) return;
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
}

ThreadCache* getThreadCache() {
    if (g_tlsIdx == TLS_OUT_OF_INDEXES) return nullptr;
    auto* tc = static_cast<ThreadCache*>(TlsGetValue(g_tlsIdx));
    if (tc) return tc;
    if (!g_heap) return nullptr;
    tc = static_cast<ThreadCache*>(HeapAlloc(g_heap, HEAP_ZERO_MEMORY, sizeof(ThreadCache)));
    if (tc) {
        TlsSetValue(g_tlsIdx, tc);
    }
    return tc;
}

void carveSlabLocked(uint32_t cls) {
    uint32_t blockSize = kClassBlockSizes[cls];
    void* mem = VirtualAlloc(nullptr, kSlabBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!mem) return;
    uint32_t numBlocks = kSlabBytes / blockSize;
    char* base = static_cast<char*>(mem);
    CentralPool& pool = g_central[cls];
    // Push in reverse so first pops are ascending in memory (cache-friendly)
    for (int i = static_cast<int>(numBlocks) - 1; i >= 0; --i) {
        auto* node = reinterpret_cast<FreeNode*>(base + static_cast<uint32_t>(i) * blockSize);
        node->next = pool.head;
        pool.head = node;
    }
    pool.count += numBlocks;
}

void* allocFromCentral(uint32_t cls, ThreadCache* tc) {
    CentralPool& pool = g_central[cls];
    AcquireSRWLockExclusive(&pool.lock);
    if (!pool.head) {
        carveSlabLocked(cls);
    }
    if (!pool.head) {
        ReleaseSRWLockExclusive(&pool.lock);
        return nullptr;
    }

    // Pop one block to return immediately
    FreeNode* ret = pool.head;
    pool.head = ret->next;
    pool.count--;

    // Refill up to kBatchCount - 1 into caller's thread cache
    if (tc) {
        uint32_t take = kBatchCount - 1;
        while (take > 0 && pool.head) {
            FreeNode* n = pool.head;
            pool.head = n->next;
            pool.count--;
            n->next = tc->heads[cls];
            tc->heads[cls] = n;
            tc->counts[cls]++;
            --take;
        }
    }
    ReleaseSRWLockExclusive(&pool.lock);
    return ret;
}

void flushToCentral(uint32_t cls, ThreadCache* tc, uint32_t countToFlush) {
    if (countToFlush == 0 || !tc->heads[cls]) return;
    FreeNode* batchHead = tc->heads[cls];
    FreeNode* batchTail = batchHead;
    uint32_t moved = 1;
    while (moved < countToFlush && batchTail->next) {
        batchTail = batchTail->next;
        ++moved;
    }
    tc->heads[cls] = batchTail->next;
    tc->counts[cls] -= moved;

    CentralPool& pool = g_central[cls];
    AcquireSRWLockExclusive(&pool.lock);
    batchTail->next = pool.head;
    pool.head = batchHead;
    pool.count += moved;
    ReleaseSRWLockExclusive(&pool.lock);
}

void detachThreadCache() {
    if (g_tlsIdx == TLS_OUT_OF_INDEXES) return;
    auto* tc = static_cast<ThreadCache*>(TlsGetValue(g_tlsIdx));
    if (!tc) return;
    TlsSetValue(g_tlsIdx, nullptr);
    for (uint32_t cls = 0; cls < kNumClasses; ++cls) {
        if (tc->counts[cls] > 0) {
            flushToCentral(cls, tc, tc->counts[cls]);
        }
    }
    if (g_heap) {
        HeapFree(g_heap, 0, tc);
    }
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

extern "C" {

void* __cdecl mem_bf_malloc(unsigned int size, int /*unused*/) {
    if (!g_initialized.load(std::memory_order_acquire)) ensureInit();
    if (size == 0) size = 1;

    if (size <= kMaxSmallPayload) {
        uint32_t cls = sizeToClass(size + kHeaderSize);
        ThreadCache* tc = getThreadCache();
        void* raw = nullptr;
        if (tc && tc->heads[cls]) {
            FreeNode* node = tc->heads[cls];
            tc->heads[cls] = node->next;
            tc->counts[cls]--;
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

    // Large allocation (or VirtualAlloc fallback) -> dedicated LFH Win32 heap
    void* raw = HeapAlloc(g_heap, 0, static_cast<SIZE_T>(size) + kHeaderSize);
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

    if (tag < kNumClasses) {
        ThreadCache* tc = getThreadCache();
        if (tc) {
            auto* node = reinterpret_cast<FreeNode*>(raw);
            node->next = tc->heads[tag];
            tc->heads[tag] = node;
            tc->counts[tag]++;
            if (tc->counts[tag] > kMagazineCap) {
                flushToCentral(tag, tc, kBatchCount);
            }
            return;
        }
        // Fallback if TLS unavailable: return straight to central pool
        CentralPool& pool = g_central[tag];
        auto* node = reinterpret_cast<FreeNode*>(raw);
        AcquireSRWLockExclusive(&pool.lock);
        node->next = pool.head;
        pool.head = node;
        pool.count++;
        ReleaseSRWLockExclusive(&pool.lock);
        return;
    }

    HeapFree(g_heap, 0, raw);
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
        if (size > 0) {
            s.bytes += size;
            if (size < s.minBlock || s.peakBytes == 0) s.minBlock = size;
            if (size > s.maxBlock) s.maxBlock = size;
            if (s.numAllocs > s.peakNumAllocs) s.peakNumAllocs = s.numAllocs;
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
