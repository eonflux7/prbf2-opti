#pragma once

// Shared lock-free TLS slab + Win32 LFH allocator core for both standalone
// drop-in Memory.dll and runtime-integrated memory_opt.cpp in pr_opti.dll.
//
// Parameterized by:
//   TagPolicy:
//     - RawTagPolicy:       classTag = cls (0..kNumClasses-1) for Memory.dll
//     - Bit0OwnedTagPolicy: classTag = (cls << 1) | 1u for memory_opt.cpp
//                           (discriminates owned 8B headers from stock 4B
//                           Memory.dll headers where bit 0 is always 0)
//   EnableStats:         compile-in atomic slab/double-free telemetry counters
//   EnableReclaimToggle: compile-in runtime enable/disable toggle for slab reclaim
//
// Header-only and free of libstdc++ runtime dependencies so Memory.dll links
// solely against -static-libgcc -lkernel32.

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
#include <cstddef>
#include <cstdint>
#include <limits>

namespace propti {
namespace slab {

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

static_assert(TLS_OUT_OF_INDEXES >= 64u, "TLS_OUT_OF_INDEXES must be >= 64");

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

// Keep classTag at +4 (i.e. ptr - 4) so FreeNode::next at raw + 0 never clobbers the
// freed-state bit, and so Bit0OwnedTagPolicy can inspect bit 0 before touching ptr - 8.
struct BlockHeader {
    uint32_t reqSize;  // original requested size (>= 1), at ptr - 8
    uint32_t classTag; // policy-encoded slab class or kHeapTag; bit 31 = freed sentinel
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

inline SlabHeader* slabOf(void* node) noexcept {
    return reinterpret_cast<SlabHeader*>(
        reinterpret_cast<uintptr_t>(node) & ~static_cast<uintptr_t>(kSlabMask));
}

constexpr uint8_t computeClassForPayload(uint32_t payload) noexcept {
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
        for (uint32_t i = 0u; i < kLutSize; ++i) {
            const uint32_t p = (i == 0u) ? 1u : (i * 16u);
            entries[i] = computeClassForPayload(p);
        }
    }
};
constexpr SizeClassLut kSizeClassLut{};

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

inline uint32_t splitBatch(FreeNode* start, uint32_t maxCount,
                           FreeNode*& outTail, FreeNode*& outRest) noexcept {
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

// ---------------------------------------------------------------------------
// Tag policies
// ---------------------------------------------------------------------------

struct RawTagPolicy {
    static constexpr uint32_t encodeSlabTag(uint32_t cls) noexcept { return cls; }
    static constexpr bool isOwned(uint32_t /*tag*/) noexcept { return true; }
    static constexpr uint32_t decodeSlabClass(uint32_t tag) noexcept { return tag; }
};

struct Bit0OwnedTagPolicy {
    static constexpr uint32_t encodeSlabTag(uint32_t cls) noexcept { return (cls << 1u) | 1u; }
    static constexpr bool isOwned(uint32_t tag) noexcept { return (tag & 1u) != 0u; }
    static constexpr uint32_t decodeSlabClass(uint32_t tag) noexcept { return tag >> 1u; }
};

// ---------------------------------------------------------------------------
// Optional telemetry & reclaim-toggle bases (zero overhead when disabled)
// ---------------------------------------------------------------------------

template <bool EnableStats>
struct StatsStorage;

template <>
struct StatsStorage<false> {
    static constexpr void recordSlabAllocated() noexcept {}
    static constexpr void recordSlabsReclaimed(uint32_t /*count*/) noexcept {}
    static constexpr void recordDoubleFree() noexcept {}
    static constexpr uint64_t slabsAllocated() noexcept { return 0u; }
    static constexpr uint64_t slabsReclaimed() noexcept { return 0u; }
    static constexpr uint64_t peakSlabs() noexcept { return 0u; }
    static constexpr uint64_t doubleFreesBlocked() noexcept { return 0u; }
};

template <>
struct StatsStorage<true> {
    alignas(64) std::atomic<uint64_t> slabsAllocated_{0u};
    std::atomic<uint64_t> slabsReclaimed_{0u};
    std::atomic<uint64_t> peakSlabs_{0u};
    std::atomic<uint64_t> doubleFreesBlocked_{0u};

    void recordSlabAllocated() noexcept {
        const uint64_t alloc = slabsAllocated_.fetch_add(1u, std::memory_order_relaxed) + 1u;
        const uint64_t recl = slabsReclaimed_.load(std::memory_order_relaxed);
        const uint64_t live = (alloc > recl) ? (alloc - recl) : 0u;
        uint64_t prevPeak = peakSlabs_.load(std::memory_order_relaxed);
        while (live > prevPeak &&
               !peakSlabs_.compare_exchange_weak(prevPeak, live, std::memory_order_relaxed)) {
        }
    }

    void recordSlabsReclaimed(uint32_t count) noexcept {
        slabsReclaimed_.fetch_add(count, std::memory_order_relaxed);
    }

    void recordDoubleFree() noexcept {
        doubleFreesBlocked_.fetch_add(1u, std::memory_order_relaxed);
    }

    uint64_t slabsAllocated() const noexcept { return slabsAllocated_.load(std::memory_order_relaxed); }
    uint64_t slabsReclaimed() const noexcept { return slabsReclaimed_.load(std::memory_order_relaxed); }
    uint64_t peakSlabs() const noexcept { return peakSlabs_.load(std::memory_order_relaxed); }
    uint64_t doubleFreesBlocked() const noexcept { return doubleFreesBlocked_.load(std::memory_order_relaxed); }
};

template <bool EnableReclaimToggle>
struct ReclaimToggle;

template <>
struct ReclaimToggle<false> {
    static constexpr bool isReclaimEnabled(std::memory_order /*order*/) noexcept { return true; }
    static constexpr void setReclaimEnabled(bool /*enabled*/) noexcept {}
};

template <>
struct ReclaimToggle<true> {
    std::atomic<bool> reclaimEnabled_{true};

    bool isReclaimEnabled(std::memory_order order) const noexcept {
        return reclaimEnabled_.load(order);
    }
    void setReclaimEnabled(bool enabled) noexcept {
        reclaimEnabled_.store(enabled, std::memory_order_release);
    }
};

// ---------------------------------------------------------------------------
// Core allocator template (trivially initializable into .data/.bss)
// ---------------------------------------------------------------------------

template <typename TagPolicy, bool EnableStats = false, bool EnableReclaimToggle = false>
class SlabAllocator : public StatsStorage<EnableStats> {
public:
    bool init() noexcept {
        if (!hot_.heap) {
            HANDLE h = HeapCreate(0, 0, 0);
            if (h) {
                ULONG lfh = 2u;
                HeapSetInformation(h, HeapCompatibilityInformation, &lfh, sizeof(lfh));
                hot_.heap = h;
            } else {
                hot_.heap = GetProcessHeap();
            }
        }
        if (!hot_.heap) return false;
        if (hot_.tlsIdx == TLS_OUT_OF_INDEXES) {
            hot_.tlsIdx = TlsAlloc();
            if (hot_.tlsIdx == TLS_OUT_OF_INDEXES) return false;
        }
        return true;
    }

    HANDLE heap() const noexcept { return hot_.heap; }
    DWORD tlsIndex() const noexcept { return hot_.tlsIdx; }

    void setReclaimEnabled(bool enabled) noexcept {
        hot_.setReclaimEnabled(enabled);
    }

    void* alloc(unsigned int size) noexcept {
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
                hdr->classTag = TagPolicy::encodeSlabTag(cls);
                return static_cast<char*>(raw) + kHeaderSize;
            }
        }

        if (size > std::numeric_limits<uint32_t>::max() - kHeaderSize) return nullptr;
        if (!hot_.heap) return nullptr;
        DWORD lastErr = GetLastError();
        void* raw = HeapAlloc(hot_.heap, 0, static_cast<SIZE_T>(size) + kHeaderSize);
        SetLastError(lastErr);
        if (!raw) return nullptr;
        auto* hdr = static_cast<BlockHeader*>(raw);
        hdr->reqSize = size;
        hdr->classTag = kHeapTag;
        return static_cast<char*>(raw) + kHeaderSize;
    }

