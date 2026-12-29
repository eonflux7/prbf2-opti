#include "prefetch_mem_stream.h"

#include <cstring>

namespace propti {

PR_HOOK_ALIGN void __fastcall PrefetchMemStream::vAddRef(PrefetchMemStream* s, void*) {
    s->m_refCount.fetch_add(1, std::memory_order_relaxed);
}

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vGetRef(PrefetchMemStream* s, void*) {
    return static_cast<int>(s->m_refCount.load(std::memory_order_acquire));
}

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vRelease(PrefetchMemStream* s, void*) {
    LONG r = s->m_refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
    if (r <= 0) {
        const size_t bytes = s->m_trackedBytes;
        delete s;
        if (bytes != 0u) releaseInflightBytes(bytes);
        return 0;
    }
    return static_cast<int>(r);
}

PR_HOOK_ALIGN void* __fastcall PrefetchMemStream::vQueryInterface(PrefetchMemStream* s, void*, uint32_t iid) {
    // Verified against OpenBF2 Code/BF2/Core/Ids.h:
    // Only return `this` for IBase, IStream, and INonlinearStream; returning `this` for unknown
    // interfaces (e.g. IID_IAsyncStream / IID_IBufferedStream) causes OOB vtable calls!
    constexpr uint32_t kIidBase            = 1u;
    constexpr uint32_t kIidStream          = 1662503166u;
    constexpr uint32_t kIidNonlinearStream = 2125069821u;
    if (iid == kIidBase || iid == kIidStream || iid == kIidNonlinearStream) {
        return s;
    }
    return nullptr;
}

PR_HOOK_ALIGN uint32_t __fastcall PrefetchMemStream::vRead(PrefetchMemStream* s, void*, void* dst, uint32_t n) {
    if (!dst || n == 0u || s->m_pos >= s->m_data.size()) return 0u;
    const size_t avail = s->m_data.size() - s->m_pos;
    const size_t toCopy = (n < avail) ? static_cast<size_t>(n) : avail;
    std::memcpy(dst, s->m_data.data() + s->m_pos, toCopy);
    s->m_pos += toCopy;
    return static_cast<uint32_t>(toCopy);
}

PR_HOOK_ALIGN uint32_t __fastcall PrefetchMemStream::vWrite(PrefetchMemStream*, void*, const void*, uint32_t) {
    return 0u;
}

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vSkip(PrefetchMemStream* s, void*, uint32_t n) {
    // OpenBF2 IStream::skip / MemStream::skip boolean contract: 1 on success (incl. n == 0), 0 on OOB/failure.
    if (n == 0u) return 1;
    const size_t avail = (s->m_pos < s->m_data.size()) ? (s->m_data.size() - s->m_pos) : 0u;
    if (static_cast<size_t>(n) > avail) return 0;
    s->m_pos += static_cast<size_t>(n);
    return 1;
}

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vGetAvailableBytes(PrefetchMemStream* s, void*) {
    return static_cast<int>(s->m_data.size() - s->m_pos);
}

PR_HOOK_ALIGN void* __fastcall PrefetchMemStream::vClone(PrefetchMemStream* s, void*) {
    if (!s) return nullptr;
    RawBuffer copy;
    if (!s->m_data.empty()) {
        if (!copy.allocExact(s->m_data.size())) return nullptr;
        std::memcpy(copy.data(), s->m_data.data(), s->m_data.size());
    }
    // OpenBF2 IStream.h: ZipReadStream clones start at position 0.
    // trackedBytes = 0 so releasing the clone does not double-subtract g_inflightBytes.
    return new PrefetchMemStream(std::move(copy), 0u, 0u);
}

PR_HOOK_ALIGN bool __fastcall PrefetchMemStream::vCanRead(PrefetchMemStream*, void*) {
    return true;
}

PR_HOOK_ALIGN bool __fastcall PrefetchMemStream::vCanWrite(PrefetchMemStream*, void*) {
    return false;
}

PR_HOOK_ALIGN void __fastcall PrefetchMemStream::vFlushWrite(PrefetchMemStream*, void*) {}

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vSeek(PrefetchMemStream* s, void*, int origin, int offset) {
    // OpenBF2 MemStream::seek boolean contract: 1 on valid seek, 0 on invalid origin or OOB (m_pos unchanged).
    int64_t base = 0;
    if (origin == 0) base = 0;
    else if (origin == 1) base = static_cast<int64_t>(s->m_pos);
    else if (origin == 2) base = static_cast<int64_t>(s->m_data.size());
    else return 0;
    const int64_t target = base + static_cast<int64_t>(offset);
    if (target < 0 || target > static_cast<int64_t>(s->m_data.size())) return 0;
    s->m_pos = static_cast<size_t>(target);
    return 1;
}

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vGetPosition(PrefetchMemStream* s, void*) {
    return static_cast<int>(s->m_pos);
}

PR_HOOK_ALIGN int __fastcall PrefetchMemStream::vGetSize(PrefetchMemStream* s, void*) {
    return static_cast<int>(s->m_data.size());
}

void* PrefetchMemStream::kVtable[15] = {
    reinterpret_cast<void*>(&PrefetchMemStream::vAddRef),
    reinterpret_cast<void*>(&PrefetchMemStream::vGetRef),
    reinterpret_cast<void*>(&PrefetchMemStream::vRelease),
    reinterpret_cast<void*>(&PrefetchMemStream::vQueryInterface),
    reinterpret_cast<void*>(&PrefetchMemStream::vRead),
    reinterpret_cast<void*>(&PrefetchMemStream::vWrite),
    reinterpret_cast<void*>(&PrefetchMemStream::vSkip),
    reinterpret_cast<void*>(&PrefetchMemStream::vGetAvailableBytes),
    reinterpret_cast<void*>(&PrefetchMemStream::vClone),
    reinterpret_cast<void*>(&PrefetchMemStream::vCanRead),
    reinterpret_cast<void*>(&PrefetchMemStream::vCanWrite),
    reinterpret_cast<void*>(&PrefetchMemStream::vFlushWrite),
    reinterpret_cast<void*>(&PrefetchMemStream::vSeek),
    reinterpret_cast<void*>(&PrefetchMemStream::vGetPosition),
    reinterpret_cast<void*>(&PrefetchMemStream::vGetSize),
};

} // namespace propti
