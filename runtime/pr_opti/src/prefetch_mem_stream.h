#pragma once

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <utility>

#include "pr_patch.h"

namespace propti {

// Callback implemented in tex_prefetch_opt.cpp to release VA budget tracked by live PrefetchMemStream objects.
void releaseInflightBytes(size_t n) noexcept;

// RAII uninitialized buffer (eliminates std::vector::resize zero-fill overhead on ZIP reads/inflates).
class RawBuffer {
public:
    RawBuffer() noexcept = default;
    ~RawBuffer() noexcept { reset(); }
    RawBuffer(const RawBuffer&) = delete;
    RawBuffer& operator=(const RawBuffer&) = delete;
    RawBuffer(RawBuffer&& o) noexcept : m_ptr(o.m_ptr), m_size(o.m_size), m_cap(o.m_cap) {
        o.m_ptr = nullptr;
        o.m_size = 0u;
        o.m_cap = 0u;
    }
    RawBuffer& operator=(RawBuffer&& o) noexcept {
        if (this != &o) {
            reset();
            m_ptr = o.m_ptr;
            m_size = o.m_size;
            m_cap = o.m_cap;
            o.m_ptr = nullptr;
            o.m_size = 0u;
            o.m_cap = 0u;
        }
        return *this;
    }

    inline bool allocExact(size_t n) noexcept {
        reset();
        if (n == 0u) return true;
        void* p = std::malloc(n);
        if (!p) return false;
        m_ptr = static_cast<uint8_t*>(p);
        m_size = n;
        m_cap = n;
        return true;
    }

    inline bool reserveDiscard(size_t n) noexcept {
        if (n <= m_cap) {
            m_size = n;
            return true;
        }
        reset();
        if (n == 0u) return true;
        void* p = std::malloc(n);
        if (!p) return false;
        m_ptr = static_cast<uint8_t*>(p);
        m_size = n;
        m_cap = n;
        return true;
    }

    inline void shrinkToMax(size_t maxCap) noexcept {
        if (m_cap > maxCap) {
            reset();
        }
    }

    inline void clear() noexcept { m_size = 0u; }

    inline void reset() noexcept {
        if (m_ptr) {
            std::free(m_ptr);
            m_ptr = nullptr;
        }
        m_size = 0u;
        m_cap = 0u;
    }

    inline uint8_t* data() noexcept { return m_ptr; }
    inline const uint8_t* data() const noexcept { return m_ptr; }
    inline size_t size() const noexcept { return m_size; }
    inline size_t capacity() const noexcept { return m_cap; }
    inline bool empty() const noexcept { return m_size == 0u; }

private:
    uint8_t* m_ptr = nullptr;
    size_t m_size = 0u;
    size_t m_cap = 0u;
};

// Lightweight INonlinearStream implementation matching PRBF2.exe vtable layout (+0x00 .. +0x38).
// Owned by engine callers; releases its buffer immediately on final release().
class PrefetchMemStream {
public:
    explicit PrefetchMemStream(RawBuffer&& buf) noexcept
        : m_vptr(kVtable),
          m_refCount(1),
          m_data(std::move(buf)),
          m_pos(0u),
          m_trackedBytes(m_data.size()) {}

    PrefetchMemStream(RawBuffer&& buf, size_t initialPos, size_t trackedBytes) noexcept
        : m_vptr(kVtable),
          m_refCount(1),
          m_data(std::move(buf)),
          m_pos(initialPos),
          m_trackedBytes(trackedBytes) {}

    PR_HOOK_ALIGN static void __fastcall vAddRef(PrefetchMemStream* s, void*);
    PR_HOOK_ALIGN static int __fastcall vGetRef(PrefetchMemStream* s, void*);
    PR_HOOK_ALIGN static int __fastcall vRelease(PrefetchMemStream* s, void*);
    PR_HOOK_ALIGN static void* __fastcall vQueryInterface(PrefetchMemStream* s, void*, uint32_t /*iid*/);
    PR_HOOK_ALIGN static uint32_t __fastcall vRead(PrefetchMemStream* s, void*, void* dst, uint32_t n);
    PR_HOOK_ALIGN static uint32_t __fastcall vWrite(PrefetchMemStream*, void*, const void*, uint32_t);
    PR_HOOK_ALIGN static int __fastcall vSkip(PrefetchMemStream* s, void*, uint32_t n);
    PR_HOOK_ALIGN static int __fastcall vGetAvailableBytes(PrefetchMemStream* s, void*);
    PR_HOOK_ALIGN static void* __fastcall vClone(PrefetchMemStream*, void*);
    PR_HOOK_ALIGN static bool __fastcall vCanRead(PrefetchMemStream*, void*);
    PR_HOOK_ALIGN static bool __fastcall vCanWrite(PrefetchMemStream*, void*);
    PR_HOOK_ALIGN static void __fastcall vFlushWrite(PrefetchMemStream*, void*);
    PR_HOOK_ALIGN static int __fastcall vSeek(PrefetchMemStream* s, void*, int origin, int offset);
    PR_HOOK_ALIGN static int __fastcall vGetPosition(PrefetchMemStream* s, void*);
    PR_HOOK_ALIGN static int __fastcall vGetSize(PrefetchMemStream* s, void*);

private:
    static void* kVtable[15];

    void** m_vptr;
    std::atomic<LONG> m_refCount;
    RawBuffer m_data;
    size_t m_pos;
    size_t m_trackedBytes;
};

} // namespace propti