    // Returns true if the pointer was handled (null, owned slab/LFH block, or blocked double-free).
    // Returns false if TagPolicy::isOwned(tag) is false (legacy pre-hook block in memory_opt.cpp).
    bool tryFree(void* p) noexcept {
        if (!p) return true;

        // Read only the 4-byte tag right before p first; safe for both 4B stock headers
        // and 8B runtime headers.
        const uint32_t tag = reinterpret_cast<const uint32_t*>(p)[-1];
        if (__builtin_expect(!TagPolicy::isOwned(tag), 0)) {
            return false;
        }
        if (__builtin_expect((tag & kFreedTagBit) != 0u, 0)) {
            // Double-free guard: never push an already-freed block back onto a freelist.
            this->recordDoubleFree();
            return true;
        }
        char* raw = static_cast<char*>(p) - kHeaderSize;
        if (__builtin_expect(tag != kHeapTag, 1)) {
            const uint32_t cls = TagPolicy::decodeSlabClass(tag);
            if (__builtin_expect(cls >= kNumClasses, 0)) return true;
            reinterpret_cast<BlockHeader*>(raw)->classTag = tag | kFreedTagBit;
            ThreadCache* tc = nullptr;
            if (__builtin_expect(hot_.tlsIdx < 64u, 1)) {
                tc = static_cast<ThreadCache*>(fastTlsGetValue(hot_.tlsIdx));
            } else if (hot_.tlsIdx != TLS_OUT_OF_INDEXES) {
                DWORD lastErr = GetLastError();
                tc = static_cast<ThreadCache*>(TlsGetValue(hot_.tlsIdx));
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
                return true;
            }
            CentralPool& pool = central_[cls];
            auto* node = reinterpret_cast<FreeNode*>(raw);
            AcquireSRWLockExclusive(&pool.lock);
            returnNodeToSlabLocked(pool, node);
            ReleaseSRWLockExclusive(&pool.lock);
            return true;
        }
        if (hot_.heap) {
            reinterpret_cast<BlockHeader*>(raw)->classTag = tag | kFreedTagBit;
            DWORD lastErr = GetLastError();
            HeapFree(hot_.heap, 0, raw);
            SetLastError(lastErr);
        }
        return true;
    }

