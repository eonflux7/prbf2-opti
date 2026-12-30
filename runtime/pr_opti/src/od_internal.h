#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

#include "object_drawer_opt.h"
#include "pr_engine_abi.h"
#include "pr_flat_map.h"
#include "pr_math_sse.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "srw_lock.h"
#include "timing.h"

namespace propti::od {

// ---------------------------------------------------------------------------
// Retail VC7.1 / RendDX9.dll ABI structs (beyond shared pr_engine_abi.h)
// ---------------------------------------------------------------------------

struct StaticMeshOccluderEdgeRaw {
    uint8_t points[2];
    uint8_t marks[2];
};
static_assert(sizeof(StaticMeshOccluderEdgeRaw) == 4, "StaticMeshOccluderEdge is 4 bytes");

struct StaticMeshOccluderFaceRaw {
    Plane3 plane;                              // +0x00
    const VC71Vector<uint16_t>* edgeRefs;      // +0x10
};
static_assert(sizeof(StaticMeshOccluderFaceRaw) == 20, "StaticMeshOccluderFace is 20 bytes");

struct StaticMeshOccluderRecordRaw {
    VC71Vector<StaticMeshOccluderFaceRaw> faces;   // +0x00
    VC71Vector<Vec3> points;                       // +0x10
    VC71Vector<StaticMeshOccluderEdgeRaw>* edges;  // +0x20
};
static_assert(offsetof(StaticMeshOccluderRecordRaw, edges) == 0x20, "edges offset");

struct CullConstsRaw {
    float minCullDistance;   // +0x00
    float radiusBias;        // +0x04
    float cullConstScale;    // +0x08
    float distanceCullConst; // +0x0C
    float cameraX;           // +0x10
    float cameraY;           // +0x14
    float cameraZ;           // +0x18
    float fadeStep;          // +0x1C
    float radiusThreshold;   // +0x20
};
static_assert(sizeof(CullConstsRaw) == 0x24, "CullConstsRaw must be 36 bytes");

struct ObjectManagerRaw {
    void* vptr;                              // +0x000
    uint8_t pad004[0x04];                    // +0x004
    void* quadTreeCuller;                    // +0x008
    uint8_t pad00C[0x04];                    // +0x00C
    void* gridCuller;                        // +0x010
    void* noCollisionGridCuller;             // +0x014
    void* noCollisionQuadTreeCuller;         // +0x018
    uint8_t pad01C[0x100];                   // +0x01C..+0x11B
    VC71Vector<void*> rendVisibleObjects;    // +0x11C
    VC71Vector<void*> rendAllVisibleObjects; // +0x12C
    uint8_t pad13C[0x04];                    // +0x13C..+0x13F
    float distanceCullConst;                 // +0x140
    float distanceCullConstPCO;              // +0x144
    float minCullDistance;                   // +0x148
};
static_assert(offsetof(ObjectManagerRaw, quadTreeCuller) == 0x008, "quadTreeCuller offset");
static_assert(offsetof(ObjectManagerRaw, gridCuller) == 0x010, "gridCuller offset");
static_assert(offsetof(ObjectManagerRaw, noCollisionGridCuller) == 0x014, "noCollGrid offset");
static_assert(offsetof(ObjectManagerRaw, noCollisionQuadTreeCuller) == 0x018, "noCollQuad offset");
static_assert(offsetof(ObjectManagerRaw, rendVisibleObjects) == 0x11C, "rendVisibleObjects offset");
static_assert(offsetof(ObjectManagerRaw, rendAllVisibleObjects) == 0x12C, "rendAllVisibleObjects offset");
static_assert(offsetof(ObjectManagerRaw, distanceCullConst) == 0x140, "distanceCullConst offset");
static_assert(offsetof(ObjectManagerRaw, distanceCullConstPCO) == 0x144, "distanceCullConstPCO offset");
static_assert(offsetof(ObjectManagerRaw, minCullDistance) == 0x148, "minCullDistance offset");

struct BinTreeNodeRaw {
    void* vptr;               // +0x00
    void* owner;              // +0x04
    BinTreeNodeRaw* left;     // +0x08 (nullptr => leaf)
    BinTreeNodeRaw* right;    // +0x0C
    BinTreeNodeRaw* parent;   // +0x10
    Vec3 position;            // +0x14
    float radius;             // +0x20
    void* object;             // +0x24 (leaf)
};
static_assert(offsetof(BinTreeNodeRaw, left) == 0x08, "BinTreeNodeRaw::left offset");
static_assert(offsetof(BinTreeNodeRaw, position) == 0x14, "BinTreeNodeRaw::position offset");
static_assert(offsetof(BinTreeNodeRaw, radius) == 0x20, "BinTreeNodeRaw::radius offset");
static_assert(offsetof(BinTreeNodeRaw, object) == 0x24, "BinTreeNodeRaw::object offset");

// ---------------------------------------------------------------------------
// Retail field/vtable inline helpers
// ---------------------------------------------------------------------------

inline uint32_t objectFlags(void* obj) {
    return *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x04);
}

