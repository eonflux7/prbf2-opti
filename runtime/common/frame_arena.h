#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace propti {

// Fast per-thread monotonic bump allocator reset in O(1) at frame boundaries.
// Designed for transient per-frame RenderQueueEntry slabs and flat occluder plane buffers.
class FrameArena {
public:
    explicit FrameArena(size_t chunkBytes = 256 * 1024) : chunkBytes_(chunkBytes) {}

    void reset() {
        curChunk_ = 0;
        curOffset_ = 0;
    }

    void* alloc(size_t bytes, size_t align = 16) {
        if (bytes == 0) return nullptr;
        if (chunks_.empty()) {
            chunks_.emplace_back(bytes > chunkBytes_ ? bytes : chunkBytes_);
        }
        for (;;) {
            auto& buf = chunks_[curChunk_];
            uintptr_t base = reinterpret_cast<uintptr_t>(buf.data()) + curOffset_;
            uintptr_t aligned = (base + align - 1u) & ~(align - 1u);
            size_t nextOff = static_cast<size_t>(aligned - reinterpret_cast<uintptr_t>(buf.data()));
            if (nextOff <= buf.size() && bytes <= buf.size() - nextOff) {
                curOffset_ = nextOff + bytes;
                return buf.data() + nextOff;
            }
            curChunk_++;
            curOffset_ = 0;
            if (curChunk_ >= chunks_.size()) {
                size_t nextSize = bytes > chunkBytes_ ? bytes : chunkBytes_;
                chunks_.emplace_back(nextSize);
            }
        }
    }

    template <typename T>
    T* allocArray(size_t count) {
        return reinterpret_cast<T*>(alloc(sizeof(T) * count, alignof(T)));
    }

private:
    size_t chunkBytes_;
    std::vector<std::vector<uint8_t>> chunks_;
    size_t curChunk_ = 0;
    size_t curOffset_ = 0;
};

} // namespace propti