    static int getSizeOwned(void* p) noexcept {
        const auto* hdr = reinterpret_cast<const BlockHeader*>(
            static_cast<const char*>(p) - kHeaderSize);
        return static_cast<int>(hdr->reqSize);
    }

    void detachThreadCache() noexcept {
        if (hot_.tlsIdx == TLS_OUT_OF_INDEXES) return;
        DWORD lastErr = GetLastError();
        auto* tc = static_cast<ThreadCache*>(TlsGetValue(hot_.tlsIdx));
        if (tc == detachedSentinel()) {
            SetLastError(lastErr);
            return;
        }
        TlsSetValue(hot_.tlsIdx, detachedSentinel());
        if (!tc) {
            SetLastError(lastErr);
            return;
        }
        for (uint32_t cls = 0u; cls < kNumClasses; ++cls) {
            if (tc->mags[cls].count > 0u) {
                flushToCentral(cls, tc, tc->mags[cls].count, /*allowAutoReclaim=*/false);
            }
        }
        if (hot_.heap) {
            HeapFree(hot_.heap, 0, tc->rawAlloc ? tc->rawAlloc : tc);
        }
        SetLastError(lastErr);
    }

    void flushCurrentThreadCache() noexcept {
        if (hot_.tlsIdx == TLS_OUT_OF_INDEXES) return;
        DWORD lastErr = GetLastError();
        auto* tc = static_cast<ThreadCache*>(TlsGetValue(hot_.tlsIdx));
        if (isValidThreadCache(tc)) {
            for (uint32_t cls = 0u; cls < kNumClasses; ++cls) {
                if (tc->mags[cls].count > 0u) {
                    flushToCentral(cls, tc, tc->mags[cls].count);
                }
            }
        }
        SetLastError(lastErr);
    }

    void reclaimEmptySlabs(bool forceAll = false) noexcept {
        if (!hot_.isReclaimEnabled(std::memory_order_acquire)) return;
        const uint32_t keepEmpty = forceAll ? 0u : kAutoReclaimKeepEmpty;
        for (uint32_t cls = 0u; cls < kNumClasses; ++cls) {
            reclaimEmptySlabsForClass(cls, keepEmpty, /*force=*/false);
        }
    }

private:
    ThreadCache* allocThreadCache() noexcept {
        if (!hot_.heap) return nullptr;
        constexpr SIZE_T allocSize = sizeof(ThreadCache) + 63u;
        void* raw = HeapAlloc(hot_.heap, HEAP_ZERO_MEMORY, allocSize);
        if (!raw) return nullptr;
        const uintptr_t addr = (reinterpret_cast<uintptr_t>(raw) + 63u) & ~static_cast<uintptr_t>(63u);
        auto* tc = reinterpret_cast<ThreadCache*>(addr);
        tc->rawAlloc = raw;
        return tc;
    }

