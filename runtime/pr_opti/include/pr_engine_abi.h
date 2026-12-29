#pragma once

#include <cstddef>
#include <cstdint>

#include "pr_vc71.h"

namespace propti {

// Retail Refractor 2 / RendDX9.dll ABI layouts (verified via disassembly & OpenBF2).

struct LocalBoundingBoxRaw {
    Vec3 minPt;              // +0x00
    Vec3 maxPt;              // +0x0C
    float radiusFromOrigin;  // +0x18
    float radiusFromCentre;  // +0x1C
    uint8_t derivedDirty;    // +0x20
    uint8_t pad21[15];       // +0x21..+0x2F
    Vec3 centre;             // +0x30
};
static_assert(offsetof(LocalBoundingBoxRaw, radiusFromOrigin) == 0x18, "LocalBoundingBoxRaw::radiusFromOrigin offset");
static_assert(offsetof(LocalBoundingBoxRaw, radiusFromCentre) == 0x1C, "LocalBoundingBoxRaw::radiusFromCentre offset");
static_assert(offsetof(LocalBoundingBoxRaw, derivedDirty) == 0x20, "LocalBoundingBoxRaw::derivedDirty offset");
static_assert(offsetof(LocalBoundingBoxRaw, centre) == 0x30, "LocalBoundingBoxRaw::centre offset");
static_assert(sizeof(LocalBoundingBoxRaw) == 0x3C, "LocalBoundingBoxRaw must be 0x3C bytes");

struct ObjectDrawerRaw {
    void* vptr;                              // +0x00
    void* eventVptr;                         // +0x04
    int32_t refCount;                        // +0x08
    uint8_t byte0C;                          // +0x0C
    uint8_t updateVisibleHasRun;             // +0x0D
    uint8_t byte0E;                          // +0x0E
    uint8_t pad0F;                           // +0x0F
    uint8_t trees[24];                       // +0x10..+0x27
    void* renderView;                        // +0x28
    void* occluder;                          // +0x2C
    VC71Vector<void*> visibleSet;            // +0x30
    VC71Vector<void*> drawSet;               // +0x40
    VC71Vector<VC71Vector<Plane3>> vector50; // +0x50 (left empty; object_drawer_opt uses flat arena)
    uint8_t byte60;                          // +0x60 occlusion enabled
    uint8_t pad61[3];
    float float64;                           // +0x64 occluder max distance
    uint8_t byte68;                          // +0x68 precise box test enabled
    uint8_t pad69[3];
    float float6C;                           // +0x6C occluder facing angle threshold
    uint8_t byte70;                          // +0x70
    uint8_t pad71[3];
    int32_t culledCount;                     // +0x74
    uint32_t dword78;                        // +0x78
    uint32_t dword7C;                        // +0x7C
    uint32_t dword80;                        // +0x80
    uint32_t dword84;                        // +0x84
    uint8_t byte88;                          // +0x88
    uint8_t pad89[3];
};
static_assert(offsetof(ObjectDrawerRaw, renderView) == 0x28, "ObjectDrawerRaw::renderView offset");
static_assert(offsetof(ObjectDrawerRaw, visibleSet) == 0x30, "ObjectDrawerRaw::visibleSet offset");
static_assert(offsetof(ObjectDrawerRaw, drawSet) == 0x40, "ObjectDrawerRaw::drawSet offset");
static_assert(offsetof(ObjectDrawerRaw, byte60) == 0x60, "ObjectDrawerRaw::byte60 offset");
static_assert(offsetof(ObjectDrawerRaw, float64) == 0x64, "ObjectDrawerRaw::float64 offset");
static_assert(offsetof(ObjectDrawerRaw, byte68) == 0x68, "ObjectDrawerRaw::byte68 offset");
static_assert(offsetof(ObjectDrawerRaw, float6C) == 0x6C, "ObjectDrawerRaw::float6C offset");
static_assert(offsetof(ObjectDrawerRaw, dword7C) == 0x7C, "ObjectDrawerRaw::dword7C offset");
static_assert(offsetof(ObjectDrawerRaw, dword80) == 0x80, "ObjectDrawerRaw::dword80 offset");
static_assert(offsetof(ObjectDrawerRaw, dword84) == 0x84, "ObjectDrawerRaw::dword84 offset");
static_assert(sizeof(ObjectDrawerRaw) == 0x8C, "ObjectDrawerRaw must be 0x8C bytes");

// Compact planes-only view used where only the 6 frustum planes are snapshotted (e.g. FrameSnapshot).
struct FrustumPlanesRaw {
    Plane3 planes[6];        // +0x000..+0x05F
};
static_assert(sizeof(FrustumPlanesRaw) == 0x60, "FrustumPlanesRaw must be 0x60 bytes");

struct FrustumRaw {
    Plane3 planes[6];        // +0x000..+0x05F
    uint8_t pad60[0xFC];     // +0x060..+0x15B
    int32_t pVertexIndex[6]; // +0x15C..+0x173
};
static_assert(offsetof(FrustumRaw, pVertexIndex) == 0x15C, "FrustumRaw::pVertexIndex offset");
static_assert(sizeof(FrustumRaw) == 0x174, "FrustumRaw must be 0x174 bytes");

// Retail VC7.1 std::set<void*> node layout (x86-32).
// Note: VC71RagNode in frame_opt.cpp is a std::map<RagDoll*, bool> node with a different
// color/isNil offset (+0x14/+0x15) and intentionally remains local.
struct VC71SetNode {
    VC71SetNode* left;    // +0x00
    VC71SetNode* parent;  // +0x04
    VC71SetNode* right;   // +0x08
    void* value;          // +0x0C
    uint8_t color;        // +0x10
    uint8_t isNil;        // +0x11
};
static_assert(offsetof(VC71SetNode, value) == 0x0C, "VC71SetNode::value offset");
static_assert(offsetof(VC71SetNode, isNil) == 0x11, "VC71SetNode::isNil offset");

// Retail BF2FrameInterpolator ABI (shared between sim_interp_snap.cpp and frame_interp_opt.cpp).
struct InterpEntryRaw {
    void* object;
    Mat4 transform;
};
static_assert(sizeof(InterpEntryRaw) == 68, "BF2FrameInterpolator::Entry is 68 bytes");

struct FrameInterpRaw {
    uint8_t enabled;                         // +0x00
    uint8_t pad01[3];
    int32_t ticks;                           // +0x04
    float fraction;                          // +0x08
    VC71Vector<void*> objects;               // +0x0C
    VC71Vector<InterpEntryRaw> entries;      // +0x1C
};
static_assert(offsetof(FrameInterpRaw, entries) == 0x1C, "FrameInterpRaw::entries offset");

// Shared raw-offset field accessors & Object hierarchy/position inline helpers.
template <typename T>
inline T& fieldAt(void* base, uintptr_t off) noexcept {
    return *reinterpret_cast<T*>(static_cast<uint8_t*>(base) + off);
}

template <typename T>
inline const T& cfieldAt(const void* base, uintptr_t off) noexcept {
    return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(base) + off);
}

inline void* getRootParentInline(void* obj) noexcept {
    while (obj) {
        void* parent = cfieldAt<void*>(obj, 0x28);
        if (!parent) break;
        obj = parent;
    }
    return obj;
}

inline const Vec3& getObjAbsPosFast(void* obj, uint32_t flags, const void* expectedFn) {
    if ((flags & 0x00080000u) == 0u && expectedFn && vtblOf(obj)[0x68 / 4] == expectedFn) {
        return cfieldAt<Vec3>(obj, 0xB8);
    }
    using FnGetPos = const Vec3& (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<FnGetPos>(vtblOf(obj)[0x68 / 4])(obj);
}

} // namespace propti
