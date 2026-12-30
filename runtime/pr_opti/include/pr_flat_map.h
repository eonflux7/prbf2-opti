#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace propti {

// Compact open-addressed power-of-two pointer -> uint32_t hash table.
// Uses backward-shift deletion (no tombstones); nullptr is the empty sentinel.
class FlatPtrMap {
public:
    struct Entry {
        void* key;
        uint32_t value;
    };
    static_assert(sizeof(Entry) == 8, "FlatPtrMap::Entry must be 8 bytes");

    size_t size() const noexcept { return size_; }
    size_t capacity() const noexcept { return slots_.size(); }
    bool empty() const noexcept { return size_ == 0u; }

    void clear() noexcept {
        if (size_ == 0u) return;
        std::memset(slots_.data(), 0, slots_.size() * sizeof(Entry));
        size_ = 0u;
    }

    void reserve(size_t expectedItems) {
        size_t target = 16u;
        const size_t minCap = (expectedItems * 10u + 6u) / 7u;
        while (target < minCap) target <<= 1u;
        if (target > slots_.size()) rehash(target);
    }

    uint32_t* find(void* key) noexcept {
        if (!key || mask_ == 0u) return nullptr;
        const size_t mask = mask_;
        size_t idx = hashPtr(key);
        for (;;) {
            void* k = slots_[idx].key;
            if (k == key) return &slots_[idx].value;
            if (k == nullptr) return nullptr;
            idx = (idx + 1u) & mask;
        }
    }

    const uint32_t* find(void* key) const noexcept {
        if (!key || mask_ == 0u) return nullptr;
        const size_t mask = mask_;
        size_t idx = hashPtr(key);
        for (;;) {
            void* k = slots_[idx].key;
            if (k == key) return &slots_[idx].value;
            if (k == nullptr) return nullptr;
            idx = (idx + 1u) & mask;
        }
    }

    void insertOrAssign(void* key, uint32_t value) {
        if (!key) return;
        if (mask_ == 0u) {
            rehash(16u);
        } else if ((size_ + 1u) * 10u >= (mask_ + 1u) * 7u) {
            rehash((mask_ + 1u) << 1u);
        }
        const size_t mask = mask_;
        size_t idx = hashPtr(key);
        for (;;) {
            void* k = slots_[idx].key;
            if (k == key) {
                slots_[idx].value = value;
                return;
            }
            if (k == nullptr) {
                slots_[idx].key = key;
                slots_[idx].value = value;
                ++size_;
                return;
            }
            idx = (idx + 1u) & mask;
        }
    }

    bool erase(void* key, uint32_t* outValue = nullptr) noexcept {
        if (!key || mask_ == 0u) return false;
        const size_t mask = mask_;
        size_t gap = hashPtr(key);
        for (;;) {
            void* k = slots_[gap].key;
            if (k == key) break;
            if (k == nullptr) return false;
            gap = (gap + 1u) & mask;
        }
        if (outValue) *outValue = slots_[gap].value;

        size_t cur = (gap + 1u) & mask;
        while (slots_[cur].key != nullptr) {
            const size_t ideal = hashPtr(slots_[cur].key);
            if (((cur - ideal) & mask) >= ((cur - gap) & mask)) {
                slots_[gap] = slots_[cur];
                gap = cur;
            }
            cur = (cur + 1u) & mask;
        }
        slots_[gap].key = nullptr;
        slots_[gap].value = 0u;
        --size_;
        return true;
    }

private:
    inline size_t hashPtr(void* p) const noexcept {
        const uint32_t h = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p)) >> 3u) * 0x9E3779B1u;
        return static_cast<size_t>(h ^ (h >> 16u)) & mask_;
    }

    void rehash(size_t newCap) {
        std::vector<Entry> old;
        old.swap(slots_);
        slots_.assign(newCap, Entry{});
        const size_t mask = newCap - 1u;
        mask_ = mask;
        size_ = 0u;
        for (const Entry& e : old) {
            if (!e.key) continue;
            size_t idx = hashPtr(e.key);
            while (slots_[idx].key != nullptr) idx = (idx + 1u) & mask;
            slots_[idx] = e;
            ++size_;
        }
    }

    std::vector<Entry> slots_;
    size_t size_ = 0u;
    size_t mask_ = 0u;
};

} // namespace propti