inline void* objectTemplate(void* obj) {
    return *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(obj) + 0x14);
}

inline void* objectSibling(void* obj) {
    return *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(obj) + 0x2C);
}

inline void* objectGeometry(void* obj) {
    return *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(obj) + 0x38);
}

inline void* objectChild(void* obj) {
    using Fn = void* (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<Fn>(vtblOf(obj)[0xEC / 4])(obj);
}

inline uint32_t tmplClassId(void* tmpl) {
    using Fn = uint32_t (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<Fn>(vtblOf(tmpl)[0x10 / 4])(tmpl);
}

inline float tmplCullRadiusScale(void* tmpl) {
    using Fn = float (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<Fn>(vtblOf(tmpl)[0x70 / 4])(tmpl);
}

inline void geomSetOpacity(void* geom, float opacity) {
    using Fn = void (__attribute__((thiscall)) *)(void*, float);
    reinterpret_cast<Fn>(vtblOf(geom)[0xF4 / 4])(geom, opacity);
}

inline const Vec3& objectAbsolutePosition(void* obj) {
    using Fn = const Vec3& (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<Fn>(vtblOf(obj)[0x68 / 4])(obj);
}

inline const Mat4& objectAbsoluteTransformation(void* obj) {
    using Fn = const Mat4& (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<Fn>(vtblOf(obj)[0x80 / 4])(obj);
}

inline const Mat4& objectVisualAbsoluteTransformation(void* obj) {
    using Fn = const Mat4& (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<Fn>(vtblOf(obj)[0x8C / 4])(obj);
}

inline float objectVisualBoundingRadius(void* obj) {
    using Fn = float (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<Fn>(vtblOf(obj)[0x90 / 4])(obj);
}

inline void objectHandleVisualUpdate(void* obj, float time, float dist) {
    using Fn = void (__attribute__((thiscall)) *)(void*, float, float);
    reinterpret_cast<Fn>(vtblOf(obj)[0xA4 / 4])(obj, time, dist);
}

inline const Mat4* viewGetMatrixPtr(void* view) {
    using Fn = const Mat4* (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<Fn>(vtblOf(view)[0x64 / 4])(view);
}

inline uint32_t geomSortKey(void* geom) {
    using Fn = uint32_t (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<Fn>(vtblOf(geom)[0x38 / 4])(geom);
}

inline const LocalBoundingBoxRaw& geomLocalBounds(void* geom) {
    using Fn = const LocalBoundingBoxRaw& (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<Fn>(vtblOf(geom)[0x40 / 4])(geom);
}

inline float geomBoundingRadius(void* geom) {
    using Fn = float (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<Fn>(vtblOf(geom)[0x44 / 4])(geom);
}

inline const Mat4* geomTransformation(void* geom) {
    using Fn = const Mat4* (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<Fn>(vtblOf(geom)[0x48 / 4])(geom);
}

inline int geomOccluderRecordCount(void* geom) {
    using Fn = int (__attribute__((thiscall)) *)(void*);
    return reinterpret_cast<Fn>(vtblOf(geom)[0xE8 / 4])(geom);
}

inline const StaticMeshOccluderRecordRaw* geomOccluderRecord(void* geom, int idx) {
    using Fn = const StaticMeshOccluderRecordRaw* (__attribute__((thiscall)) *)(void*, int);
    return reinterpret_cast<Fn>(vtblOf(geom)[0xEC / 4])(geom, idx);
}

// ---------------------------------------------------------------------------
// Function pointer types
// ---------------------------------------------------------------------------

using FnMeshBoundsFinalize = void (__attribute__((thiscall)) *)(LocalBoundingBoxRaw*);
using FnGetFromGrid        = void (__attribute__((thiscall)) *)(ObjectManagerRaw*, const void*, VC71Vector<void*>*, void*, uint32_t, float, float);
using FnCullerGetObjects   = void (__attribute__((thiscall)) *)(void*, const void*, VC71Vector<void*>*, VC71Vector<void*>*, void*);
using FnPtrVecResize       = void (__attribute__((thiscall)) *)(VC71Vector<void*>*, uint32_t, void*);
using FnPred               = bool (__attribute__((thiscall)) *)(void*, void*);

using FnQuadTreeCreate  = void* (__attribute__((thiscall)) *)(void*, const Vec3*, float, void*);
using FnQuadTreeDestroy = void  (__attribute__((thiscall)) *)(void*, void*);
using FnQuadTreeVoid    = void  (__attribute__((thiscall)) *)(void*);
using FnQuadTreeDtor    = void* (__attribute__((thiscall)) *)(void*, uint32_t);

using FnBinTreeCreate   = void* (__attribute__((thiscall)) *)(void*, const Vec3*, float, void*);
using FnBinTreeDestroy  = void  (__attribute__((thiscall)) *)(void*, void*);
using FnBinTreeUpdate   = void* (__attribute__((thiscall)) *)(void*, void*, const Vec3*, float);
using FnBinTreeVoid     = void  (__attribute__((thiscall)) *)(void*);
using FnBinTreeDtor     = void* (__attribute__((thiscall)) *)(void*, uint32_t);
using FnBinTreeGetFrust = void  (__attribute__((thiscall)) *)(void*, const void*, VC71Vector<void*>*, VC71Vector<void*>*, void*);

// ---------------------------------------------------------------------------
// Shared global pointers & flags (defined in object_drawer_opt.cpp)
// ---------------------------------------------------------------------------

extern uint8_t* g_visualTickPtr;
extern void* g_vtableSoldier;
extern void* g_vtableStaticMesh;
extern void* g_vtableBundledMesh;
extern void* g_vtableSkinnedMesh;
extern void* g_vtableBinTreeCuller;
extern void* g_vtableQuadTreeCuller;
extern void* g_vtableFlagPredicator;
extern void* g_vtableExeFlagPredicator;
extern void* g_fnObjGetAbsPos;
extern void* g_fnObjGetVisRad;
extern void* g_fnObjGetChild;
extern void* g_fnObjUpdateGeom;
extern void* g_fnObjGetDecal;
extern void* g_fnObjGetDecalNull;
extern void* g_fnTmplGetCullScale;
extern uint32_t g_cidPcoTemplate;
extern uint32_t g_cidSoldierTemplate;
extern FnMeshBoundsFinalize g_meshBoundsFinalize;
extern FnGetFromGrid g_origGetFromGrid;
extern FnGetFromGrid g_origGetNoCollFromGrid;
extern FnPtrVecResize g_ptrVecResize;
extern void** g_exeRendererPtr;
extern uint32_t* g_rendWhollyVisCount;
extern uint32_t* g_rendCulledObjCount;

extern ThreadPool* g_pool;
extern bool g_mtCullPrep;
extern bool g_logEnabled;

extern void** g_visDistCandFirst;
extern size_t g_visDistCandSize;
extern bool g_visDistCandValid;

void filterVisDistCandidates(size_t newSize, void* const* hiddenCands, size_t hiddenCandCount);

// ---------------------------------------------------------------------------
// Fast non-virtual property getters (verified against PRBF2.exe vtable targets)
// ---------------------------------------------------------------------------

inline const Vec3& fastObjectAbsolutePosition(void* obj, uint32_t flags) {
    return propti::getObjAbsPosFast(obj, flags, g_fnObjGetAbsPos);
}

inline float fastObjectVisualBoundingRadius(void* obj, uint32_t flags) {
    if ((flags & 0x00040001u) == 0 && g_fnObjGetVisRad && vtblOf(obj)[0x90 / 4] == g_fnObjGetVisRad) {
        return *reinterpret_cast<const float*>(static_cast<const uint8_t*>(obj) + 0xE8);
    }
    return objectVisualBoundingRadius(obj);
}

inline bool objSafeForParallelPosRad(void* obj, uint32_t flags) noexcept {
    if ((flags & 0x00080000u) != 0u || (flags & 0x00040001u) != 0u) return false;
    void** vt = vtblOf(obj);
    return (g_fnObjGetAbsPos && vt[0x68 / 4] == g_fnObjGetAbsPos) &&
           (g_fnObjGetVisRad && vt[0x90 / 4] == g_fnObjGetVisRad);
}

inline void* fastObjectChild(void* obj) {
    if (g_fnObjGetChild && vtblOf(obj)[0xEC / 4] == g_fnObjGetChild) {
        return *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(obj) + 0x30);
    }
    return objectChild(obj);
}

inline float fastTmplCullRadiusScale(void* tmpl) {
    if (g_fnTmplGetCullScale && vtblOf(tmpl)[0x70 / 4] == g_fnTmplGetCullScale) {
        return *reinterpret_cast<const float*>(static_cast<const uint8_t*>(tmpl) + 0x58);
    }
    return tmplCullRadiusScale(tmpl);
}

// ---------------------------------------------------------------------------
// Spatial cache types & declarations (od_spatial_cache.cpp)
// ---------------------------------------------------------------------------

struct FlatBinNode {
    Vec3 position;       // +0x00
    float radius;        // +0x0C
    uint32_t rightIdx;   // +0x10 (0xFFFFFFFFu => leaf; else right child idx, left = idx + 1)
    uint32_t leafBegin;  // +0x14
    uint32_t leafEnd;    // +0x18
    uint32_t pad;        // +0x1C
};
static_assert(sizeof(FlatBinNode) == 32, "FlatBinNode must be 32 bytes");

// FlatBinLeaf::bits layout (32 bits, keeping sizeof(FlatBinLeaf) == 36):
//   bit 0       : kLeafPcoOrSoldier
//   bit 1       : kLeafFastPos
//   bit 2       : kLeafFastRad
//   bit 3       : kLeafStaticMesh   (leaf.geom != nullptr && *leaf.geom == g_vtableStaticMesh)
//   bit 4       : kLeafSimpleStatic (Object::updateGeometry + null decalObj => objectDrawerDrawObject no-op when clean)
//   bits 8..9   : fadeState (0 = culled/0.0f, 1 = fading/unknown, 2 = full/1.0f)
//   bits 16..31 : uint16_t dense templateId (1..65534; 0 = fallback/unknown)
constexpr uint32_t kLeafPcoOrSoldier = 1u << 0;
constexpr uint32_t kLeafFastPos      = 1u << 1;
constexpr uint32_t kLeafFastRad      = 1u << 2;
constexpr uint32_t kLeafStaticMesh   = 1u << 3;
constexpr uint32_t kLeafSimpleStatic = 1u << 4;
constexpr uint32_t kLeafFadeShift    = 8u;
constexpr uint32_t kLeafFadeMask     = 3u << kLeafFadeShift;
constexpr uint32_t kLeafFadeCulled   = 0u;
constexpr uint32_t kLeafFadeUnknown  = 1u;
constexpr uint32_t kLeafFadeFull     = 2u;
constexpr uint32_t kLeafTmplIdShift  = 16u;

struct FlatBinLeaf {
    void* obj;           // +0x00
    Vec3 pos;            // +0x04
    float visRad;        // +0x10
    float cullScale;     // +0x14
    void* geom;          // +0x18 (guards cached visRad, fadeState & templateId against wreck geometry swaps)
    uint32_t bits;       // +0x1C (packed flags + 2-bit fadeState + 16-bit templateId)
    float cullerRadius;  // +0x20 (max(visRad, BinTreeNodeRaw::radius), NaN-preserving)
};
static_assert(sizeof(FlatBinLeaf) == 36, "FlatBinLeaf must be 36 bytes");

// 4-wide SoA sphere bounds parallel to FlatBinCache::leaves (64 bytes = 1 cache line per 4 leaves).
// Kept naturally 4-byte aligned because std::vector on x86-32 only guarantees 8-byte alignment;
// readers use _mm_loadu_ps.
struct FlatBinLeafSoA4 {
    float posX[4];       // +0x00
    float posY[4];       // +0x10
    float posZ[4];       // +0x20
    float scaledRad[4];  // +0x30 (leaf.cullScale * leaf.visRad)
};
static_assert(sizeof(FlatBinLeafSoA4) == 64, "FlatBinLeafSoA4 must be 64 bytes");

// Per-leaf pre-cull byte state parallel to FlatBinCache::leaves:
//   0 = ineligible (non-StaticMesh, PCO/soldier, missing fast getters, tombstoned, or geom swapped)
//   1 = eligible static leaf, currently fadeState == kLeafFadeCulled (0.0f) -> skip leaf.obj/geom when beyond cullDist
//   2 = eligible static leaf, currently fading/full/unknown -> must touch leaf.geom to fade out
constexpr uint8_t kPreCullIneligible = 0u;
constexpr uint8_t kPreCullCulled     = 1u;
constexpr uint8_t kPreCullUnknown    = 2u;

inline uint32_t leafFadeState(const FlatBinLeaf& leaf) noexcept {
    return (leaf.bits >> kLeafFadeShift) & 3u;
}

inline void setLeafFadeState(FlatBinLeaf& leaf, uint32_t state) noexcept {
    leaf.bits = (leaf.bits & ~kLeafFadeMask) | ((state & 3u) << kLeafFadeShift);
}

inline uint16_t leafTemplateId(const FlatBinLeaf& leaf) noexcept {
    return static_cast<uint16_t>(leaf.bits >> kLeafTmplIdShift);
}

constexpr uint32_t kMaxFlatExtraLeaves = 512u;
constexpr uint32_t kMaxFlatTombstones  = 1024u;
constexpr uint32_t kExtraLeafBit       = 0x80000000u;

struct FlatBinCache {
    void* culler = nullptr;
    BinTreeNodeRaw* cachedRoot = nullptr;
    BinTreeNodeRaw* buildFailedRoot = nullptr;
    bool dirty = true;
    std::vector<FlatBinNode> nodes;
    std::vector<FlatBinLeaf> leaves;
    std::vector<FlatBinLeafSoA4> leafSoA4;
    std::vector<uint8_t> leafPreCull;
    std::vector<FlatBinLeaf> extraLeaves;
    FlatPtrMap cullerObjToLeaf; // bit 31 => extraLeaves index
    uint32_t tombstones = 0;
    uint32_t occluderLeafCount = 0;
};

struct QuadMirrorEntry {
    void* cullerObj;
    void* obj;
};

struct QuadMirror {
    void* culler = nullptr;
    std::vector<QuadMirrorEntry> entries;
    FlatPtrMap objToIdx;
    uint32_t occluderCount = 0;
};

using SharedSRWGuard = propti::SrwSharedGuard;

extern SRWLOCK g_quadMirrorLock;
extern std::vector<QuadMirrorEntry> g_quadMirrorScratch;
extern bool g_quadTreeHooksInstalled;
extern bool g_binTreeHooksInstalled;

extern uint64_t g_statQuadFast;
extern uint64_t g_statQuadFb;
extern uint64_t g_statFlatRebuilds;
extern uint64_t g_statFlatFrustCalls;

// Predicate & VC71Vector helpers shared across spatial cache and grid cull.
inline void decodeFlagPredicator(void* predicator, bool& outIsFlag, uint32_t& outMask, uint32_t* outFlags = nullptr) {
    outIsFlag = false;
    outMask = 0u;
    uint32_t flags = 0u;
    if (predicator) {
        void* const pvt = *reinterpret_cast<void**>(predicator);
        if ((g_vtableFlagPredicator && pvt == g_vtableFlagPredicator) ||
            (g_vtableExeFlagPredicator && pvt == g_vtableExeFlagPredicator)) {
            outIsFlag = true;
            outMask = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(predicator) + 0x04);
            flags = outMask;
        } else if (outFlags) {
            using FnPredFlags = uint32_t (__attribute__((thiscall)) *)(void*);
            flags = reinterpret_cast<FnPredFlags>(vtblOf(predicator)[0x04 / 4])(predicator);
        }
    }
    if (outFlags) *outFlags = flags;
}

inline bool evalPredicateObj(void* obj, uint32_t flags, void* predicator, bool predIsFlag, uint32_t predMask) {
    if (!predicator) return true;
    if (predIsFlag) return (flags & predMask) == predMask;
    return reinterpret_cast<FnPred>(vtblOf(predicator)[0])(predicator, obj);
}

inline void resolveLeafBounds(const FlatBinLeaf& leaf, uint32_t flags,
                              bool needPos, bool needRad,
                              Vec3& outPos, float& outRad,
                              bool& hasPos, bool& hasRad) {
    if (needRad && !hasRad) {
        void* const geom = objectGeometry(leaf.obj);
        if (geom == leaf.geom && (flags & 0x00040001u) == 0 && (leaf.bits & 4u) != 0) {
            outRad = leaf.visRad;
        } else {
            outRad = objectVisualBoundingRadius(leaf.obj);
        }
        hasRad = true;
    }
    if (needPos && !hasPos) {
        if ((flags & 0x00080000u) == 0 && (leaf.bits & 2u) != 0) {
            outPos = leaf.pos;
        } else {
            outPos = objectAbsolutePosition(leaf.obj);
        }
        hasPos = true;
    }
}

inline void appendToVcVec(VC71Vector<void*>* dst, const std::vector<void*>& src) {
    if (!dst || src.empty()) return;
    const size_t oldSz = dst->size();
    const size_t addSz = src.size();
    const size_t newSz = oldSz + addSz;
    const size_t cap = dst->first ? static_cast<size_t>(dst->end - dst->first) : 0u;
    if (newSz > cap) {
        g_ptrVecResize(dst, static_cast<uint32_t>(newSz), nullptr);
    } else {
        dst->last = dst->first + newSz;
    }
    std::memcpy(dst->first + oldSz, src.data(), addSz * sizeof(void*));
}

// Generic iterative DFS over FlatBinNode array (shared by all 3 FlatBinTree traversals).
template <typename OnInsideNodeFn, typename OnPartialLeafFn>
void walkFlatBinNodes(uint32_t startIdx,
                      const FlatBinNode* nodes,
                      const FrustumSSE& frustumSse,
                      OnInsideNodeFn&& onInsideNode,
                      OnPartialLeafFn&& onPartialLeaf) {
    uint32_t stack[128];
    int sp = 0;
    stack[sp++] = startIdx;

    while (sp > 0) {
        const uint32_t idx = stack[--sp];
        const FlatBinNode& n = nodes[idx];

        bool inside = false;
        if (!frustumTestNodeSSE<true>(frustumSse, n.position.x, n.position.y, n.position.z, n.radius, inside)) {
            continue;
        }

        if (inside) {
            onInsideNode(n);
        } else if (n.rightIdx != 0xFFFFFFFFu) {
            if (sp + 2 <= 128) {
                stack[sp++] = n.rightIdx;
                stack[sp++] = idx + 1u;
            } else {
                walkFlatBinNodes(idx + 1u, nodes, frustumSse, onInsideNode, onPartialLeaf);
                walkFlatBinNodes(n.rightIdx, nodes, frustumSse, onInsideNode, onPartialLeaf);
            }
        } else {
            onPartialLeaf(n.leafBegin);
        }
    }
}

void reserveSpatialCacheArenas();
void markFlatBinCachesDirty();
uint16_t assignSortTemplateId(uint32_t rawKey);
void installSpatialCacheHooks(uint8_t* exeBase, LogFn logFn);
bool anyActiveOccluderLeaves();
QuadMirror* findQuadMirrorLocked(void* culler);
FlatBinCache* ensureFlatBinTree(void* culler);
void traverseFlatBinRootOnly(const FlatBinCache& cache, const FrustumSSE& frustumSse,
                             void* predicator, bool predIsFlag, uint32_t predMask,
                             bool frustumTestEachObject, std::vector<void*>& out,
                             uint32_t& partialCount);

// ---------------------------------------------------------------------------
// Occluder arena types & declarations (od_occluders.cpp)
// ---------------------------------------------------------------------------

// Kept naturally 4-byte aligned because std::vector on x86-32 only guarantees 8-byte alignment;
// readers already use _mm_loadu_ps.
struct OccluderPlaneSoA4 {
    float nx[4];
    float ny[4];
    float nz[4];
    float d[4];
};
static_assert(sizeof(OccluderPlaneSoA4) == 64, "OccluderPlaneSoA4 must be 64 bytes");

struct OccluderRange {
    uint32_t soaStart;
    uint32_t soaCount;
};

extern std::vector<OccluderPlaneSoA4> g_flatPlanesSoA;
extern std::vector<OccluderRange> g_flatRanges;
extern uint64_t g_statBuildCalls;
extern uint64_t g_statOccludersBuilt;
extern uint64_t g_statCullCalls;
extern uint64_t g_statCullTested;
extern uint64_t g_statCullHidden;
extern uint64_t g_statMtCullDispatches;
extern int64_t g_ticksBuildOcc;
extern int64_t g_ticksCull;

void reserveOccluderArenas();
void resetOdOccluders();
PR_HOOK_ALIGN void __attribute__((thiscall)) hookBuildOccluders(ObjectDrawerRaw* self, VC71Vector<void*>* objects);
PR_HOOK_ALIGN void __attribute__((thiscall)) hookCullObjects(ObjectDrawerRaw* self, VC71Vector<void*>* set);
PR_HOOK_ALIGN bool __attribute__((thiscall)) hookIsGeometryOccluded(ObjectDrawerRaw* self, void* geometry);
PR_HOOK_ALIGN bool __attribute__((thiscall)) hookIsBoundsOccluded(ObjectDrawerRaw* self, LocalBoundingBoxRaw* bounds);

// ---------------------------------------------------------------------------
// Grid culling declarations (od_grid_cull.cpp)
// ---------------------------------------------------------------------------

struct GridCullMeta {
    VC71Vector<void*>* outVec = nullptr;
    void** outFirst = nullptr;
    size_t outSize = 0;
    bool valid = false;
    bool sortConsumed = false;
    std::vector<KeyPtrEntry<void>> sortEntries;
    std::vector<void*> needsDrawObj;
    std::vector<void*> visDistCands;
};

extern GridCullMeta g_gridMeta[2];
extern int64_t g_ticksGridCuller;
extern int64_t g_ticksGridPar;
extern int64_t g_ticksGridRootOnly;
extern uint64_t g_statGridParDispatches;
extern uint64_t g_statGridFusedCalls;
extern uint64_t g_statGridRootMobileCalls;
extern uint64_t g_statGridRootFullCalls;
extern uint64_t g_statGridFallbackCalls;
extern uint64_t g_statGridPreCullSkipped;
extern void* g_collGridCullerPtr;

void reserveGridCullArenas();
void resetGridCullMeta();
int installGridCullHooks(uint8_t* exeBase, LogFn logFn);

} // namespace propti::od