    ThreadCache* getThreadCacheSlow() noexcept {
        DWORD lastErr = GetLastError();
        auto* tc = static_cast<ThreadCache*>(TlsGetValue(hot_.tlsIdx));
        if (tc == detachedSentinel()) {
            SetLastError(lastErr);
            return nullptr;
        }
        if (!tc && hot_.heap) {
            tc = allocThreadCache();
            if (tc) {
                TlsSetValue(hot_.tlsIdx, tc);
            }
        }
        SetLastError(lastErr);
        return tc;
    }

    inline ThreadCache* getThreadCache() noexcept {
        if (__builtin_expect(hot_.tlsIdx < 64u, 1)) {
            auto* tc = static_cast<ThreadCache*>(fastTlsGetValue(hot_.tlsIdx));
            if (__builtin_expect(isValidThreadCache(tc), 1)) return tc;
            if (tc == detachedSentinel()) return nullptr;
        } else if (hot_.tlsIdx == TLS_OUT_OF_INDEXES) {
            return nullptr;
        }
        return getThreadCacheSlow();
    }

    void reclaimEmptySlabsForClass(uint32_t cls, uint32_t keepEmpty, bool force = false) noexcept {
        if (cls >= kNumClasses) return;
        if (!force && !hot_.isReclaimEnabled(std::memory_order_acquire)) return;

        CentralPool& pool = central_[cls];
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
            this->recordSlabsReclaimed(victimCount);
            if (victimCount < kMaxBatch) break;
        }
    }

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
        // Link ascending so consecutive pops walk forward in memory (cache-friendly).
        for (uint32_t i = 0u; i + 1u < numBlocks; ++i) {
            auto* node = reinterpret_cast<FreeNode*>(base + i * blockSize);
            node->next = reinterpret_cast<FreeNode*>(base + (i + 1u) * blockSize);
        }
        auto* tail = reinterpret_cast<FreeNode*>(base + (numBlocks - 1u) * blockSize);
        tail->next = nullptr;

        this->recordSlabAllocated();

        outSlab = slab;
        outCount = numBlocks;
        return reinterpret_cast<FreeNode*>(base);
    }

    void* allocFromCentral(uint32_t cls, ThreadCache* tc) noexcept {
        CentralPool& pool = central_[cls];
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
        } else {
            slabListPush(pool.partialHead, pool.partialSlabCount, slab, kSlabStatePartial);
        }
        ReleaseSRWLockExclusive(&pool.lock);
        return ret;
    }

    void flushToCentral(uint32_t cls, ThreadCache* tc, uint32_t countToFlush,
                        bool allowAutoReclaim = true) noexcept {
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

        CentralPool& pool = central_[cls];
        bool shouldReclaim = false;
        AcquireSRWLockExclusive(&pool.lock);
        for (FreeNode* n = batchHead; n; ) {
            FreeNode* next = n->next;
            returnNodeToSlabLocked(pool, n);
            n = next;
        }
        if (allowAutoReclaim &&
            hot_.isReclaimEnabled(std::memory_order_relaxed) &&
            pool.emptySlabCount > kAutoReclaimHighWater) {
            shouldReclaim = true;
        }
        ReleaseSRWLockExclusive(&pool.lock);

        if (shouldReclaim) {
            reclaimEmptySlabsForClass(cls, kAutoReclaimKeepEmpty, /*force=*/false);
        }
    }

    // Hot read-only state (written once during init; reclaimEnabled_ when enabled).
    struct alignas(64) HotState : ReclaimToggle<EnableReclaimToggle> {
        HANDLE heap = nullptr;
        DWORD tlsIdx = TLS_OUT_OF_INDEXES;
    };

    HotState hot_{};
    CentralPool central_[kNumClasses];
};

} // namespace slab
} // namespace propti
