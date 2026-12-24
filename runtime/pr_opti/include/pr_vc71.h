#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "pr_patch.h"

namespace propti {

// Retail VC7.1 std::vector layout (x86-32: 16 bytes with allocator pad at +0x00)
template <typename T>
struct VC71Vector {
    void* allocator; // +0x00
    T* first;        // +0x04
    T* last;         // +0x08
    T* end;          // +0x0C

    uint32_t size() const noexcept {
        return (first && last >= first) ? static_cast<uint32_t>(last - first) : 0u;
    }
    bool empty() const noexcept {
        return !first || last <= first;
    }
};
static_assert(sizeof(VC71Vector<void*>) == 0x10, "VC7.1 std::vector must be 16 bytes on x86-32");

// Retail VC7.1 std::string layout (x86-32: 0x1C / 28 bytes)
struct VC71String {
    uint32_t allocPad; // +0x00
    union {
        char buf[16];
        const char* ptr;
    } bx;              // +0x04
    uint32_t size;     // +0x14
    uint32_t capacity; // +0x18

    const char* c_str() const noexcept {
        return (capacity >= 16u) ? bx.ptr : bx.buf;
    }
};
static_assert(sizeof(VC71String) == 0x1C, "VC7.1 std::string must be 28 bytes on x86-32");

struct Vc71TreeNode {
    Vc71TreeNode* left;   // +0x00
    Vc71TreeNode* parent; // +0x04
    Vc71TreeNode* right;  // +0x08
};

struct Vc71MapHead {
    uint32_t compPad;    // +0x00
    Vc71TreeNode* head;  // +0x04
    uint32_t size;       // +0x08
};

inline bool readVc71String(const VC71String* s, char* out, size_t outCap) noexcept {
    if (!s || !out || outCap == 0u) return false;
    if (!isReadable(s, sizeof(VC71String))) return false;
    if (s->capacity > 65536u || s->size > s->capacity || s->size >= outCap) return false;
    if (s->size > 0u) {
        const char* p = s->c_str();
        if (!p || !isReadable(p, s->size)) return false;
        std::memcpy(out, p, s->size);
    }
    out[s->size] = '\0';
    return true;
}

template <typename Fn>
inline void walkVc71Tree(const Vc71MapHead* mapHead, uint32_t maxNodes, Fn&& cb) {
    if (!mapHead || !isReadable(mapHead, sizeof(Vc71MapHead))) return;
    if (!mapHead->head || mapHead->size == 0u || mapHead->size > maxNodes) return;
    Vc71TreeNode* head = mapHead->head;
    if (!isReadable(head, sizeof(Vc71TreeNode))) return;
    Vc71TreeNode* root = head->parent;
    if (!root || root == head) return;

    std::vector<Vc71TreeNode*> stack;
    stack.reserve(64);
    Vc71TreeNode* cur = root;
    uint32_t visited = 0u;

    while ((cur && cur != head) || !stack.empty()) {
        while (cur && cur != head) {
            if (visited >= maxNodes || !isReadable(cur, sizeof(Vc71TreeNode))) return;
            ++visited;
            stack.push_back(cur);
            cur = cur->left;
        }
        if (stack.empty()) break;
        cur = stack.back();
        stack.pop_back();
        cb(cur);
        cur = cur->right;
    }
}

struct Vec3 {
    float x, y, z;
};
static_assert(sizeof(Vec3) == 12, "Vec3 must be 12 bytes");

struct Mat4 {
    float m[16];
};
static_assert(sizeof(Mat4) == 64, "Mat4 must be 64 bytes");

struct Plane3 {
    float nx, ny, nz, d;
};
static_assert(sizeof(Plane3) == 16, "Plane3 must be 16 bytes");

inline void** vtblOf(void* obj) noexcept {
    return *reinterpret_cast<void***>(obj);
}

inline void* const* vtblOf(const void* obj) noexcept {
    return *reinterpret_cast<void* const* const*>(obj);
}

} // namespace propti
