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
        if (!key || slots_.empty()) return nullptr;
        const size_t mask = slots_.size() - 1u;
        size_t idx = hashPtr(key) & mask;
        for (;;) {
            void* k = slots_[idx].key;
            if (k == key) return &slots_[idx].value;
            if (k == nullptr) return nullptr;
            idx = (idx + 1u) & mask;
        }
    }

    const uint32_t* find(void* key) const noexcept {
        if (!key || slots_.empty()) return nullptr;
        const size_t mask = slots_.size() - 1u;
        size_t idx = hashPtr(key) & mask;
        for (;;) {
            void* k = slots_[idx].key;
            if (k == key) return &slots_[idx].value;
            if (k == nullptr) return nullptr;
            idx = (idx + 1u) & mask;
        }
    }

    void insertOrAssign(void* key, uint32_t value) {
        if (!key) return;
        if (slots_.empty()) {
            rehash(16u);
        } else if ((size_ + 1u) * 10u >= slots_.size() * 7u) {
            rehash(slots_.size() << 1u);
        }
        const size_t mask = slots_.size() - 1u;
        size_t idx = hashPtr(key) & mask;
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
        if (!key || slots_.empty()) return false;
        const size_t mask = slots_.size() - 1u;
        size_t gap = hashPtr(key) & mask;
        for (;;) {
            void* k = slots_[gap].key;
            if (k == key) break;
            if (k == nullptr) return false;
            gap = (gap + 1u) & mask;
        }
        if (outValue) *outValue = slots_[gap].value;

        size_t cur = (gap + 1u) & mask;
        while (slots_[cur].key != nullptr) {
            const size_t ideal = hashPtr(slots_[cur].key) & mask;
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
    static inline size_t hashPtr(void* p) noexcept {
        uint32_t x = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p));
        x ^= x >> 16;
        x *= 0x7FEB352Du;
        x ^= x >> 15;
        x *= 0x846CA68Bu;
        x ^= x >> 16;
        return static_cast<size_t>(x);
    }

    void rehash(size_t newCap) {
        std::vector<Entry> old;
        old.swap(slots_);
        slots_.assign(newCap, Entry{});
        const size_t mask = newCap - 1u;
        size_ = 0u;
        for (const Entry& e : old) {
            if (!e.key) continue;
            size_t idx = hashPtr(e.key) & mask;
            while (slots_[idx].key != nullptr) idx = (idx + 1u) & mask;
            slots_[idx] = e;
            ++size_;
        }
    }

    std::vector<Entry> slots_;
    size_t size_ = 0u;
};

} // namespace propti
