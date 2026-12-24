#include "object_drawer_opt.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <emmintrin.h>
#include <unordered_map>
#include <vector>

#include "pr_offsets.h"

namespace propti {

namespace {

// ---------------------------------------------------------------------------
// Retail VC7.1 / RendDX9.dll ABI structs (verified via disassembly)
// ---------------------------------------------------------------------------

template <typename T>
struct VC71Vector {
    uint32_t alval;
    T* first;
    T* last;
    T* end;

    size_t size() const {
        return first ? static_cast<size_t>(last - first) : 0;
    }
    bool empty() const {
        return !first || first == last;
    }
};
static_assert(sizeof(VC71Vector<void*>) == 16, "VC7.1 std::vector is 16 bytes");

struct Vec3 {
    float x, y, z;
};

struct Plane3 {
    Vec3 normal;
    float d;
};
static_assert(sizeof(Plane3) == 16, "Plane3 is 16 bytes");

struct Mat4 {
    float m[16];
};

struct LocalBoundingBoxRaw {
    Vec3 minPt;              // +0x00
    Vec3 maxPt;              // +0x0C
    float radiusFromOrigin;  // +0x18
    float pad1C;             // +0x1C
    uint8_t derivedDirty;    // +0x20
    uint8_t pad21[15];       // +0x21..+0x2F
    Vec3 centre;             // +0x30
};
static_assert(offsetof(LocalBoundingBoxRaw, radiusFromOrigin) == 0x18, "radiusFromOrigin offset");
static_assert(offsetof(LocalBoundingBoxRaw, derivedDirty) == 0x20, "derivedDirty offset");
static_assert(offsetof(LocalBoundingBoxRaw, centre) == 0x30, "centre offset");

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

struct ObjectDrawerRaw {
    void* vptr;                       // +0x00
    void* eventVptr;                  // +0x04
    int32_t refCount;                 // +0x08
    uint8_t byte0C;                   // +0x0C
    uint8_t updateVisibleHasRun;      // +0x0D
    uint8_t byte0E;                   // +0x0E
    uint8_t pad0F;                    // +0x0F
    uint8_t trees[24];                // +0x10..+0x27
    void* renderView;                 // +0x28
    void* occluder;                   // +0x2C
    VC71Vector<void*> visibleSet;     // +0x30
    VC71Vector<void*> drawSet;        // +0x40
    VC71Vector<VC71Vector<Plane3>> vector50; // +0x50 (left empty; we use flat arena)
    uint8_t byte60;                   // +0x60 occlusion enabled
    uint8_t pad61[3];
    float float64;                    // +0x64 occluder max distance
    uint8_t byte68;                   // +0x68 precise box test enabled
    uint8_t pad69[3];
    float float6C;                    // +0x6C occluder facing angle threshold
    uint8_t byte70;                   // +0x70
    uint8_t pad71[3];
    int32_t culledCount;              // +0x74
    uint32_t dword78;                 // +0x78
    uint32_t dword7C;                 // +0x7C
    uint32_t dword80;                 // +0x80
    uint32_t dword84;                 // +0x84
    uint8_t byte88;                   // +0x88
    uint8_t pad89[3];
};
static_assert(offsetof(ObjectDrawerRaw, renderView) == 0x28, "renderView offset");
static_assert(offsetof(ObjectDrawerRaw, visibleSet) == 0x30, "visibleSet offset");
static_assert(offsetof(ObjectDrawerRaw, drawSet) == 0x40, "drawSet offset");
static_assert(offsetof(ObjectDrawerRaw, byte60) == 0x60, "byte60 offset");
static_assert(offsetof(ObjectDrawerRaw, float64) == 0x64, "float64 offset");
static_assert(offsetof(ObjectDrawerRaw, byte68) == 0x68, "byte68 offset");
static_assert(offsetof(ObjectDrawerRaw, float6C) == 0x6C, "float6C offset");
static_assert(offsetof(ObjectDrawerRaw, dword7C) == 0x7C, "dword7C offset");
static_assert(offsetof(ObjectDrawerRaw, dword80) == 0x80, "dword80 offset");
static_assert(offsetof(ObjectDrawerRaw, dword84) == 0x84, "dword84 offset");

// Retail vtable helpers
inline void** vtblOf(void* obj) {
    return *reinterpret_cast<void***>(obj);
}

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
// Persistent zero-alloc-per-frame arenas & state
// ---------------------------------------------------------------------------

struct OccluderRange {
    uint32_t start;
    uint32_t count;
};

struct SortEntry {
    uint32_t key;
    void* obj;
};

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

using FnMeshBoundsFinalize = void (__attribute__((thiscall)) *)(LocalBoundingBoxRaw*);
using FnGetFromGrid = void (__attribute__((thiscall)) *)(ObjectManagerRaw*, const void*, VC71Vector<void*>*, void*, uint32_t, float, float);
using FnCullerGetObjects = void (__attribute__((thiscall)) *)(void*, const void*, VC71Vector<void*>*, VC71Vector<void*>*, void*);
using FnFrustumInside = uint8_t (__attribute__((thiscall)) *)(const void*, const Vec3*, float);
using FnObjMgrSetCullConsts = void (__attribute__((thiscall)) *)(ObjectManagerRaw*, void*, CullConstsRaw*, CullConstsRaw*);
using FnObjMgrCullHierarchy = void (__attribute__((thiscall)) *)(ObjectManagerRaw*, void*, VC71Vector<void*>*, void*, const CullConstsRaw*, const CullConstsRaw*);
using FnPtrVecResize = void (__attribute__((thiscall)) *)(VC71Vector<void*>*, uint32_t, void*);

uint8_t* g_visualTickPtr = nullptr;
void* g_vtableSoldier = nullptr;
void* g_vtableStaticMesh = nullptr;
void* g_vtableBundledMesh = nullptr;
void* g_vtableSkinnedMesh = nullptr;
void* g_vtableBinTreeCuller = nullptr;
void* g_vtableQuadTreeCuller = nullptr;
void* g_vtableFlagPredicator = nullptr;
void* g_vtableExeFlagPredicator = nullptr;
void* g_fnObjGetAbsPos = nullptr;
void* g_fnObjGetVisRad = nullptr;
void* g_fnObjGetChild = nullptr;
void* g_fnTmplGetCullScale = nullptr;
uint32_t g_cidPcoTemplate = 0;
uint32_t g_cidSoldierTemplate = 0;
FnMeshBoundsFinalize g_meshBoundsFinalize = nullptr;
FnGetFromGrid g_origGetFromGrid = nullptr;
FnGetFromGrid g_origGetNoCollFromGrid = nullptr;
FnFrustumInside g_frustumInside = nullptr;
FnObjMgrSetCullConsts g_objMgrSetCullConsts = nullptr;
FnObjMgrCullHierarchy g_objMgrCullHierarchy = nullptr;
FnPtrVecResize g_ptrVecResize = nullptr;
void** g_exeRendererPtr = nullptr;
uint32_t* g_rendWhollyVisCount = nullptr;
uint32_t* g_rendCulledObjCount = nullptr;

struct alignas(64) AlignedPtrVec {
    std::vector<void*> v;
};

constexpr uint32_t kMaxGridWorkers = 17u;
AlignedPtrVec g_gridVecOut[kMaxGridWorkers];

struct FlatBinNode {
    Vec3 position;       // +0x00
    float radius;        // +0x0C
    uint32_t rightIdx;   // +0x10 (0xFFFFFFFFu => leaf; else right child idx, left = idx + 1)
    uint32_t leafBegin;  // +0x14
    uint32_t leafEnd;    // +0x18
    uint32_t pad;        // +0x1C
};
static_assert(sizeof(FlatBinNode) == 32, "FlatBinNode must be 32 bytes");

struct FlatBinLeaf {
    void* obj;           // +0x00
    Vec3 pos;            // +0x04
    float visRad;        // +0x10
    float cullScale;     // +0x14
    void* geom;          // +0x18 (guards cached visRad against wreck geometry swaps)
    uint32_t bits;       // +0x1C (bit0=isPcoOrSoldier, bit1=fastPos, bit2=fastRad)
};
static_assert(sizeof(FlatBinLeaf) == 32, "FlatBinLeaf must be 32 bytes");

constexpr uint32_t kMaxFlatExtraLeaves = 128u;
constexpr uint32_t kMaxFlatTombstones  = 256u;
constexpr uint32_t kExtraLeafBit       = 0x80000000u;

struct FlatBinCache {
    void* culler = nullptr;
    BinTreeNodeRaw* cachedRoot = nullptr;
    bool dirty = true;
    std::vector<FlatBinNode> nodes;
    std::vector<FlatBinLeaf> leaves;
    std::vector<FlatBinLeaf> extraLeaves;
    std::unordered_map<void*, uint32_t> cullerObjToLeaf; // bit 31 => extraLeaves index
    uint32_t tombstones = 0;
};

constexpr uint32_t kMaxFlatBinCaches = 8u;
FlatBinCache g_flatBinCaches[kMaxFlatBinCaches];

// Verified retail QuadTreeCuller vtable & method RVAs (PRBF2.exe + 0x5204F8)
constexpr uintptr_t kVtable_QuadTreeCuller       = 0x5204F8;
constexpr int       kSlot_QuadTree_CreateObject  = 0x14 / 4; // slot 5
constexpr int       kSlot_QuadTree_DestroyObject = 0x20 / 4; // slot 8
constexpr int       kSlot_QuadTree_Clear         = 0x2C / 4; // slot 11
constexpr int       kSlot_QuadTree_Dtor          = 0x4C / 4; // slot 19
constexpr uintptr_t kFn_QuadTree_CreateObject    = 0x32BD10; // 0x0072BD10
constexpr uintptr_t kFn_QuadTree_DestroyObject   = 0x32BDC0; // 0x0072BDC0
constexpr uintptr_t kFn_QuadTree_Clear           = 0x32AC30; // 0x0072AC30
constexpr uintptr_t kFn_QuadTree_Dtor            = 0x32B560; // 0x0072B560

// QuadTreeCuller + 0x08 = uint32_t objectCount; QuadTreeCullerObj + 0x08 = Vec3 pos, +0x14 = obj, +0x18 = float radius
constexpr uintptr_t kQuadTree_ObjectCountOff     = 0x08;

struct QuadMirrorEntry {
    void* cullerObj;
    void* obj;
};

struct QuadMirror {
    void* culler = nullptr;
    std::vector<QuadMirrorEntry> entries;
    std::unordered_map<void*, uint32_t> objToIdx;
};

constexpr uint32_t kMaxQuadMirrors = 4u;
QuadMirror g_quadMirrors[kMaxQuadMirrors];
std::vector<QuadMirrorEntry> g_quadMirrorScratch;
SRWLOCK g_quadMirrorLock = SRWLOCK_INIT;

struct SharedSRWGuard {
    SRWLOCK* lock = nullptr;
    explicit SharedSRWGuard(SRWLOCK* l) : lock(l) {
        if (lock) AcquireSRWLockShared(lock);
    }
    ~SharedSRWGuard() {
        if (lock) ReleaseSRWLockShared(lock);
    }
    void release() {
        if (lock) {
            ReleaseSRWLockShared(lock);
            lock = nullptr;
        }
    }
    SharedSRWGuard(const SharedSRWGuard&) = delete;
    SharedSRWGuard& operator=(const SharedSRWGuard&) = delete;
};

using FnQuadTreeCreate  = void* (__attribute__((thiscall)) *)(void*, const Vec3*, float, void*);
using FnQuadTreeDestroy = void  (__attribute__((thiscall)) *)(void*, void*);
using FnQuadTreeVoid    = void  (__attribute__((thiscall)) *)(void*);
using FnQuadTreeDtor    = void* (__attribute__((thiscall)) *)(void*, uint32_t);

FnQuadTreeCreate  g_origQuadCreate  = nullptr;
FnQuadTreeDestroy g_origQuadDestroy = nullptr;
FnQuadTreeVoid    g_origQuadClear   = nullptr;
FnQuadTreeDtor    g_origQuadDtor    = nullptr;
bool              g_quadTreeHooksInstalled = false;

uint64_t g_statQuadFast = 0;
uint64_t g_statQuadFb   = 0;

inline QuadMirror* findQuadMirrorLocked(void* culler) {
    for (uint32_t i = 0; i < kMaxQuadMirrors; ++i) {
        if (g_quadMirrors[i].culler == culler) return &g_quadMirrors[i];
    }
    return nullptr;
}

inline QuadMirror* findOrAllocQuadMirrorLocked(void* culler) {
    QuadMirror* emptySlot = nullptr;
    for (uint32_t i = 0; i < kMaxQuadMirrors; ++i) {
        if (g_quadMirrors[i].culler == culler) return &g_quadMirrors[i];
        if (!emptySlot && g_quadMirrors[i].culler == nullptr) emptySlot = &g_quadMirrors[i];
    }
    if (emptySlot) {
        emptySlot->culler = culler;
        emptySlot->entries.clear();
        emptySlot->objToIdx.clear();
        if (emptySlot->entries.capacity() < 256) emptySlot->entries.reserve(256);
        if (emptySlot->objToIdx.bucket_count() < 256) emptySlot->objToIdx.reserve(256);
        return emptySlot;
    }
    return nullptr;
}

struct FlatGridTask {
    uint32_t nodeIdx;
    uint32_t leafBegin;
    uint32_t leafEnd;
    bool isLeafSlice;
};
std::vector<FlatGridTask> g_flatTasks;

using FnBinTreeCreate  = void* (__attribute__((thiscall)) *)(void*, const Vec3*, float, void*);
using FnBinTreeDestroy = void  (__attribute__((thiscall)) *)(void*, void*);
using FnBinTreeUpdate  = void* (__attribute__((thiscall)) *)(void*, void*, const Vec3*, float);
using FnBinTreeVoid    = void  (__attribute__((thiscall)) *)(void*);
using FnBinTreeDtor    = void* (__attribute__((thiscall)) *)(void*, uint32_t);
using FnBinTreeGetFrust = void (__attribute__((thiscall)) *)(void*, const void*, VC71Vector<void*>*, VC71Vector<void*>*, void*);

FnBinTreeCreate   g_origBinTreeCreate   = nullptr;
FnBinTreeDestroy  g_origBinTreeDestroy  = nullptr;
FnBinTreeUpdate   g_origBinTreeUpdate   = nullptr;
FnBinTreeVoid     g_origBinTreeOptimize = nullptr;
FnBinTreeVoid     g_origBinTreeClear    = nullptr;
FnBinTreeDtor     g_origBinTreeDtor     = nullptr;
FnBinTreeGetFrust g_origBinTreeGetFrust = nullptr;
bool              g_binTreeHooksInstalled = false;

std::vector<void*> g_btFrustVisScratch;
std::vector<void*> g_btFrustAllScratch;

uint64_t g_statFlatRebuilds = 0;
uint64_t g_statFlatFrustCalls = 0;

inline FlatBinCache* findFlatCache(void* culler) {
    for (uint32_t i = 0; i < kMaxFlatBinCaches; ++i) {
        if (g_flatBinCaches[i].culler == culler) return &g_flatBinCaches[i];
    }
    return nullptr;
}

inline bool isBinTreeLocked(void* culler) {
    return culler && *reinterpret_cast<const uint8_t*>(static_cast<const uint8_t*>(culler) + 0xA44) != 0;
}

inline FlatBinCache* findOrAllocFlatCache(void* culler) {
    FlatBinCache* emptySlot = nullptr;
    for (uint32_t i = 0; i < kMaxFlatBinCaches; ++i) {
        if (g_flatBinCaches[i].culler == culler) return &g_flatBinCaches[i];
        if (!emptySlot && g_flatBinCaches[i].culler == nullptr) emptySlot = &g_flatBinCaches[i];
    }
    if (emptySlot) {
        emptySlot->culler = culler;
        emptySlot->cachedRoot = nullptr;
        emptySlot->dirty = true;
        emptySlot->extraLeaves.clear();
        emptySlot->cullerObjToLeaf.clear();
        emptySlot->tombstones = 0;
        return emptySlot;
    }
    return nullptr;
}

inline void invalidateFlatCache(void* culler, bool remove) {
    for (uint32_t i = 0; i < kMaxFlatBinCaches; ++i) {
        if (g_flatBinCaches[i].culler == culler) {
            g_flatBinCaches[i].dirty = true;
            g_flatBinCaches[i].cachedRoot = nullptr;
            g_flatBinCaches[i].extraLeaves.clear();
            g_flatBinCaches[i].cullerObjToLeaf.clear();
            g_flatBinCaches[i].tombstones = 0;
            if (remove) {
                g_flatBinCaches[i].nodes.clear();
                g_flatBinCaches[i].leaves.clear();
                g_flatBinCaches[i].culler = nullptr;
            }
            return;
        }
    }
}

ThreadPool* g_pool = nullptr;
bool g_mtCullPrep = false;

int64_t g_ticksGridCuller = 0;
int64_t g_ticksGridPar = 0;
int64_t g_ticksGridRootOnly = 0;
uint64_t g_statGridParDispatches = 0;
uint64_t g_statGridFusedCalls = 0;
uint64_t g_statGridRootMobileCalls = 0;
uint64_t g_statGridRootFullCalls = 0;
uint64_t g_statGridFallbackCalls = 0;

std::vector<SortEntry> g_sortScratch;
std::vector<SortEntry> g_sortTmp;
std::vector<void*> g_visDistCandidates;
void** g_visDistCandFirst = nullptr;
size_t g_visDistCandSize = 0;
bool g_visDistCandValid = false;
std::vector<Plane3> g_flatPlanes;
std::vector<OccluderRange> g_flatRanges;
std::vector<uint8_t> g_hiddenFlags;

struct SoldierAnimCacheSlot {
    void* ptr = nullptr;
    uint32_t lastFrame = 0;
    uint32_t seenFrame = 0;
    float accumDt = 0.0f;
};
constexpr uint32_t kSoldierAnimCacheSets = 256u;
constexpr uint32_t kSoldierAnimCacheWays = 4u;
SoldierAnimCacheSlot g_soldierAnimCache[kSoldierAnimCacheSets * kSoldierAnimCacheWays];

inline SoldierAnimCacheSlot& lookupSoldierAnimSlot(void* obj, uint32_t frame) {
    const uint32_t setIdx = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(obj) * 2654435761u) >> 24) & (kSoldierAnimCacheSets - 1u);
    SoldierAnimCacheSlot* base = &g_soldierAnimCache[setIdx * kSoldierAnimCacheWays];
    uint32_t victim = 0u;
    uint32_t oldestAge = 0u;
    for (uint32_t w = 0u; w < kSoldierAnimCacheWays; ++w) {
        if (base[w].ptr == obj) return base[w];
        if (base[w].ptr == nullptr) {
            victim = w;
            oldestAge = 0xFFFFFFFFu;
        } else if (oldestAge != 0xFFFFFFFFu) {
            const uint32_t age = frame - base[w].seenFrame;
            if (age >= oldestAge) {
                oldestAge = age;
                victim = w;
            }
        }
    }
    return base[victim];
}
struct RagDollVisCacheSlot {
    void* soldier = nullptr;
    void* ragDoll = nullptr;
    void* geom = nullptr;
    uint32_t charMode = 0;
    float posX = 0.0f;
    float posY = 0.0f;
    float posZ = 0.0f;
    uint32_t seenFrame = 0;
    uint8_t appliedAsleep = 0;
};
constexpr uint32_t kRagDollCacheSets = 128u;
constexpr uint32_t kRagDollCacheWays = 2u;
RagDollVisCacheSlot g_ragDollVisCache[kRagDollCacheSets * kRagDollCacheWays];

inline RagDollVisCacheSlot& lookupRagDollVisSlot(void* obj, uint32_t frame) {
    const uint32_t setIdx = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(obj) * 2654435761u) >> 25) & (kRagDollCacheSets - 1u);
    RagDollVisCacheSlot* base = &g_ragDollVisCache[setIdx * kRagDollCacheWays];
    if (base[0].soldier == obj) return base[0];
    if (base[1].soldier == obj) return base[1];
    if (base[0].soldier == nullptr) return base[0];
    if (base[1].soldier == nullptr) return base[1];
    return ((frame - base[0].seenFrame) >= (frame - base[1].seenFrame)) ? base[0] : base[1];
}

uint32_t g_visFrameCounter = 0;
float g_lastCamX = 0.0f;
float g_lastCamY = 0.0f;
float g_lastCamZ = 0.0f;
uint32_t g_lastCamVisFrame = 0;

struct SoldierVisSeenSlot {
    void* soldier = nullptr;
    uint32_t seenFrame = 0;
};
constexpr uint32_t kSoldierVisSeenSets = 128u;
constexpr uint32_t kSoldierVisSeenWays = 2u;
SoldierVisSeenSlot g_soldierVisSeen[kSoldierVisSeenSets * kSoldierVisSeenWays];

inline void markSoldierVisible(void* soldier, uint32_t frame) {
    const uint32_t setIdx = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(soldier) * 2654435761u) >> 25) & (kSoldierVisSeenSets - 1u);
    SoldierVisSeenSlot* base = &g_soldierVisSeen[setIdx * kSoldierVisSeenWays];
    if (base[0].soldier == soldier) { base[0].seenFrame = frame; return; }
    if (base[1].soldier == soldier) { base[1].seenFrame = frame; return; }
    if (base[0].soldier == nullptr) { base[0] = {soldier, frame}; return; }
    if (base[1].soldier == nullptr) { base[1] = {soldier, frame}; return; }
    if ((frame - base[0].seenFrame) >= (frame - base[1].seenFrame)) {
        base[0] = {soldier, frame};
    } else {
        base[1] = {soldier, frame};
    }
}
uint64_t g_statVisSoldiersRun = 0;
uint64_t g_statVisSoldiersSkipped = 0;
uint64_t g_statVisRagSkipped = 0;
uint64_t g_statVisSoldiersClose = 0;
uint64_t g_statVisSoldiersOther = 0;
uint64_t g_statVisSoldOthMode = 0;
uint64_t g_statVisSoldOthRag = 0;
uint64_t g_statVisSoldOthVeh = 0;
uint64_t g_statVisNonSoldiers = 0;
int64_t g_ticksVisSoldFar = 0;
int64_t g_ticksVisSoldClose = 0;
int64_t g_ticksVisSoldOther = 0;
int64_t g_ticksVisNonSold = 0;

struct VisVtblStat {
    void* vtbl = nullptr;
    uint64_t calls = 0;
    int64_t ticks = 0;
};
constexpr uint32_t kMaxVisVtblStats = 16u;
VisVtblStat g_visVtblStats[kMaxVisVtblStats];
uint32_t g_visVtblStatCount = 0;

inline void recordVisVtblStat(void* vtbl, int64_t dt) {
    for (uint32_t i = 0; i < g_visVtblStatCount; ++i) {
        if (g_visVtblStats[i].vtbl == vtbl) {
            ++g_visVtblStats[i].calls;
            g_visVtblStats[i].ticks += dt;
            return;
        }
    }
    if (g_visVtblStatCount < kMaxVisVtblStats) {
        g_visVtblStats[g_visVtblStatCount++] = VisVtblStat{vtbl, 1, dt};
    }
}

// Telemetry counters & QPC breakdown
int64_t g_qpcFreq = 1;
uint64_t g_statUpdateVisCalls = 0;
uint64_t g_statDrawCalls = 0;
uint64_t g_statSortCalls = 0;
uint64_t g_statSortObjects = 0;
uint64_t g_statBuildCalls = 0;
uint64_t g_statOccludersBuilt = 0;
uint64_t g_statCullCalls = 0;
uint64_t g_statCullTested = 0;
uint64_t g_statCullHidden = 0;
uint64_t g_statMtCullDispatches = 0;
uint64_t g_statVisOthersMain = 0;

int64_t g_ticksUpdateVis = 0;
int64_t g_ticksDraw = 0;
int64_t g_ticksSort = 0;
int64_t g_ticksBuildOcc = 0;
int64_t g_ticksCull = 0;
int64_t g_ticksVisDist = 0;

inline int64_t qpcNow() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

using FnODFloat = void (__attribute__((thiscall)) *)(ObjectDrawerRaw*, float);

FnODFloat g_origUpdateVisible = nullptr;
FnODFloat g_origDraw = nullptr;

void __attribute__((thiscall)) hookObjectDrawerUpdateVisible(ObjectDrawerRaw* self, float time) {
    ++g_visFrameCounter;
    const int64_t t0 = qpcNow();
    g_origUpdateVisible(self, time);
    g_ticksUpdateVis += (qpcNow() - t0);
    ++g_statUpdateVisCalls;
}

void __attribute__((thiscall)) hookObjectDrawerDraw(ObjectDrawerRaw* self, float time) {
    const int64_t t0 = qpcNow();
    g_origDraw(self, time);
    g_ticksDraw += (qpcNow() - t0);
    ++g_statDrawCalls;
}

// ---------------------------------------------------------------------------
// 1. Key-cached O(N) radix sort (inlined geomSortKey + 8-bit 4-pass radix sort)
// ---------------------------------------------------------------------------

inline uint32_t fastGeomSortKey(void* geom) {
    void* const vt = *reinterpret_cast<void**>(geom);
    if (vt == g_vtableStaticMesh) {
        return *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(geom) + 0x280);
    }
    if (vt == g_vtableBundledMesh) {
        return *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(geom) + 0x258);
    }
    if (vt == g_vtableSkinnedMesh) {
        return *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(geom) + 0x58);
    }
    return geomSortKey(geom);
}

void __attribute__((thiscall)) hookObjectDrawerSort(int /*count*/, void** first, void** last, uint32_t /*comp*/) {
    g_visDistCandValid = false;
    if (!first || !last || last <= first) return;
    const int64_t t0 = qpcNow();
    const size_t n = static_cast<size_t>(last - first);
    ++g_statSortCalls;
    g_statSortObjects += n;
    if (n <= 1) return;

    g_visDistCandidates.clear();
    g_sortScratch.resize(n);
    SortEntry* entries = g_sortScratch.data();
    for (size_t i = 0; i < n; ++i) {
        if (i + 8 < n && first[i + 8]) {
            _mm_prefetch(static_cast<const char*>(first[i + 8]), _MM_HINT_T0);
        }
        if (i + 4 < n && first[i + 4]) {
            void* pGeom = objectGeometry(first[i + 4]);
            if (pGeom) {
                const auto* pBytes = static_cast<const char*>(pGeom);
                _mm_prefetch(pBytes, _MM_HINT_T0);
                _mm_prefetch(pBytes + 0x280, _MM_HINT_T0);
            }
        }
        void* obj = first[i];
        void* geom = nullptr;
        if (obj) {
            if ((objectFlags(obj) & 0x00001000u) != 0) {
                g_visDistCandidates.push_back(obj);
            }
            geom = objectGeometry(obj);
        }
        entries[i].key = geom ? fastGeomSortKey(geom) : 0xFFFFFFFFu;
        entries[i].obj = obj;
    }
    g_visDistCandFirst = first;
    g_visDistCandSize = n;
    g_visDistCandValid = true;

    if (n < 128) {
        std::sort(entries, entries + n, [](const SortEntry& a, const SortEntry& b) {
            return a.key < b.key;
        });
        for (size_t i = 0; i < n; ++i) {
            first[i] = entries[i].obj;
        }
    } else {
        g_sortTmp.resize(n);
        SortEntry* src = entries;
        SortEntry* dst = g_sortTmp.data();

        // 4-pass 8-bit LSD radix sort (1 KB histogram stays hot in L1; skips constant bytes)
        uint32_t hist[4][256] = {};
        for (size_t i = 0; i < n; ++i) {
            const uint32_t k = src[i].key;
            ++hist[0][k & 0xFFu];
            ++hist[1][(k >> 8) & 0xFFu];
            ++hist[2][(k >> 16) & 0xFFu];
            ++hist[3][(k >> 24) & 0xFFu];
        }

        for (int pass = 0; pass < 4; ++pass) {
            uint32_t* h = hist[pass];
            const uint32_t firstByte = (src[0].key >> (pass * 8)) & 0xFFu;
            if (h[firstByte] == n) continue; // all keys share this byte

            uint32_t sum = 0;
            for (int b = 0; b < 256; ++b) {
                uint32_t c = h[b];
                h[b] = sum;
                sum += c;
            }
            const int shift = pass * 8;
            for (size_t i = 0; i < n; ++i) {
                const uint32_t b = (src[i].key >> shift) & 0xFFu;
                dst[h[b]++] = src[i];
            }
            std::swap(src, dst);
        }

        for (size_t i = 0; i < n; ++i) {
            first[i] = src[i].obj;
        }
    }
    g_ticksSort += (qpcNow() - t0);
}

// ---------------------------------------------------------------------------
// 2. Flat occluder plane arena builder (zero heap allocs per occluder)
// ---------------------------------------------------------------------------

inline void normalizeNormal(Vec3& n) {
    const float lenSq = n.x * n.x + n.y * n.y + n.z * n.z;
    constexpr float kEps = 1.1920928955078125e-7f;
    if (std::fabs(lenSq - 1.0f) < kEps) return;
    if (lenSq < kEps) {
        n.x = n.y = n.z = 0.0f;
        return;
    }
    const float invLen = 1.0f / std::sqrt(lenSq);
    n.x *= invLen;
    n.y *= invLen;
    n.z *= invLen;
}

void __attribute__((thiscall)) hookBuildOccluders(ObjectDrawerRaw* self, VC71Vector<void*>* objects) {
    const int64_t t0 = qpcNow();
    ++g_statBuildCalls;
    g_flatPlanes.clear();
    g_flatRanges.clear();

    if (!self || !self->renderView || !objects || objects->empty()) {
        g_ticksBuildOcc += (qpcNow() - t0);
        return;
    }

    const Mat4* viewMat = viewGetMatrixPtr(self->renderView);
    if (!viewMat) return;

    const float camX = viewMat->m[12];
    const float camY = viewMat->m[13];
    const float camZ = viewMat->m[14];
    const float fwdX = viewMat->m[8];
    const float fwdY = viewMat->m[9];
    const float fwdZ = viewMat->m[10];

    const double maxDistSq = static_cast<double>(self->float64) * static_cast<double>(self->float64);
    const float angleThreshold = self->float6C;

    void** cur = objects->first;
    void** end = objects->last;

    for (; cur != end; ++cur) {
        if (cur + 4 < end && cur[4]) {
            _mm_prefetch(static_cast<const char*>(cur[4]), _MM_HINT_T0);
        }
        void* obj = *cur;
        if (!obj) continue;
        void* geom = objectGeometry(obj);
        if (!geom) continue;
        if (g_vtableStaticMesh && *reinterpret_cast<void**>(geom) != g_vtableStaticMesh) continue;

        const int recordCount = geomOccluderRecordCount(geom);
        if (recordCount <= 0) continue;

        const Vec3& pos = objectAbsolutePosition(obj);
        const double dx = static_cast<double>(pos.x) - camX;
        const double dy = static_cast<double>(pos.y) - camY;
        const double dz = static_cast<double>(pos.z) - camZ;
        if (dx * dx + dy * dy + dz * dz > maxDistSq) continue;

        for (int rIdx = 0; rIdx < recordCount; ++rIdx) {
            const StaticMeshOccluderRecordRaw* rec = geomOccluderRecord(geom, rIdx);
            if (!rec || rec->faces.empty() || !rec->edges) continue;

            const size_t faceCount = rec->faces.size();
            const size_t edgeCount = rec->edges->size();
            StaticMeshOccluderEdgeRaw* edges = rec->edges->first;
            const StaticMeshOccluderFaceRaw* faces = rec->faces.first;

            const uint32_t startPlane = static_cast<uint32_t>(g_flatPlanes.size());

            for (size_t fIdx = 0; fIdx < faceCount; ++fIdx) {
                const StaticMeshOccluderFaceRaw& face = faces[fIdx];
                const Plane3& plane = face.plane;
                const double dist = static_cast<double>(plane.normal.x) * camX +
                                    static_cast<double>(plane.normal.y) * camY +
                                    static_cast<double>(plane.normal.z) * camZ +
                                    plane.d;
                uint8_t selected = 0;
                if (!(dist <= 0.0)) {
                    const double facing = -static_cast<double>(fwdX) * plane.normal.x -
                                          static_cast<double>(fwdY) * plane.normal.y -
                                          static_cast<double>(fwdZ) * plane.normal.z;
                    if (facing > angleThreshold) {
                        g_flatPlanes.push_back(plane);
                        selected = 1;
                    }
                }
                if (face.edgeRefs && face.edgeRefs->first) {
                    const size_t refCount = face.edgeRefs->size();
                    const uint16_t* refs = face.edgeRefs->first;
                    for (size_t ri = 0; ri < refCount; ++ri) {
                        const uint16_t ref = refs[ri];
                        const uint32_t edgeIdx = ref & 0xFFu;
                        if (edgeIdx < edgeCount) {
                            edges[edgeIdx].marks[(ref >> 8) ? 0 : 1] = selected;
                        }
                    }
                }
            }

            if (g_flatPlanes.size() == startPlane) continue;

            const Vec3* points = rec->points.first;
            if (!points) continue;
            const size_t pointCount = (rec->points.last > rec->points.first)
                ? static_cast<size_t>(rec->points.last - rec->points.first)
                : 0u;
            for (size_t eIdx = 0; eIdx < edgeCount; ++eIdx) {
                const StaticMeshOccluderEdgeRaw& edge = edges[eIdx];
                if (static_cast<uint32_t>(edge.marks[0]) + edge.marks[1] != 1u) continue;
                if (edge.points[0] >= pointCount || edge.points[1] >= pointCount) continue;

                const Vec3& a = points[edge.points[0]];
                const Vec3& b = points[edge.points[1]];
                const double ax = static_cast<double>(a.x) - camX;
                const double ay = static_cast<double>(a.y) - camY;
                const double az = static_cast<double>(a.z) - camZ;
                const double ex = static_cast<double>(b.x) - a.x;
                const double ey = static_cast<double>(b.y) - a.y;
                const double ez = static_cast<double>(b.z) - a.z;

                Plane3 sil;
                sil.normal.x = static_cast<float>(ez * ay - ey * az);
                sil.normal.y = static_cast<float>(az * ex - ez * ax);
                sil.normal.z = static_cast<float>(ey * ax - ay * ex);
                normalizeNormal(sil.normal);
                if (edge.marks[0]) {
                    sil.normal.x = -sil.normal.x;
                    sil.normal.y = -sil.normal.y;
                    sil.normal.z = -sil.normal.z;
                }
                sil.d = static_cast<float>(-(static_cast<double>(sil.normal.x) * b.x +
                                             static_cast<double>(sil.normal.y) * b.y +
                                             static_cast<double>(sil.normal.z) * b.z));
                g_flatPlanes.push_back(sil);
            }

            const uint32_t count = static_cast<uint32_t>(g_flatPlanes.size()) - startPlane;
            g_flatRanges.push_back(OccluderRange{startPlane, count});
        }
    }

    g_statOccludersBuilt += g_flatRanges.size();
    g_ticksBuildOcc += (qpcNow() - t0);
}

// ---------------------------------------------------------------------------
// 3. O(N) single-pass + Phase 2A parallel occluder culling
// ---------------------------------------------------------------------------

inline void buildTransformedCorners(const LocalBoundingBoxRaw& bounds, const Mat4& world, Vec3 outCorners[8]) {
    const float* m = world.m;
    const float minX = bounds.minPt.x, minY = bounds.minPt.y, minZ = bounds.minPt.z;
    const float maxX = bounds.maxPt.x, maxY = bounds.maxPt.y, maxZ = bounds.maxPt.z;
    for (uint32_t i = 0; i < 8; ++i) {
        const float x = (i & 4u) ? maxX : minX;
        const float y = (i & 2u) ? maxY : minY;
        const float z = (i & 1u) ? maxZ : minZ;
        outCorners[i].x = x * m[0] + y * m[4] + z * m[8] + m[12];
        outCorners[i].y = x * m[1] + y * m[5] + z * m[9] + m[13];
        outCorners[i].z = x * m[2] + y * m[6] + z * m[10] + m[14];
    }
}

inline bool testObjectHidden(void* obj,
                             bool precise,
                             const Plane3* planes,
                             const OccluderRange* ranges,
                             size_t numOccluders) {
    const Vec3& centre = objectAbsolutePosition(obj);
    const float cx = centre.x, cy = centre.y, cz = centre.z;
    const float radius = objectVisualBoundingRadius(obj);
    const float negRadius = -radius;
    void* const geom = precise ? objectGeometry(obj) : nullptr;

    Vec3 corners[8];
    bool boxBuilt = false;

    for (size_t o = 0; o < numOccluders; ++o) {
        const Plane3* p = planes + ranges[o].start;
        const uint32_t pCount = ranges[o].count;
        bool hidden = true;

        for (uint32_t i = 0; i < pCount; ++i) {
            const Plane3& pl = p[i];
            const float dist = pl.normal.x * cx + pl.normal.y * cy + pl.normal.z * cz + pl.d;
            if (precise && dist > 0.0f) {
                hidden = false;
                break;
            }
            if (dist > negRadius) {
                if (!precise || !geom) {
                    hidden = false;
                    break;
                }
                if (!boxBuilt) {
                    buildTransformedCorners(geomLocalBounds(geom), objectAbsoluteTransformation(obj), corners);
                    boxBuilt = true;
                }
                for (uint32_t c = 0; c < 8; ++c) {
                    if (corners[c].x * pl.normal.x + corners[c].y * pl.normal.y +
                        corners[c].z * pl.normal.z + pl.d > 0.0f) {
                        hidden = false;
                        break;
                    }
                }
                if (!hidden) break;
            }
        }
        if (hidden) return true;
    }
    return false;
}

struct ParallelCullCtx {
    void** objects;
    uint8_t* hiddenFlags;
    const Plane3* planes;
    const OccluderRange* ranges;
    size_t numOccluders;
    bool precise;
};

void cullSliceWorker(uint32_t begin, uint32_t end, uint32_t /*workerIdx*/, void* rawCtx) {
    auto* ctx = static_cast<ParallelCullCtx*>(rawCtx);
    void** objs = ctx->objects;
    uint8_t* flags = ctx->hiddenFlags;
    const Plane3* planes = ctx->planes;
    const OccluderRange* ranges = ctx->ranges;
    const size_t numOcc = ctx->numOccluders;
    const bool precise = ctx->precise;

    for (uint32_t i = begin; i < end; ++i) {
        flags[i] = testObjectHidden(objs[i], precise, planes, ranges, numOcc) ? 1u : 0u;
    }
}

void __attribute__((thiscall)) hookCullObjects(ObjectDrawerRaw* self, VC71Vector<void*>* set) {
    const int64_t t0 = qpcNow();
    ++g_statCullCalls;
    if (!self || !set || set->empty()) return;

    const size_t numOcc = g_flatRanges.size();
    if (numOcc == 0) {
        g_ticksCull += (qpcNow() - t0);
        return; // Fast O(1) exit when no occluders exist this frame
    }

    void** first = set->first;
    const size_t count = set->size();
    g_statCullTested += count;

    const bool precise = self->byte68 != 0;
    const Plane3* planes = g_flatPlanes.data();
    const OccluderRange* ranges = g_flatRanges.data();

    uint32_t hiddenWithGeom = 0;
    size_t write = 0;

    if (g_mtCullPrep && g_pool && g_pool->active() && count >= 96) {
        ++g_statMtCullDispatches;
        g_hiddenFlags.resize(count);
        ParallelCullCtx ctx{first, g_hiddenFlags.data(), planes, ranges, numOcc, precise};
        g_pool->parallelFor(static_cast<uint32_t>(count), 48, &cullSliceWorker, &ctx);

        const uint8_t* flags = g_hiddenFlags.data();
        for (size_t i = 0; i < count; ++i) {
            if (flags[i]) {
                if (objectGeometry(first[i])) ++hiddenWithGeom;
            } else {
                first[write++] = first[i];
            }
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            void* obj = first[i];
            if (testObjectHidden(obj, precise, planes, ranges, numOcc)) {
                if (objectGeometry(obj)) ++hiddenWithGeom;
            } else {
                first[write++] = obj;
            }
        }
    }

    if (write != count && first == g_visDistCandFirst) {
        g_visDistCandValid = false;
    }
    g_statCullHidden += (count - write);
    set->last = first + write;
    self->dword7C += hiddenWithGeom;
    g_ticksCull += (qpcNow() - t0);
}

// ---------------------------------------------------------------------------
// 4. Visual distance update + Distance-adaptive 3P Soldier animation rate
// ---------------------------------------------------------------------------
// BF2 .baf skeletal animations are authored at 24 FPS, yet retail evaluates full
// 75-bone animation + slerp + hierarchy transforms every frame even for soldiers
// 100-300m away (burning 1.3-2.0 ms/frame). This client-side visual throttle keeps
// close soldiers (<45m), 1P, ragdolls, and vehicle passengers at full frame rate,
// while updating distant 3P infantry at 1/2 (>=45m), 1/3 (>=90m), or 1/4 (>=150m)
// frames with accumulated dt and pointer-staggered cadence.

inline bool hasActiveWeakTarget(const uint8_t* fieldPtr) {
    const void* ctrl = *reinterpret_cast<void* const*>(fieldPtr);
    if (!ctrl) return false;
    return *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(ctrl) + 0x04) != nullptr;
}

void __attribute__((thiscall)) hookVisualDistanceUpdate(ObjectDrawerRaw* self, VC71Vector<void*>* set, float time) {
    const bool prevCandValid = g_visDistCandValid;
    g_visDistCandValid = false;
    if (!self || !set || !g_visualTickPtr) return;
    if (self->byte0C && *g_visualTickPtr != 1) return;
    const int64_t t0 = qpcNow();

    if (!set->empty() && self->renderView) {
        const Mat4* viewMat = viewGetMatrixPtr(self->renderView);
        const float camX = viewMat->m[12];
        const float camY = viewMat->m[13];
        const float camZ = viewMat->m[14];
        const uint32_t frame = g_visFrameCounter;
        g_lastCamX = camX;
        g_lastCamY = camY;
        g_lastCamZ = camZ;
        g_lastCamVisFrame = frame;

        const bool useCandidates = prevCandValid &&
                                   set->first == g_visDistCandFirst &&
                                   set->size() == g_visDistCandSize;

        auto processObj = [&](void* obj) {
            const Mat4& objMat = objectVisualAbsoluteTransformation(obj);
            const float dx = camX - objMat.m[12];
            const float dy = camY - objMat.m[13];
            const float dz = camZ - objMat.m[14];
            const float distSq = dx * dx + dy * dy + dz * dz;

            const bool isSoldier = (g_vtableSoldier && *reinterpret_cast<void**>(obj) == g_vtableSoldier);
            if (!isSoldier) {
                ++g_statVisOthersMain;
                objectHandleVisualUpdate(obj, time, std::sqrt(distSq));
                ++g_statVisNonSoldiers;
                return;
            }

            markSoldierVisible(obj, frame);

            // Verified PRBF2.exe Soldier offsets (0x0061F630..0x0061F767, OpenBF2 Soldier.h +0x34 PE delta):
            // +0x28  m_parent (non-null while attached to a vehicle),
            // +0x208 m_usedVehicleWeak (WeakPtr::Ctrl*, target at +0x04; current vehicle only),
            // +0x20C m_refBlock1D8 (last EXITED vehicle from PCO::internalExit — NOT currently seated!),
            // +0x254 m_ragDoll, +0x2B8 m_characterMode (1 == 3P).
            const auto* sb = static_cast<const uint8_t*>(obj);
            const auto* ragDoll = *reinterpret_cast<const uint8_t* const*>(sb + 0x254);
            const uint32_t charMode = *reinterpret_cast<const uint32_t*>(sb + 0x2B8);
            int rej = 0;
            if (charMode != 1u) {
                rej = 1; // 1P/other mode
            } else if (ragDoll != nullptr) {
                rej = 2; // ragdoll
            } else if (*reinterpret_cast<void* const*>(sb + 0x28) != nullptr ||
                       hasActiveWeakTarget(sb + 0x208)) {
                rej = 3; // attached to parent / currently in vehicle
            }

            if (rej == 0 && distSq >= (45.0f * 45.0f)) {
                const uint32_t stride = (distSq >= (150.0f * 150.0f)) ? 4u
                                      : (distSq >= (90.0f * 90.0f))   ? 3u
                                                                      : 2u;
                SoldierAnimCacheSlot& slot = lookupSoldierAnimSlot(obj, frame);
                slot.seenFrame = frame;
                if (slot.ptr != obj || frame < slot.lastFrame) {
                    slot.ptr = obj;
                    slot.lastFrame = frame;
                    slot.accumDt = 0.0f;
                    ++g_statVisSoldiersRun;
                    objectHandleVisualUpdate(obj, time, std::sqrt(distSq));
                } else {
                    const uint32_t age = frame - slot.lastFrame;
                    const uint32_t phase = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(obj) >> 6) % stride);
                    if (age >= stride || (age >= stride - 1u && (frame % stride) == phase)) {
                        const float effDt = slot.accumDt + time;
                        slot.lastFrame = frame;
                        slot.accumDt = 0.0f;
                        ++g_statVisSoldiersRun;
                        objectHandleVisualUpdate(obj, effDt, std::sqrt(distSq));
                    } else {
                        slot.accumDt += time;
                        ++g_statVisSoldiersSkipped;
                    }
                }
                return;
            }

            // Sleeping ragdoll fast-skip: once a ragdoll has settled (m_awake == 0) and applied
            // its final pose to the skeleton, its particles and skeleton bone matrices never change
            // until wakeUp() sets m_awake = 1 (verified PRBF2.exe: RagDoll +0x1D m_awake, +0x20 m_position).
            if (ragDoll) {
                const uint8_t awake = ragDoll[0x1D];
                const float rx = *reinterpret_cast<const float*>(ragDoll + 0x20);
                const float ry = *reinterpret_cast<const float*>(ragDoll + 0x24);
                const float rz = *reinterpret_cast<const float*>(ragDoll + 0x28);
                void* const geom = objectGeometry(obj);
                RagDollVisCacheSlot& rslot = lookupRagDollVisSlot(obj, frame);
                rslot.seenFrame = frame;
                if (awake == 0 &&
                    rslot.appliedAsleep != 0 &&
                    rslot.soldier == obj &&
                    rslot.ragDoll == ragDoll &&
                    rslot.geom == geom &&
                    rslot.charMode == charMode &&
                    rslot.posX == rx && rslot.posY == ry && rslot.posZ == rz) {
                    ++g_statVisRagSkipped;
                    return;
                }
                objectHandleVisualUpdate(obj, time, std::sqrt(distSq));
                rslot.soldier = obj;
                rslot.ragDoll = const_cast<uint8_t*>(ragDoll);
                rslot.geom = geom;
                rslot.charMode = charMode;
                rslot.posX = rx;
                rslot.posY = ry;
                rslot.posZ = rz;
                rslot.appliedAsleep = (awake == 0) ? 1u : 0u;
                ++g_statVisOthersMain;
                ++g_statVisSoldiersOther;
                ++g_statVisSoldOthRag;
                return;
            }

            ++g_statVisOthersMain;
            objectHandleVisualUpdate(obj, time, std::sqrt(distSq));
            if (rej == 0) {
                ++g_statVisSoldiersClose;
            } else {
                ++g_statVisSoldiersOther;
                if (rej == 1) ++g_statVisSoldOthMode;
                else if (rej == 2) ++g_statVisSoldOthRag;
                else ++g_statVisSoldOthVeh;
            }
        };

        if (useCandidates) {
            void** cur = g_visDistCandidates.data();
            void** end = cur + g_visDistCandidates.size();
            for (; cur != end; ++cur) {
                if (cur + 4 < end && cur[4]) {
                    _mm_prefetch(static_cast<const char*>(cur[4]), _MM_HINT_T0);
                }
                processObj(*cur);
            }
        } else {
            void** cur = set->first;
            void** end = set->last;
            for (; cur != end; ++cur) {
                if (cur + 4 < end && cur[4]) {
                    _mm_prefetch(static_cast<const char*>(cur[4]), _MM_HINT_T0);
                }
                void* obj = *cur;
                if ((objectFlags(obj) & 0x00001000u) == 0) continue;
                processObj(obj);
            }
        }
    }

    *g_visualTickPtr = self->byte0C ? 0u : 1u;
    g_ticksVisDist += (qpcNow() - t0);
}

// ---------------------------------------------------------------------------
// 5. isGeometryOccluded (+0x38) & isBoundsOccluded (+0x3C) using flat arena
// ---------------------------------------------------------------------------

bool __attribute__((thiscall)) hookIsGeometryOccluded(ObjectDrawerRaw* self, void* geometry) {
    if (!self || !self->byte60 || !geometry || g_flatRanges.empty()) return false;

    const Mat4* transform = geomTransformation(geometry);
    const float cx = transform->m[12];
    const float cy = transform->m[13];
    const float cz = transform->m[14];
    const float radius = geomBoundingRadius(geometry);
    const float negRadius = -radius;

    const Plane3* planes = g_flatPlanes.data();
    const OccluderRange* ranges = g_flatRanges.data();
    const size_t numOcc = g_flatRanges.size();

    if (self->byte68) {
        Vec3 corners[8];
        bool boxBuilt = false;
        for (size_t o = 0; o < numOcc; ++o) {
            const Plane3* p = planes + ranges[o].start;
            const uint32_t pCount = ranges[o].count;
            bool hidden = true;
            for (uint32_t i = 0; i < pCount; ++i) {
                const Plane3& pl = p[i];
                const float dist = pl.normal.x * cx + pl.normal.y * cy + pl.normal.z * cz + pl.d;
                if (dist > 0.0f) {
                    hidden = false;
                    break;
                }
                if (dist > negRadius) {
                    if (!boxBuilt) {
                        buildTransformedCorners(geomLocalBounds(geometry), *transform, corners);
                        boxBuilt = true;
                    }
                    for (uint32_t c = 0; c < 8; ++c) {
                        if (corners[c].x * pl.normal.x + corners[c].y * pl.normal.y +
                            corners[c].z * pl.normal.z + pl.d > 0.0f) {
                            hidden = false;
                            break;
                        }
                    }
                    if (!hidden) break;
                }
            }
            if (hidden) {
                ++self->dword80;
                return true;
            }
        }
        return false;
    }

    for (size_t o = 0; o < numOcc; ++o) {
        const Plane3* p = planes + ranges[o].start;
        const uint32_t pCount = ranges[o].count;
        bool hidden = true;
        for (uint32_t i = 0; i < pCount; ++i) {
            const Plane3& pl = p[i];
            const float dist = pl.normal.x * cx + pl.normal.y * cy + pl.normal.z * cz + pl.d;
            if (dist > negRadius) {
                hidden = false;
                break;
            }
        }
        if (hidden) {
            ++self->dword80;
            return true;
        }
    }
    return false;
}

bool __attribute__((thiscall)) hookIsBoundsOccluded(ObjectDrawerRaw* self, LocalBoundingBoxRaw* bounds) {
    if (!self || !self->byte60 || !bounds || g_flatRanges.empty()) return false;

    if (bounds->derivedDirty && g_meshBoundsFinalize) {
        g_meshBoundsFinalize(bounds);
    }

    const float cx = bounds->centre.x;
    const float cy = bounds->centre.y;
    const float cz = bounds->centre.z;
    const float radius = bounds->radiusFromOrigin;
    const float negRadius = -radius;

    const Plane3* planes = g_flatPlanes.data();
    const OccluderRange* ranges = g_flatRanges.data();
    const size_t numOcc = g_flatRanges.size();

    if (self->byte68) {
        const float minX = bounds->minPt.x, minY = bounds->minPt.y, minZ = bounds->minPt.z;
        const float maxX = bounds->maxPt.x, maxY = bounds->maxPt.y, maxZ = bounds->maxPt.z;
        for (size_t o = 0; o < numOcc; ++o) {
            const Plane3* p = planes + ranges[o].start;
            const uint32_t pCount = ranges[o].count;
            bool hidden = true;
            for (uint32_t i = 0; i < pCount; ++i) {
                const Plane3& pl = p[i];
                const float dist = pl.normal.x * cx + pl.normal.y * cy + pl.normal.z * cz + pl.d;
                if (dist > 0.0f) {
                    hidden = false;
                    break;
                }
                if (dist > negRadius) {
                    // Test the AABB's p-vertex (most positive corner along plane normal) —
                    // mathematically equivalent to testing all 8 corners in O(1)!
                    const float px = (pl.normal.x >= 0.0f) ? maxX : minX;
                    const float py = (pl.normal.y >= 0.0f) ? maxY : minY;
                    const float pz = (pl.normal.z >= 0.0f) ? maxZ : minZ;
                    if (px * pl.normal.x + py * pl.normal.y + pz * pl.normal.z + pl.d > 0.0f) {
                        hidden = false;
                        break;
                    }
                }
            }
            if (hidden) {
                ++self->dword84;
                return true;
            }
        }
        return false;
    }

    for (size_t o = 0; o < numOcc; ++o) {
        const Plane3* p = planes + ranges[o].start;
        const uint32_t pCount = ranges[o].count;
        bool hidden = true;
        for (uint32_t i = 0; i < pCount; ++i) {
            const Plane3& pl = p[i];
            const float dist = pl.normal.x * cx + pl.normal.y * cy + pl.normal.z * cz + pl.d;
            if (dist > negRadius) {
                hidden = false;
                break;
            }
        }
        if (hidden) {
            ++self->dword84;
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// Fused parallel BinTreeCuller + QuadTreeCuller + SSE2 frustum & inlined getters
// ---------------------------------------------------------------------------

struct alignas(16) FrustumSSE {
    __m128 nx0, ny0, nz0, d0; // planes 4, 5, 0, 1
    __m128 nx1, ny1, nz1, d1; // planes 2, 3, 2, 3
};

inline FrustumSSE buildFrustumSSE(const Plane3* p) {
    FrustumSSE f;
    f.nx0 = _mm_set_ps(p[1].normal.x, p[0].normal.x, p[5].normal.x, p[4].normal.x);
    f.ny0 = _mm_set_ps(p[1].normal.y, p[0].normal.y, p[5].normal.y, p[4].normal.y);
    f.nz0 = _mm_set_ps(p[1].normal.z, p[0].normal.z, p[5].normal.z, p[4].normal.z);
    f.d0  = _mm_set_ps(p[1].d,        p[0].d,        p[5].d,        p[4].d);
    f.nx1 = _mm_set_ps(p[3].normal.x, p[2].normal.x, p[3].normal.x, p[2].normal.x);
    f.ny1 = _mm_set_ps(p[3].normal.y, p[2].normal.y, p[3].normal.y, p[2].normal.y);
    f.nz1 = _mm_set_ps(p[3].normal.z, p[2].normal.z, p[3].normal.z, p[2].normal.z);
    f.d1  = _mm_set_ps(p[3].d,        p[2].d,        p[3].d,        p[2].d);
    return f;
}

inline bool frustumInsideSphereSSE(const FrustumSSE& f, const Vec3& pos, float radius) {
    const __m128 px = _mm_set1_ps(pos.x);
    const __m128 py = _mm_set1_ps(pos.y);
    const __m128 pz = _mm_set1_ps(pos.z);
    const __m128 r  = _mm_set1_ps(radius);
    const __m128 d0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx0, px), _mm_mul_ps(f.ny0, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz0, pz), f.d0));
    if (_mm_movemask_ps(_mm_cmpnle_ps(d0, r)) != 0) return false;
    const __m128 d1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx1, px), _mm_mul_ps(f.ny1, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz1, pz), f.d1));
    return _mm_movemask_ps(_mm_cmpnle_ps(d1, r)) == 0;
}

inline bool frustumTestNodeSSE(const FrustumSSE& f, const Vec3& pos, float radius, bool& fullyInside) {
    const __m128 px = _mm_set1_ps(pos.x);
    const __m128 py = _mm_set1_ps(pos.y);
    const __m128 pz = _mm_set1_ps(pos.z);
    const __m128 r  = _mm_set1_ps(radius);
    const __m128 d0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx0, px), _mm_mul_ps(f.ny0, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz0, pz), f.d0));
    if (_mm_movemask_ps(_mm_cmpnle_ps(d0, r)) != 0) return false;
    const __m128 d1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx1, px), _mm_mul_ps(f.ny1, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz1, pz), f.d1));
    if (_mm_movemask_ps(_mm_cmpnle_ps(d1, r)) != 0) return false;
    const __m128 negR = _mm_set1_ps(-radius);
    const int inMask = _mm_movemask_ps(_mm_and_ps(_mm_cmplt_ps(d0, negR), _mm_cmplt_ps(d1, negR)));
    fullyInside = (inMask == 0xF);
    return true;
}

inline const Vec3& fastObjectAbsolutePosition(void* obj, uint32_t flags) {
    if ((flags & 0x00080000u) == 0 && g_fnObjGetAbsPos && vtblOf(obj)[0x68 / 4] == g_fnObjGetAbsPos) {
        return *reinterpret_cast<const Vec3*>(static_cast<const uint8_t*>(obj) + 0xB8);
    }
    return objectAbsolutePosition(obj);
}

inline float fastObjectVisualBoundingRadius(void* obj, uint32_t flags) {
    if ((flags & 0x00040001u) == 0 && g_fnObjGetVisRad && vtblOf(obj)[0x90 / 4] == g_fnObjGetVisRad) {
        return *reinterpret_cast<const float*>(static_cast<const uint8_t*>(obj) + 0xE8);
    }
    return objectVisualBoundingRadius(obj);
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

struct alignas(16) FusedGridCullCtx {
    FrustumSSE frustumSse;
    ObjectManagerRaw* self;
    const void* frustum;
    const Plane3* planes;
    void* predicator;
    bool predIsFlag;
    uint32_t predMask;
    bool frustumTestEachObject;
    CullConstsRaw baseConsts;
    float cullConstVal;
    float cullConstPcoVal;
    float subCullConstVal;
    float subMinCullVal;
    const FlatBinNode* flatNodes;
    const FlatBinLeaf* flatLeaves;
    const FlatGridTask* flatTasks;
    uint32_t flatTaskCount;
    void* cullerB;
    const QuadMirrorEntry* quadEntries;
    uint32_t quadEntryCount;
    bool useQuadMirror;
};

inline bool evalPredicate(void* obj, uint32_t flags, const FusedGridCullCtx* ctx) {
    if (!ctx->predicator) return true;
    if (ctx->predIsFlag) return (flags & ctx->predMask) == ctx->predMask;
    using FnPred = bool (__attribute__((thiscall)) *)(void*, void*);
    return reinterpret_cast<FnPred>(vtblOf(ctx->predicator)[0])(ctx->predicator, obj);
}

inline void applyGeomOpacityFast(void* geom, float fade, float baseOp) {
    auto* gb = static_cast<uint8_t*>(geom);
    if (*reinterpret_cast<const float*>(gb + 0x2C) != fade) {
        *reinterpret_cast<float*>(gb + 0x2C) = fade;
    }
    const float opacity = fade * baseOp;
    if (*reinterpret_cast<void**>(geom) == g_vtableStaticMesh) {
        if (*reinterpret_cast<const float*>(gb + 0x1E8) != opacity) {
            *reinterpret_cast<float*>(gb + 0x1E8) = opacity;
        }
    } else {
        geomSetOpacity(geom, opacity);
    }
}

inline bool fastSetCullFade(void* obj, void* geom, const Vec3& pos, float scaledRadius, const CullConstsRaw& fc) {
    const float dx = fc.cameraX - pos.x;
    const float dy = fc.cameraY - pos.y;
    const float dz = fc.cameraZ - pos.z;
    const float radiusSq = scaledRadius * scaledRadius;
    float distSq = dz * dz + dy * dy + dx * dx - radiusSq;
    if (distSq < 0.0f) distSq = 0.0f;

    const float areaTerm = radiusSq * 3.1415927f * fc.distanceCullConst;
    const float threshold = (areaTerm > fc.minCullDistance) ? areaTerm : fc.minCullDistance;
    const float outer = scaledRadius + fc.radiusBias;

    auto* gb = static_cast<uint8_t*>(geom);
    const float baseOp = *reinterpret_cast<const float*>(gb + 0x28);

    if (distSq > outer * outer || distSq > 1.2f * threshold) {
        const float cur = *reinterpret_cast<const float*>(gb + 0x2C);
        if (*reinterpret_cast<void**>(geom) == g_vtableStaticMesh) {
            if (cur != 0.0f) {
                *reinterpret_cast<float*>(gb + 0x2C) = 0.0f;
                *reinterpret_cast<float*>(gb + 0x1E8) = 0.0f;
            }
        } else {
            applyGeomOpacityFast(geom, 0.0f, baseOp);
        }
        return false;
    }

    const float inner = 0.8f * threshold;
    if (!(distSq > inner)) {
        const float cur = *reinterpret_cast<const float*>(gb + 0x2C);
        if (*reinterpret_cast<void**>(geom) == g_vtableStaticMesh) {
            if (cur != 1.0f) {
                *reinterpret_cast<float*>(gb + 0x2C) = 1.0f;
                *reinterpret_cast<float*>(gb + 0x1E8) = baseOp;
            }
        } else {
            if (cur != 1.0f) *reinterpret_cast<float*>(gb + 0x2C) = 1.0f;
            geomSetOpacity(geom, baseOp);
        }
        return true;
    }

    const float cur = *reinterpret_cast<const float*>(gb + 0x2C);
    if (!(distSq > threshold)) {
        if (!(cur < 1.0f)) {
            return cur > 0.0f;
        }
        const float target = 1.0f - (distSq - inner) / (0.2f * distSq);
        const float rateLimited = cur + 4.0f * fc.fadeStep;
        float fade = (rateLimited > target) ? rateLimited : target;
        if (fade > 1.0f) fade = 1.0f;
        applyGeomOpacityFast(geom, fade, baseOp);
        return fade > 0.0f;
    } else {
        if (!(cur > 0.0f)) {
            return false;
        }
        const float target = 1.0f - (distSq - threshold) / (0.2f * distSq);
        const float rateLimited = cur - 4.0f * fc.fadeStep;
        float fade = (rateLimited < target) ? rateLimited : target;
        if (fade < 0.0f) fade = 0.0f;
        applyGeomOpacityFast(geom, fade, baseOp);
        return fade > 0.0f;
    }
}

void fastCullChild(void* obj, const CullConstsRaw& parentC, const CullConstsRaw& parentSC,
                   const FusedGridCullCtx* ctx, std::vector<void*>& out) {
    const uint32_t flags = objectFlags(obj);
    if ((flags & 1u) != 0) return;
    if (!evalPredicate(obj, flags, ctx)) return;

    const CullConstsRaw* selC = &parentC;
    const CullConstsRaw* selSC = &parentSC;
    CullConstsRaw localC;
    CullConstsRaw localSC;

    void* const tmpl = objectTemplate(obj);
    const uint32_t classId = tmplClassId(tmpl);
    float cachedVisRad = -1.0f;
    float cachedCullScale = -1.0f;

    if (classId == g_cidSoldierTemplate || classId == g_cidPcoTemplate) {
        localC = parentC;
        localSC = parentSC;
        localC.distanceCullConst = ctx->cullConstPcoVal;
        localSC.distanceCullConst = ctx->subCullConstVal;
        localSC.minCullDistance = parentC.minCullDistance * 0.25f;
        cachedVisRad = fastObjectVisualBoundingRadius(obj, flags);
        cachedCullScale = fastTmplCullRadiusScale(tmpl);
        const float thr = cachedCullScale * cachedVisRad * 0.8f;
        localC.radiusThreshold = thr;
        localSC.radiusThreshold = thr;
        selC = &localC;
        selSC = &localSC;
    }

    void* const geom = objectGeometry(obj);
    if (geom) {
        const float visRad = (cachedVisRad >= 0.0f) ? cachedVisRad : fastObjectVisualBoundingRadius(obj, flags);
        const float cullScale = (cachedCullScale >= 0.0f) ? cachedCullScale : fastTmplCullRadiusScale(tmpl);
        const float scaledRadius = cullScale * visRad;
        const CullConstsRaw* fc = (selC->radiusThreshold > scaledRadius) ? selSC : selC;
        const Vec3& pos = fastObjectAbsolutePosition(obj, flags);
        if (!fastSetCullFade(obj, geom, pos, scaledRadius, *fc)) return;
    }

    out.push_back(obj);

    if ((flags & 0x00800000u) != 0) {
        for (void* ch = fastObjectChild(obj); ch; ch = objectSibling(ch)) {
            fastCullChild(ch, *selC, *selSC, ctx, out);
        }
    }
}

inline void fastCullRootWithBounds(void* obj, uint32_t flags, const Vec3& pos, float visRad,
                                   const FusedGridCullCtx* ctx, std::vector<void*>& out) {
    void* const tmpl = objectTemplate(obj);
    const uint32_t classId = tmplClassId(tmpl);
    const bool isPcoOrSoldier = (classId == g_cidPcoTemplate || classId == g_cidSoldierTemplate);

    void* const geom = objectGeometry(obj);
    const bool hasChildren = (flags & 0x00800000u) != 0;

    CullConstsRaw c = ctx->baseConsts;
    c.distanceCullConst = isPcoOrSoldier ? ctx->cullConstPcoVal : ctx->cullConstVal;

    if (geom || hasChildren) {
        const float cullScale = fastTmplCullRadiusScale(tmpl);
        const float scaledRadius = cullScale * visRad;
        const float thr = scaledRadius * 0.8f;
        c.radiusThreshold = thr;

        if (geom) {
            if (thr > scaledRadius) {
                CullConstsRaw sc = ctx->baseConsts;
                sc.distanceCullConst = ctx->subCullConstVal;
                sc.minCullDistance = ctx->subMinCullVal;
                sc.radiusThreshold = thr;
                if (!fastSetCullFade(obj, geom, pos, scaledRadius, sc)) return;
            } else {
                if (!fastSetCullFade(obj, geom, pos, scaledRadius, c)) return;
            }
        }
    }

    out.push_back(obj);

    if (hasChildren) {
        CullConstsRaw sc = ctx->baseConsts;
        sc.distanceCullConst = ctx->subCullConstVal;
        sc.minCullDistance = ctx->subMinCullVal;
        sc.radiusThreshold = c.radiusThreshold;
        for (void* ch = fastObjectChild(obj); ch; ch = objectSibling(ch)) {
            fastCullChild(ch, c, sc, ctx, out);
        }
    }
}

inline void fastCullRoot(void* obj, bool whollyInside, const FusedGridCullCtx* ctx, std::vector<void*>& out) {
    const uint32_t flags = objectFlags(obj);
    if ((flags & 1u) != 0) return;
    if (!evalPredicate(obj, flags, ctx)) return;

    float visRad = 0.0f;
    Vec3 pos{};
    bool hasPos = false;
    bool hasRad = false;

    if (!whollyInside && ctx->frustumTestEachObject) {
        visRad = fastObjectVisualBoundingRadius(obj, flags);
        pos = fastObjectAbsolutePosition(obj, flags);
        hasRad = true;
        hasPos = true;
        if (!frustumInsideSphereSSE(ctx->frustumSse, pos, visRad)) return;
    }

    if (!hasRad) visRad = fastObjectVisualBoundingRadius(obj, flags);
    if (!hasPos) pos = fastObjectAbsolutePosition(obj, flags);
    fastCullRootWithBounds(obj, flags, pos, visRad, ctx, out);
}

// Fast leaf cull using pre-packed FlatBinLeaf (eliminates tmpl/pos/visRad cache misses & virtual calls)
inline void fastCullFlatLeaf(const FlatBinLeaf& leaf, bool whollyInside,
                             const FusedGridCullCtx* ctx, std::vector<void*>& out) {
    void* const obj = leaf.obj;
    if (!obj) return;
    const uint32_t flags = objectFlags(obj);
    if ((flags & 1u) != 0) return;
    if (!evalPredicate(obj, flags, ctx)) return;

    void* const geom = objectGeometry(obj);
    const bool posFresh = ((flags & 0x00080000u) == 0) && ((leaf.bits & 2u) != 0);
    const bool radFresh = (geom == leaf.geom) && ((flags & 0x00040001u) == 0) && ((leaf.bits & 4u) != 0);

    float visRad = leaf.visRad;
    Vec3 pos = leaf.pos;
    bool hasPos = posFresh;
    bool hasRad = radFresh;

    if (!whollyInside && ctx->frustumTestEachObject) {
        if (!hasRad) { visRad = objectVisualBoundingRadius(obj); hasRad = true; }
        if (!hasPos) { pos = objectAbsolutePosition(obj); hasPos = true; }
        if (!frustumInsideSphereSSE(ctx->frustumSse, pos, visRad)) return;
    }

    const bool hasChildren = (flags & 0x00800000u) != 0;
    const bool isPcoOrSoldier = (leaf.bits & 1u) != 0;

    if (geom || hasChildren) {
        if (!hasRad) visRad = objectVisualBoundingRadius(obj);
        const float scaledRadius = leaf.cullScale * visRad;

        CullConstsRaw c = ctx->baseConsts;
        c.distanceCullConst = isPcoOrSoldier ? ctx->cullConstPcoVal : ctx->cullConstVal;
        const float thr = scaledRadius * 0.8f;
        c.radiusThreshold = thr;

        if (geom) {
            if (!hasPos) pos = objectAbsolutePosition(obj);
            if (thr > scaledRadius) {
                CullConstsRaw sc = ctx->baseConsts;
                sc.distanceCullConst = ctx->subCullConstVal;
                sc.minCullDistance = ctx->subMinCullVal;
                sc.radiusThreshold = thr;
                if (!fastSetCullFade(obj, geom, pos, scaledRadius, sc)) return;
            } else {
                if (!fastSetCullFade(obj, geom, pos, scaledRadius, c)) return;
            }
        }

        out.push_back(obj);

        if (hasChildren) {
            CullConstsRaw sc = ctx->baseConsts;
            sc.distanceCullConst = ctx->subCullConstVal;
            sc.minCullDistance = ctx->subMinCullVal;
            sc.radiusThreshold = thr;
            for (void* ch = fastObjectChild(obj); ch; ch = objectSibling(ch)) {
                fastCullChild(ch, c, sc, ctx, out);
            }
        }
        return;
    }

    out.push_back(obj);
}

inline FlatBinLeaf makeFlatBinLeaf(void* obj) {
    FlatBinLeaf leaf{};
    leaf.obj = obj;
    if (obj) {
        const uint32_t flags = objectFlags(obj);
        leaf.geom = objectGeometry(obj);
        leaf.pos = fastObjectAbsolutePosition(obj, flags);
        leaf.visRad = fastObjectVisualBoundingRadius(obj, flags);
        void* tmpl = objectTemplate(obj);
        leaf.cullScale = tmpl ? fastTmplCullRadiusScale(tmpl) : 1.0f;
        uint32_t bits = 0u;
        if (tmpl) {
            const uint32_t cid = tmplClassId(tmpl);
            if (cid == g_cidPcoTemplate || cid == g_cidSoldierTemplate) bits |= 1u;
        }
        void** vt = vtblOf(obj);
        if (g_fnObjGetAbsPos && vt[0x68 / 4] == g_fnObjGetAbsPos) bits |= 2u;
        if (g_fnObjGetVisRad && vt[0x90 / 4] == g_fnObjGetVisRad) bits |= 4u;
        leaf.bits = bits;
    }
    return leaf;
}

bool buildFlatBinRec(BinTreeNodeRaw* raw, FlatBinCache& cache, uint32_t depth, uint32_t& outIdx) {
    if (!raw || depth > 128u) return false;
    // Single-child internal node: flatten directly so traversals keep the
    // invariant that rightIdx != 0xFFFFFFFFu has valid left (idx+1) and right children.
    if ((raw->left != nullptr) != (raw->right != nullptr)) {
        return buildFlatBinRec(raw->left ? raw->left : raw->right, cache, depth + 1u, outIdx);
    }
    const uint32_t idx = static_cast<uint32_t>(cache.nodes.size());
    const uint32_t lBegin = static_cast<uint32_t>(cache.leaves.size());
    cache.nodes.push_back(FlatBinNode{raw->position, raw->radius, 0xFFFFFFFFu, lBegin, lBegin, 0u});
    if (raw->left && raw->right) {
        uint32_t leftIdx = 0u;
        uint32_t rightIdx = 0u;
        if (!buildFlatBinRec(raw->left, cache, depth + 1u, leftIdx)) return false; // placed at idx + 1
        if (!buildFlatBinRec(raw->right, cache, depth + 1u, rightIdx)) return false;
        cache.nodes[idx].rightIdx = rightIdx;
        cache.nodes[idx].leafEnd = static_cast<uint32_t>(cache.leaves.size());
    } else {
        const uint32_t leafIdx = static_cast<uint32_t>(cache.leaves.size());
        cache.leaves.push_back(makeFlatBinLeaf(raw->object));
        cache.cullerObjToLeaf[raw] = leafIdx;
        cache.nodes[idx].leafEnd = static_cast<uint32_t>(cache.leaves.size());
    }
    outIdx = idx;
    return true;
}

FlatBinCache* ensureFlatBinTree(void* culler) {
    if (!culler || !g_binTreeHooksInstalled) return nullptr;
    BinTreeNodeRaw* root = *reinterpret_cast<BinTreeNodeRaw**>(static_cast<uint8_t*>(culler) + 0x08);
    FlatBinCache* cache = findOrAllocFlatCache(culler);
    if (!cache) return nullptr;
    if (!root) {
        cache->nodes.clear();
        cache->leaves.clear();
        cache->extraLeaves.clear();
        cache->cullerObjToLeaf.clear();
        cache->tombstones = 0;
        cache->cachedRoot = nullptr;
        cache->dirty = false;
        return cache;
    }
    if (!cache->dirty &&
        cache->cachedRoot == root &&
        cache->extraLeaves.size() < kMaxFlatExtraLeaves &&
        cache->tombstones < kMaxFlatTombstones) {
        return cache;
    }
    cache->nodes.clear();
    cache->leaves.clear();
    cache->extraLeaves.clear();
    cache->cullerObjToLeaf.clear();
    cache->tombstones = 0;
    if (cache->nodes.capacity() < 4096) cache->nodes.reserve(16384);
    if (cache->leaves.capacity() < 2048) cache->leaves.reserve(8192);
    if (cache->cullerObjToLeaf.bucket_count() < 2048) cache->cullerObjToLeaf.reserve(8192);
    uint32_t rootIdx = 0u;
    if (!buildFlatBinRec(root, *cache, 0u, rootIdx)) {
        invalidateFlatCache(culler, false);
        return nullptr;
    }
    cache->cachedRoot = root;
    cache->dirty = false;
    ++g_statFlatRebuilds;
    return cache;
}

void traverseFlatBinSubtree(uint32_t startIdx, const FusedGridCullCtx* ctx, std::vector<void*>& out) {
    const FlatBinNode* nodes = ctx->flatNodes;
    const FlatBinLeaf* leaves = ctx->flatLeaves;
    uint32_t stack[128];
    int sp = 0;
    stack[sp++] = startIdx;

    while (sp > 0) {
        const uint32_t idx = stack[--sp];
        const FlatBinNode& n = nodes[idx];

        bool inside = false;
        if (!frustumTestNodeSSE(ctx->frustumSse, n.position, n.radius, inside)) {
            continue;
        }

        if (inside) {
            // Subtree is wholly inside frustum: scan contiguous leaf slice directly!
            for (uint32_t li = n.leafBegin; li < n.leafEnd; ++li) {
                fastCullFlatLeaf(leaves[li], true, ctx, out);
            }
        } else if (n.rightIdx != 0xFFFFFFFFu) {
            if (sp + 2 <= 128) {
                stack[sp++] = n.rightIdx;
                stack[sp++] = idx + 1u;
            } else {
                traverseFlatBinSubtree(idx + 1u, ctx, out);
                traverseFlatBinSubtree(n.rightIdx, ctx, out);
            }
        } else {
            fastCullFlatLeaf(leaves[n.leafBegin], false, ctx, out);
        }
    }
}

void fusedGridWorkerSlice(uint32_t begin, uint32_t end, uint32_t workerIdx, void* rawCtx) {
    auto* ctx = static_cast<FusedGridCullCtx*>(rawCtx);
    const uint32_t wIdx = (workerIdx < kMaxGridWorkers) ? workerIdx : 0u;
    std::vector<void*>& wOut = g_gridVecOut[wIdx].v;

    for (uint32_t t = begin; t < end; ++t) {
        if (t == 0 && ctx->cullerB) {
            if (ctx->useQuadMirror) {
                const QuadMirrorEntry* entries = ctx->quadEntries;
                const uint32_t count = ctx->quadEntryCount;
                for (uint32_t i = 0; i < count; ++i) {
                    if (i + 4u < count && entries[i + 4u].obj) {
                        _mm_prefetch(static_cast<const char*>(entries[i + 4u].obj), _MM_HINT_T0);
                    }
                    void* obj = entries[i].obj;
                    if (!obj) continue;
                    const uint32_t flags = objectFlags(obj);
                    if ((flags & 1u) != 0) continue;
                    if (ctx->predIsFlag && (flags & ctx->predMask) != ctx->predMask) continue;
                    const float visRad = fastObjectVisualBoundingRadius(obj, flags);
                    const Vec3& pos = fastObjectAbsolutePosition(obj, flags);
                    if (!frustumInsideSphereSSE(ctx->frustumSse, pos, visRad)) continue;
                    fastCullRootWithBounds(obj, flags, pos, visRad, ctx, wOut);
                }
            } else {
                // Task 0 runs QuadTreeCuller in parallel with FlatBinTree tasks on other workers.
                ObjectManagerRaw* self = ctx->self;
                self->rendAllVisibleObjects.last = self->rendAllVisibleObjects.first;
                self->rendVisibleObjects.last = self->rendVisibleObjects.first;
                reinterpret_cast<FnCullerGetObjects>(vtblOf(ctx->cullerB)[0x34 / 4])(
                    ctx->cullerB, ctx->frustum, &self->rendVisibleObjects, &self->rendAllVisibleObjects, ctx->predicator);
                for (void** p = self->rendVisibleObjects.first; p != self->rendVisibleObjects.last; ++p) {
                    fastCullRoot(*p, true, ctx, wOut);
                }
                for (void** p = self->rendAllVisibleObjects.first; p != self->rendAllVisibleObjects.last; ++p) {
                    fastCullRoot(*p, false, ctx, wOut);
                }
            }
        } else {
            const uint32_t btIdx = ctx->cullerB ? (t - 1u) : t;
            const FlatGridTask& ft = ctx->flatTasks[btIdx];
            if (ft.isLeafSlice) {
                const FlatBinLeaf* leaves = ctx->flatLeaves;
                for (uint32_t li = ft.leafBegin; li < ft.leafEnd; ++li) {
                    fastCullFlatLeaf(leaves[li], true, ctx, wOut);
                }
            } else {
                traverseFlatBinSubtree(ft.nodeIdx, ctx, wOut);
            }
        }
    }
}

void traverseFlatBinRootOnlyFrom(uint32_t startIdx, const FlatBinCache& cache,
                                 const FrustumSSE& frustumSse,
                                 void* predicator, bool predIsFlag, uint32_t predMask,
                                 bool frustumTestEachObject, std::vector<void*>& out,
                                 uint32_t& partialCount) {
    const FlatBinNode* nodes = cache.nodes.data();
    const FlatBinLeaf* leaves = cache.leaves.data();
    uint32_t stack[128];
    int sp = 0;
    stack[sp++] = startIdx;

    using FnPred = bool (__attribute__((thiscall)) *)(void*, void*);

    auto emitLeaf = [&](const FlatBinLeaf& leaf, bool inside) {
        void* obj = leaf.obj;
        if (!obj) return;
        const uint32_t flags = objectFlags(obj);
        if (predicator) {
            if (predIsFlag) {
                if ((flags & predMask) != predMask) return;
            } else if (!reinterpret_cast<FnPred>(vtblOf(predicator)[0])(predicator, obj)) {
                return;
            }
        }
        if (!inside) {
            ++partialCount;
            if (frustumTestEachObject) {
                void* geom = objectGeometry(obj);
                const float visRad = (geom == leaf.geom && (flags & 0x00040001u) == 0 && (leaf.bits & 4u))
                                         ? leaf.visRad : objectVisualBoundingRadius(obj);
                const Vec3& pos = ((flags & 0x00080000u) == 0 && (leaf.bits & 2u))
                                      ? leaf.pos : objectAbsolutePosition(obj);
                if (!frustumInsideSphereSSE(frustumSse, pos, visRad)) return;
            }
        }
        out.push_back(obj);
    };

    while (sp > 0) {
        const uint32_t idx = stack[--sp];
        const FlatBinNode& n = nodes[idx];
        bool inside = false;
        if (!frustumTestNodeSSE(frustumSse, n.position, n.radius, inside)) {
            continue;
        }
        if (inside) {
            for (uint32_t li = n.leafBegin; li < n.leafEnd; ++li) {
                emitLeaf(leaves[li], true);
            }
        } else if (n.rightIdx != 0xFFFFFFFFu) {
            if (sp + 2 <= 128) {
                stack[sp++] = n.rightIdx;
                stack[sp++] = idx + 1u;
            } else {
                traverseFlatBinRootOnlyFrom(idx + 1u, cache, frustumSse, predicator, predIsFlag, predMask, frustumTestEachObject, out, partialCount);
                traverseFlatBinRootOnlyFrom(n.rightIdx, cache, frustumSse, predicator, predIsFlag, predMask, frustumTestEachObject, out, partialCount);
            }
        } else {
            emitLeaf(leaves[n.leafBegin], false);
        }
    }
}

void traverseFlatBinRootOnly(const FlatBinCache& cache, const FrustumSSE& frustumSse,
                             void* predicator, bool predIsFlag, uint32_t predMask,
                             bool frustumTestEachObject, std::vector<void*>& out,
                             uint32_t& partialCount) {
    if (!cache.nodes.empty()) {
        traverseFlatBinRootOnlyFrom(0u, cache, frustumSse, predicator, predIsFlag, predMask,
                                    frustumTestEachObject, out, partialCount);
    }
    if (!cache.extraLeaves.empty()) {
        using FnPred = bool (__attribute__((thiscall)) *)(void*, void*);
        for (const FlatBinLeaf& leaf : cache.extraLeaves) {
            void* obj = leaf.obj;
            if (!obj) continue;
            const uint32_t flags = objectFlags(obj);
            if (predicator) {
                if (predIsFlag) {
                    if ((flags & predMask) != predMask) continue;
                } else if (!reinterpret_cast<FnPred>(vtblOf(predicator)[0])(predicator, obj)) {
                    continue;
                }
            }
            ++partialCount;
            if (frustumTestEachObject) {
                void* geom = objectGeometry(obj);
                const float visRad = (geom == leaf.geom && (flags & 0x00040001u) == 0 && (leaf.bits & 4u))
                                         ? leaf.visRad : objectVisualBoundingRadius(obj);
                const Vec3& pos = ((flags & 0x00080000u) == 0 && (leaf.bits & 2u))
                                      ? leaf.pos : objectAbsolutePosition(obj);
                if (!frustumInsideSphereSSE(frustumSse, pos, visRad)) continue;
            }
            out.push_back(obj);
        }
    }
}

// QuadTreeCuller vtable hooks (flat mobile mirror for cullerB)
void* __attribute__((thiscall)) hookQuadTreeCreateObject(void* self, const Vec3* pos, float radius, void* obj) {
    void* ret = g_origQuadCreate(self, pos, radius, obj);
    if (ret && self) {
        AcquireSRWLockExclusive(&g_quadMirrorLock);
        if (QuadMirror* m = findOrAllocQuadMirrorLocked(self)) {
            auto it = m->objToIdx.find(ret);
            if (it != m->objToIdx.end()) {
                m->entries[it->second].obj = obj;
            } else {
                const uint32_t idx = static_cast<uint32_t>(m->entries.size());
                m->entries.push_back(QuadMirrorEntry{ret, obj});
                m->objToIdx.emplace(ret, idx);
            }
        }
        ReleaseSRWLockExclusive(&g_quadMirrorLock);
    }
    return ret;
}

void __attribute__((thiscall)) hookQuadTreeDestroyObject(void* self, void* cullerObj) {
    g_origQuadDestroy(self, cullerObj);
    if (cullerObj && self) {
        AcquireSRWLockExclusive(&g_quadMirrorLock);
        if (QuadMirror* m = findQuadMirrorLocked(self)) {
            auto it = m->objToIdx.find(cullerObj);
            if (it != m->objToIdx.end()) {
                const uint32_t idx = it->second;
                const uint32_t lastIdx = static_cast<uint32_t>(m->entries.size() - 1u);
                if (idx != lastIdx) {
                    const QuadMirrorEntry moved = m->entries[lastIdx];
                    m->entries[idx] = moved;
                    m->objToIdx[moved.cullerObj] = idx;
                }
                m->entries.pop_back();
                m->objToIdx.erase(it);
            }
        }
        ReleaseSRWLockExclusive(&g_quadMirrorLock);
    }
}

void __attribute__((thiscall)) hookQuadTreeClear(void* self) {
    g_origQuadClear(self);
    if (self) {
        AcquireSRWLockExclusive(&g_quadMirrorLock);
        if (QuadMirror* m = findQuadMirrorLocked(self)) {
            m->entries.clear();
            m->objToIdx.clear();
        }
        ReleaseSRWLockExclusive(&g_quadMirrorLock);
    }
}

void* __attribute__((thiscall)) hookQuadTreeDtor(void* self, uint32_t flags) {
    if (self) {
        AcquireSRWLockExclusive(&g_quadMirrorLock);
        if (QuadMirror* m = findQuadMirrorLocked(self)) {
            m->entries.clear();
            m->objToIdx.clear();
            m->culler = nullptr;
        }
        ReleaseSRWLockExclusive(&g_quadMirrorLock);
    }
    return g_origQuadDtor(self, flags);
}

// BinTreeCuller vtable hooks (incremental tombstone/extraLeaves + fast FlatBinTree getObjects(Frustum))
void* __attribute__((thiscall)) hookBinTreeCreateObject(void* self, const Vec3* pos, float radius, void* obj) {
    if (isBinTreeLocked(self)) {
        invalidateFlatCache(self, false);
        return g_origBinTreeCreate(self, pos, radius, obj);
    }
    void* ret = g_origBinTreeCreate(self, pos, radius, obj);
    if (ret) {
        if (FlatBinCache* cache = findFlatCache(self)) {
            if (!cache->dirty) {
                BinTreeNodeRaw* curRoot = *reinterpret_cast<BinTreeNodeRaw**>(static_cast<uint8_t*>(self) + 0x08);
                if (cache->cachedRoot != curRoot || cache->extraLeaves.size() >= kMaxFlatExtraLeaves) {
                    invalidateFlatCache(self, false);
                } else {
                    const uint32_t eIdx = static_cast<uint32_t>(cache->extraLeaves.size());
                    cache->extraLeaves.push_back(makeFlatBinLeaf(obj));
                    auto existing = cache->cullerObjToLeaf.find(ret);
                    if (existing != cache->cullerObjToLeaf.end()) {
                        const uint32_t encoded = existing->second;
                        if (encoded & kExtraLeafBit) {
                            const uint32_t ei = encoded & ~kExtraLeafBit;
                            if (ei < cache->extraLeaves.size() && cache->extraLeaves[ei].obj != nullptr) {
                                cache->extraLeaves[ei].obj = nullptr;
                                ++cache->tombstones;
                            }
                        } else if (encoded < cache->leaves.size() && cache->leaves[encoded].obj != nullptr) {
                            cache->leaves[encoded].obj = nullptr;
                            ++cache->tombstones;
                        }
                        existing->second = kExtraLeafBit | eIdx;
                        if (cache->tombstones >= kMaxFlatTombstones) {
                            cache->dirty = true;
                        }
                    } else {
                        cache->cullerObjToLeaf[ret] = kExtraLeafBit | eIdx;
                    }
                }
            }
        }
    }
    return ret;
}

void __attribute__((thiscall)) hookBinTreeDestroyObject(void* self, void* cullerObj) {
    if (isBinTreeLocked(self)) {
        invalidateFlatCache(self, false);
        g_origBinTreeDestroy(self, cullerObj);
        return;
    }
    if (cullerObj) {
        if (FlatBinCache* cache = findFlatCache(self)) {
            if (!cache->dirty) {
                auto it = cache->cullerObjToLeaf.find(cullerObj);
                if (it != cache->cullerObjToLeaf.end()) {
                    const uint32_t encoded = it->second;
                    cache->cullerObjToLeaf.erase(it);
                    if (encoded & kExtraLeafBit) {
                        const uint32_t ei = encoded & ~kExtraLeafBit;
                        if (ei < cache->extraLeaves.size() && cache->extraLeaves[ei].obj != nullptr) {
                            cache->extraLeaves[ei].obj = nullptr;
                            ++cache->tombstones;
                        }
                    } else if (encoded < cache->leaves.size() && cache->leaves[encoded].obj != nullptr) {
                        cache->leaves[encoded].obj = nullptr;
                        ++cache->tombstones;
                    }
                    if (cache->tombstones >= kMaxFlatTombstones) {
                        cache->dirty = true;
                    }
                } else {
                    cache->dirty = true;
                }
            }
        }
    }
    g_origBinTreeDestroy(self, cullerObj);
    if (FlatBinCache* cache = findFlatCache(self)) {
        if (!cache->dirty) {
            BinTreeNodeRaw* curRoot = *reinterpret_cast<BinTreeNodeRaw**>(static_cast<uint8_t*>(self) + 0x08);
            if (cache->cachedRoot != curRoot) cache->dirty = true;
        }
    }
}

void* __attribute__((thiscall)) hookBinTreeUpdateObject(void* self, void* cullerObj, const Vec3* pos, float radius) {
    if (isBinTreeLocked(self)) {
        invalidateFlatCache(self, false);
        return g_origBinTreeUpdate(self, cullerObj, pos, radius);
    }
    void* oldObj = nullptr;
    if (cullerObj) {
        if (FlatBinCache* cache = findFlatCache(self)) {
            if (!cache->dirty) {
                auto it = cache->cullerObjToLeaf.find(cullerObj);
                if (it != cache->cullerObjToLeaf.end()) {
                    const uint32_t encoded = it->second;
                    cache->cullerObjToLeaf.erase(it);
                    if (encoded & kExtraLeafBit) {
                        const uint32_t ei = encoded & ~kExtraLeafBit;
                        if (ei < cache->extraLeaves.size()) {
                            oldObj = cache->extraLeaves[ei].obj;
                            if (oldObj) {
                                cache->extraLeaves[ei].obj = nullptr;
                                ++cache->tombstones;
                            }
                        }
                    } else if (encoded < cache->leaves.size()) {
                        oldObj = cache->leaves[encoded].obj;
                        if (oldObj) {
                            cache->leaves[encoded].obj = nullptr;
                            ++cache->tombstones;
                        }
                    }
                } else {
                    cache->dirty = true;
                }
            }
        }
    }
    void* ret = g_origBinTreeUpdate(self, cullerObj, pos, radius);
    if (FlatBinCache* cache = findFlatCache(self)) {
        if (!cache->dirty) {
            BinTreeNodeRaw* curRoot = *reinterpret_cast<BinTreeNodeRaw**>(static_cast<uint8_t*>(self) + 0x08);
            if (!ret || cache->cachedRoot != curRoot ||
                cache->extraLeaves.size() >= kMaxFlatExtraLeaves ||
                cache->tombstones >= kMaxFlatTombstones) {
                cache->dirty = true;
            } else {
                BinTreeNodeRaw* node = reinterpret_cast<BinTreeNodeRaw*>(ret);
                if (node->left != nullptr || node->right != nullptr) {
                    cache->dirty = true;
                } else {
                    void* obj = node->object;
                    if (!obj) obj = oldObj;
                    const uint32_t eIdx = static_cast<uint32_t>(cache->extraLeaves.size());
                    cache->extraLeaves.push_back(makeFlatBinLeaf(obj));
                    cache->cullerObjToLeaf[ret] = kExtraLeafBit | eIdx;
                }
            }
        }
    }
    return ret;
}

void __attribute__((thiscall)) hookBinTreeOptimize(void* self) {
    invalidateFlatCache(self, false);
    g_origBinTreeOptimize(self);
}
void __attribute__((thiscall)) hookBinTreeClear(void* self) {
    invalidateFlatCache(self, false);
    g_origBinTreeClear(self);
}
void* __attribute__((thiscall)) hookBinTreeDtor(void* self, uint32_t flags) {
    invalidateFlatCache(self, true);
    return g_origBinTreeDtor(self, flags);
}

void traverseBinTreeGetFrustumFrom(uint32_t startIdx, const FlatBinNode* nodes,
                                   const FlatBinLeaf* leaves, const FrustumSSE& frustumSse,
                                   void* predicator, bool predIsFlag, uint32_t predMask) {
    using FnPred = bool (__attribute__((thiscall)) *)(void*, void*);
    uint32_t stack[128];
    int sp = 0;
    stack[sp++] = startIdx;

    while (sp > 0) {
        const uint32_t idx = stack[--sp];
        const FlatBinNode& n = nodes[idx];
        bool inside = false;
        if (!frustumTestNodeSSE(frustumSse, n.position, n.radius, inside)) {
            continue;
        }
        if (inside) {
            if (!predicator) {
                for (uint32_t li = n.leafBegin; li < n.leafEnd; ++li) {
                    if (leaves[li].obj) g_btFrustVisScratch.push_back(leaves[li].obj);
                }
            } else if (predIsFlag) {
                for (uint32_t li = n.leafBegin; li < n.leafEnd; ++li) {
                    void* obj = leaves[li].obj;
                    if (obj && (objectFlags(obj) & predMask) == predMask) g_btFrustVisScratch.push_back(obj);
                }
            } else {
                for (uint32_t li = n.leafBegin; li < n.leafEnd; ++li) {
                    void* obj = leaves[li].obj;
                    if (obj && reinterpret_cast<FnPred>(vtblOf(predicator)[0])(predicator, obj)) {
                        g_btFrustVisScratch.push_back(obj);
                    }
                }
            }
        } else if (n.rightIdx != 0xFFFFFFFFu) {
            if (sp + 2 <= 128) {
                stack[sp++] = n.rightIdx;
                stack[sp++] = idx + 1u;
            } else {
                traverseBinTreeGetFrustumFrom(idx + 1u, nodes, leaves, frustumSse, predicator, predIsFlag, predMask);
                traverseBinTreeGetFrustumFrom(n.rightIdx, nodes, leaves, frustumSse, predicator, predIsFlag, predMask);
            }
        } else {
            void* obj = leaves[n.leafBegin].obj;
            if (obj) {
                bool ok = true;
                if (predicator) {
                    ok = predIsFlag ? ((objectFlags(obj) & predMask) == predMask)
                                    : reinterpret_cast<FnPred>(vtblOf(predicator)[0])(predicator, obj);
                }
                if (ok) g_btFrustAllScratch.push_back(obj);
            }
        }
    }
}

void __attribute__((thiscall)) hookBinTreeGetObjectsFrustum(void* self, const void* frustum,
                                                            VC71Vector<void*>* visible,
                                                            VC71Vector<void*>* allVisible,
                                                            void* predicator) {
    if (!self || !frustum || !g_ptrVecResize) {
        g_origBinTreeGetFrust(self, frustum, visible, allVisible, predicator);
        return;
    }
    FlatBinCache* cache = ensureFlatBinTree(self);
    if (!cache) {
        g_origBinTreeGetFrust(self, frustum, visible, allVisible, predicator);
        return;
    }
    ++g_statFlatFrustCalls;
    if (cache->nodes.empty() && cache->extraLeaves.empty()) return;

    const Plane3* planes = reinterpret_cast<const Plane3*>(frustum);
    const FrustumSSE frustumSse = buildFrustumSSE(planes);

    bool predIsFlag = false;
    uint32_t predMask = 0;
    if (predicator) {
        void* const pvt = *reinterpret_cast<void**>(predicator);
        if ((g_vtableFlagPredicator && pvt == g_vtableFlagPredicator) ||
            (g_vtableExeFlagPredicator && pvt == g_vtableExeFlagPredicator)) {
            predIsFlag = true;
            predMask = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(predicator) + 0x04);
        }
    }

    g_btFrustVisScratch.clear();
    g_btFrustAllScratch.clear();

    if (!cache->nodes.empty()) {
        traverseBinTreeGetFrustumFrom(0u, cache->nodes.data(), cache->leaves.data(), frustumSse,
                                      predicator, predIsFlag, predMask);
    }
    if (!cache->extraLeaves.empty()) {
        using FnPred = bool (__attribute__((thiscall)) *)(void*, void*);
        for (const FlatBinLeaf& leaf : cache->extraLeaves) {
            void* obj = leaf.obj;
            if (!obj) continue;
            const uint32_t flags = objectFlags(obj);
            if (predicator) {
                if (predIsFlag) {
                    if ((flags & predMask) != predMask) continue;
                } else if (!reinterpret_cast<FnPred>(vtblOf(predicator)[0])(predicator, obj)) {
                    continue;
                }
            }
            void* geom = objectGeometry(obj);
            const float visRad = (geom == leaf.geom && (flags & 0x00040001u) == 0 && (leaf.bits & 4u))
                                     ? leaf.visRad : objectVisualBoundingRadius(obj);
            const Vec3& pos = ((flags & 0x00080000u) == 0 && (leaf.bits & 2u))
                                  ? leaf.pos : objectAbsolutePosition(obj);
            bool inside = false;
            if (!frustumTestNodeSSE(frustumSse, pos, visRad, inside)) continue;
            if (inside) g_btFrustVisScratch.push_back(obj);
            else g_btFrustAllScratch.push_back(obj);
        }
    }

    auto appendToVcVec = [](VC71Vector<void*>* dst, const std::vector<void*>& src) {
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
    };
    appendToVcVec(visible, g_btFrustVisScratch);
    appendToVcVec(allVisible, g_btFrustAllScratch);
}

void runGetObjectsFromGridFast(ObjectManagerRaw* self, bool collision, const void* frustum,
                               VC71Vector<void*>* out, void* predicator,
                               uint32_t frustumTestEachObject, float unused, float fadeStep) {
    // Only accelerate when our thread pool & exe helpers are available.
    if (!self || !frustum || !out || !g_mtCullPrep || !g_pool || !g_pool->active() ||
        !g_ptrVecResize || !g_exeRendererPtr || !*g_exeRendererPtr) {
        ++g_statGridFallbackCalls;
        if (collision) g_origGetFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        else g_origGetNoCollFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        return;
    }

    // Identify ObjectFlagPredicator (both RendDX9.dll and PRBF2.exe vtables) and predicate flags.
    bool predIsFlag = false;
    uint32_t predMask = 0;
    uint32_t predFlags = 0;
    if (predicator) {
        void* const pvt = *reinterpret_cast<void**>(predicator);
        if ((g_vtableFlagPredicator && pvt == g_vtableFlagPredicator) ||
            (g_vtableExeFlagPredicator && pvt == g_vtableExeFlagPredicator)) {
            predIsFlag = true;
            predMask = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(predicator) + 0x04);
            predFlags = predMask;
        } else {
            using FnPredFlags = uint32_t (__attribute__((thiscall)) *)(void*);
            predFlags = reinterpret_cast<FnPredFlags>(vtblOf(predicator)[0x04 / 4])(predicator);
        }
    }

    void* cullerA = collision ? self->gridCuller : self->noCollisionGridCuller;
    void* cullerB = collision ? self->quadTreeCuller : self->noCollisionQuadTreeCuller;

    // Verify cullerA is a BinTreeCuller (or null) and FlatBinTree hooks are active; otherwise fall back cleanly.
    if (cullerA && (!g_binTreeHooksInstalled || !g_vtableBinTreeCuller || *reinterpret_cast<void**>(cullerA) != g_vtableBinTreeCuller)) {
        ++g_statGridFallbackCalls;
        if (collision) g_origGetFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        else g_origGetNoCollFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        return;
    }

    const Plane3* planes = reinterpret_cast<const Plane3*>(frustum);
    const FrustumSSE frustumSse = buildFrustumSSE(planes);

    // Check if QuadTreeCuller (cullerB) can use a synced flat mobile mirror and supported predicate.
    const bool quadMirrorEligible =
        cullerB != nullptr &&
        g_quadTreeHooksInstalled &&
        g_vtableQuadTreeCuller &&
        *reinterpret_cast<void**>(cullerB) == g_vtableQuadTreeCuller &&
        (!predicator || predIsFlag);

    // Fast root-only no-distance-cull path (predFlags & 0x01000000: BF2FrameInterpolator, shadows, etc.).
    if ((predFlags & 0x01000000u) != 0) {
        const int64_t tr0 = qpcNow();
        const bool testEach = (frustumTestEachObject & 0xFFu) != 0;
        // ObjectManager::addObjectToCuller NEVER puts OFHasMobilePhysics (bit 3 = 0x8) objects into
        // BinTreeCuller (cullerA) — they always go into QuadTreeCuller (cullerB). Skipping cullerA
        // eliminates walking thousands of static buildings on BF2FrameInterpolator's twice-per-frame queries.
        const bool skipBinTree = predIsFlag && ((predMask & 0x00000008u) != 0);
        if (skipBinTree) ++g_statGridRootMobileCalls;
        else ++g_statGridRootFullCalls;

        std::vector<void*>& tmpOut = g_gridVecOut[0].v;
        tmpOut.clear();
        uint32_t partialCount = 0;

        if (!skipBinTree && cullerA) {
            FlatBinCache* cache = ensureFlatBinTree(cullerA);
            if (!cache) {
                ++g_statGridFallbackCalls;
                if (collision) g_origGetFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
                else g_origGetNoCollFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
                return;
            }
            traverseFlatBinRootOnly(*cache, frustumSse, predicator, predIsFlag, predMask, testEach, tmpOut, partialCount);
        }

        if (cullerB) {
            bool quadMirrorUsed = false;
            if (quadMirrorEligible) {
                const uint32_t expectedCount = *reinterpret_cast<const uint32_t*>(
                    static_cast<const uint8_t*>(cullerB) + kQuadTree_ObjectCountOff);
                SharedSRWGuard lockGuard(&g_quadMirrorLock);
                if (QuadMirror* m = findQuadMirrorLocked(cullerB)) {
                    if (m->entries.size() == expectedCount) {
                        quadMirrorUsed = true;
                        const QuadMirrorEntry* quadEntries = m->entries.data();
                        const uint32_t quadEntryCount = expectedCount;
                        for (uint32_t i = 0; i < quadEntryCount; ++i) {
                            if (i + 4u < quadEntryCount && quadEntries[i + 4u].obj) {
                                _mm_prefetch(static_cast<const char*>(quadEntries[i + 4u].obj), _MM_HINT_T0);
                            }
                            void* obj = quadEntries[i].obj;
                            if (!obj) continue;
                            const uint32_t flags = objectFlags(obj);
                            if (predIsFlag && (flags & predMask) != predMask) continue;
                            const float visRad = fastObjectVisualBoundingRadius(obj, flags);
                            const Vec3& pos = fastObjectAbsolutePosition(obj, flags);
                            if (!frustumInsideSphereSSE(frustumSse, pos, visRad)) continue;
                            ++partialCount;
                            tmpOut.push_back(obj);
                        }
                    }
                }
            }
            if (quadMirrorUsed) {
                ++g_statQuadFast;
            } else {
                ++g_statQuadFb;
                self->rendAllVisibleObjects.last = self->rendAllVisibleObjects.first;
                self->rendVisibleObjects.last = self->rendVisibleObjects.first;
                reinterpret_cast<FnCullerGetObjects>(vtblOf(cullerB)[0x34 / 4])(
                    cullerB, frustum, &self->rendVisibleObjects, &self->rendAllVisibleObjects, predicator);
                for (void** p = self->rendVisibleObjects.first; p != self->rendVisibleObjects.last; ++p) {
                    tmpOut.push_back(*p);
                }
                const size_t qPart = self->rendAllVisibleObjects.size();
                partialCount += static_cast<uint32_t>(qPart);
                for (void** p = self->rendAllVisibleObjects.first; p != self->rendAllVisibleObjects.last; ++p) {
                    void* obj = *p;
                    if (testEach) {
                        const uint32_t flags = objectFlags(obj);
                        const float visRad = fastObjectVisualBoundingRadius(obj, flags);
                        const Vec3& pos = fastObjectAbsolutePosition(obj, flags);
                        if (!frustumInsideSphereSSE(frustumSse, pos, visRad)) continue;
                    }
                    tmpOut.push_back(obj);
                }
            }
        }

        if (g_rendWhollyVisCount) *g_rendWhollyVisCount += partialCount;

        const uint32_t totalOut = static_cast<uint32_t>(tmpOut.size());
        const size_t outCap = out->first ? static_cast<size_t>(out->end - out->first) : 0u;
        if (totalOut > outCap) {
            g_ptrVecResize(out, totalOut, nullptr);
        } else {
            out->last = out->first + totalOut;
        }
        if (totalOut > 0) {
            std::memcpy(out->first, tmpOut.data(), totalOut * sizeof(void*));
        }

        g_ticksGridRootOnly += (qpcNow() - tr0);
        return;
    }

    // For the worker-thread path, snapshot QuadMirror entries into persistent scratch under shared lock.
    const QuadMirrorEntry* quadEntries = nullptr;
    uint32_t quadEntryCount = 0;
    bool quadMirrorUsed = false;
    if (cullerB) {
        if (quadMirrorEligible) {
            const uint32_t expectedCount = *reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(cullerB) + kQuadTree_ObjectCountOff);
            SharedSRWGuard lockGuard(&g_quadMirrorLock);
            if (QuadMirror* m = findQuadMirrorLocked(cullerB)) {
                if (m->entries.size() == expectedCount) {
                    g_quadMirrorScratch.assign(m->entries.begin(), m->entries.end());
                    quadEntries = g_quadMirrorScratch.data();
                    quadEntryCount = expectedCount;
                    quadMirrorUsed = true;
                }
            }
        }
        if (quadMirrorUsed) ++g_statQuadFast;
        else ++g_statQuadFb;
    }

    const int64_t t0 = qpcNow();
    ++g_statGridFusedCalls;

    // 1. Ensure FlatBinTree is up to date & split largest visible subtrees into <= 20 balanced tasks.
    g_flatTasks.clear();
    FlatBinCache* flatCache = cullerA ? ensureFlatBinTree(cullerA) : nullptr;
    if (cullerA && !flatCache) {
        ++g_statGridFallbackCalls;
        if (collision) g_origGetFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        else g_origGetNoCollFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        return;
    }
    if (flatCache && !flatCache->nodes.empty()) {
        const FlatBinNode* nodes = flatCache->nodes.data();
        bool rootIn = false;
        if (frustumTestNodeSSE(frustumSse, nodes[0].position, nodes[0].radius, rootIn)) {
            if (rootIn) {
                g_flatTasks.push_back(FlatGridTask{0u, nodes[0].leafBegin, nodes[0].leafEnd, true});
            } else {
                g_flatTasks.push_back(FlatGridTask{0u, nodes[0].leafBegin, nodes[0].leafEnd, false});
            }
            while (g_flatTasks.size() < 20u) {
                int bestIdx = -1;
                uint32_t bestCount = 128u; // don't over-split tiny subtrees
                for (size_t i = 0; i < g_flatTasks.size(); ++i) {
                    const FlatGridTask& ft = g_flatTasks[i];
                    const uint32_t cnt = ft.leafEnd - ft.leafBegin;
                    if (cnt > bestCount) {
                        if (ft.isLeafSlice || nodes[ft.nodeIdx].rightIdx != 0xFFFFFFFFu) {
                            bestCount = cnt;
                            bestIdx = static_cast<int>(i);
                        }
                    }
                }
                if (bestIdx < 0) break;
                const FlatGridTask ft = g_flatTasks[bestIdx];
                g_flatTasks[bestIdx] = g_flatTasks.back();
                g_flatTasks.pop_back();
                if (ft.isLeafSlice) {
                    const uint32_t mid = ft.leafBegin + ((ft.leafEnd - ft.leafBegin) >> 1);
                    g_flatTasks.push_back(FlatGridTask{0u, ft.leafBegin, mid, true});
                    g_flatTasks.push_back(FlatGridTask{0u, mid, ft.leafEnd, true});
                } else {
                    const uint32_t leftIdx = ft.nodeIdx + 1u;
                    const uint32_t rightIdx = nodes[ft.nodeIdx].rightIdx;
                    bool inL = false;
                    if (frustumTestNodeSSE(frustumSse, nodes[leftIdx].position, nodes[leftIdx].radius, inL)) {
                        g_flatTasks.push_back(FlatGridTask{leftIdx, nodes[leftIdx].leafBegin, nodes[leftIdx].leafEnd, inL});
                    }
                    bool inR = false;
                    if (frustumTestNodeSSE(frustumSse, nodes[rightIdx].position, nodes[rightIdx].radius, inR)) {
                        g_flatTasks.push_back(FlatGridTask{rightIdx, nodes[rightIdx].leafBegin, nodes[rightIdx].leafEnd, inR});
                    }
                }
            }
        }
    }

    const int64_t t1 = qpcNow();
    g_ticksGridCuller += (t1 - t0);

    const uint32_t btCount = static_cast<uint32_t>(g_flatTasks.size());
    const uint32_t extraCount = (flatCache != nullptr) ? static_cast<uint32_t>(flatCache->extraLeaves.size()) : 0u;
    const bool hasQuadTask = (cullerB != nullptr) && !(quadMirrorUsed && quadEntryCount == 0u);
    const uint32_t totalTasks = btCount + (hasQuadTask ? 1u : 0u);
    if (totalTasks == 0u && extraCount == 0u) {
        out->last = out->first;
        return;
    }

    // 2. Build CullConsts + precomputed distanceCullConst terms once.
    using FnGetView = void* (__attribute__((thiscall)) *)(void*);
    using FnGetFloat = float (__attribute__((thiscall)) *)(void*);
    void* renderer = *g_exeRendererPtr;
    void* view = reinterpret_cast<FnGetView>(vtblOf(renderer)[0x48 / 4])(renderer);
    const float zoom = reinterpret_cast<FnGetFloat>(vtblOf(view)[0x28 / 4])(view);
    const float farPlane = reinterpret_cast<FnGetFloat>(vtblOf(view)[0x3C / 4])(view);
    const float minCull = self->minCullDistance;

    const auto* frBytes = static_cast<const uint8_t*>(frustum);
    CullConstsRaw baseConsts{};
    baseConsts.minCullDistance = zoom * minCull * minCull;
    baseConsts.radiusBias      = farPlane;
    baseConsts.cullConstScale  = zoom * 10.0f;
    baseConsts.cameraX         = *reinterpret_cast<const float*>(frBytes + 0x1A4);
    baseConsts.cameraY         = *reinterpret_cast<const float*>(frBytes + 0x1A8);
    baseConsts.cameraZ         = *reinterpret_cast<const float*>(frBytes + 0x1AC);
    baseConsts.fadeStep        = fadeStep;

    const float dc = self->distanceCullConst;
    const float dcPco = self->distanceCullConstPCO;
    const float cullConstVal = dc * dc * baseConsts.cullConstScale;
    const float cullConstPcoVal = dcPco * dcPco * baseConsts.cullConstScale;

    const uint32_t numSlots = std::min<uint32_t>(kMaxGridWorkers, g_pool->workerCount() + 1u);
    for (uint32_t w = 0; w < numSlots; ++w) {
        g_gridVecOut[w].v.clear();
    }

    FusedGridCullCtx ctx{};
    ctx.frustumSse = frustumSse;
    ctx.self = self;
    ctx.frustum = frustum;
    ctx.planes = planes;
    ctx.predicator = predicator;
    ctx.predIsFlag = predIsFlag;
    ctx.predMask = predMask;
    ctx.frustumTestEachObject = (frustumTestEachObject & 0xFFu) != 0;
    ctx.baseConsts = baseConsts;
    ctx.cullConstVal = cullConstVal;
    ctx.cullConstPcoVal = cullConstPcoVal;
    ctx.subCullConstVal = cullConstVal * 0.5f;
    ctx.subMinCullVal = baseConsts.minCullDistance * 0.25f;
    ctx.flatNodes = flatCache ? flatCache->nodes.data() : nullptr;
    ctx.flatLeaves = flatCache ? flatCache->leaves.data() : nullptr;
    ctx.flatTasks = g_flatTasks.data();
    ctx.flatTaskCount = btCount;
    ctx.cullerB = hasQuadTask ? cullerB : nullptr;
    ctx.quadEntries = quadEntries;
    ctx.quadEntryCount = quadEntryCount;
    ctx.useQuadMirror = quadMirrorUsed;

    if (totalTasks >= 4u) {
        ++g_statGridParDispatches;
        g_pool->parallelFor(totalTasks, 1u, &fusedGridWorkerSlice, &ctx);
    } else if (totalTasks > 0u) {
        fusedGridWorkerSlice(0, totalTasks, 0, &ctx);
    }

    if (extraCount > 0u) {
        const FlatBinLeaf* extraLeaves = flatCache->extraLeaves.data();
        std::vector<void*>& out0 = g_gridVecOut[0].v;
        for (uint32_t i = 0; i < extraCount; ++i) {
            fastCullFlatLeaf(extraLeaves[i], false, &ctx, out0);
        }
    }

    // 3. Deterministic concatenation into `out` (zero alloc once capacity warms up).
    uint32_t totalOut = 0;
    for (uint32_t w = 0; w < numSlots; ++w) {
        totalOut += static_cast<uint32_t>(g_gridVecOut[w].v.size());
    }

    const size_t outCap = out->first ? static_cast<size_t>(out->end - out->first) : 0u;
    if (totalOut > outCap) {
        g_ptrVecResize(out, totalOut, nullptr);
    } else {
        out->last = out->first + totalOut;
    }

    void** dst = out->first;
    for (uint32_t w = 0; w < numSlots; ++w) {
        const size_t cnt = g_gridVecOut[w].v.size();
        if (cnt > 0) {
            std::memcpy(dst, g_gridVecOut[w].v.data(), cnt * sizeof(void*));
            dst += cnt;
        }
    }

    if (g_rendCulledObjCount) *g_rendCulledObjCount += totalOut;
    g_ticksGridPar += (qpcNow() - t1);
}

void __attribute__((thiscall)) hookGetObjectsFromGrid(ObjectManagerRaw* self, const void* frustum,
                                                      VC71Vector<void*>* out, void* predicator,
                                                      uint32_t frustumTestEachObject,
                                                      float unused, float fadeStep) {
    runGetObjectsFromGridFast(self, true, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
}

void __attribute__((thiscall)) hookGetNoCollisionObjectsFromGrid(ObjectManagerRaw* self, const void* frustum,
                                                                 VC71Vector<void*>* out, void* predicator,
                                                                 uint32_t frustumTestEachObject,
                                                                 float unused, float fadeStep) {
    runGetObjectsFromGridFast(self, false, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
}

// ---------------------------------------------------------------------------
// Patching helpers (strict verification before write)
// ---------------------------------------------------------------------------

bool patchRel32Call(uint8_t* base, uintptr_t callSiteRva, uintptr_t expectedTargetRva,
                    void* replacement, const char* label, LogFn logFn) {
    uint8_t* site = base + callSiteRva;
    if (site[0] != 0xE8) {
        logFn("skip %s @ +0x%X: opcode 0x%02X != 0xE8", label, static_cast<unsigned>(callSiteRva), site[0]);
        return false;
    }
    int32_t origRel = 0;
    std::memcpy(&origRel, site + 1, 4);
    uint8_t* actualTarget = site + 5 + origRel;
    uint8_t* expectedTarget = base + expectedTargetRva;
    if (actualTarget != expectedTarget) {
        logFn("skip %s @ +0x%X: target %p != expected %p", label, static_cast<unsigned>(callSiteRva),
              actualTarget, expectedTarget);
        return false;
    }

    DWORD oldProt = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
        logFn("skip %s @ +0x%X: VirtualProtect failed", label, static_cast<unsigned>(callSiteRva));
        return false;
    }
    int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(replacement) -
                                          reinterpret_cast<uintptr_t>(site + 5));
    std::memcpy(site + 1, &newRel, 4);
    VirtualProtect(site, 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return true;
}

bool patchVtableSlot(uint8_t* base, uintptr_t vtableRva, int slotIdx, uintptr_t expectedFnRva,
                     void* replacement, void** outOrig, const char* label, LogFn logFn) {
    void** vtbl = reinterpret_cast<void**>(base + vtableRva);
    void* expectedFn = base + expectedFnRva;
    if (vtbl[slotIdx] != expectedFn) {
        logFn("skip vslot %s[%d]: actual %p != expected %p", label, slotIdx, vtbl[slotIdx], expectedFn);
        return false;
    }
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtbl[slotIdx], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        logFn("skip vslot %s[%d]: VirtualProtect failed", label, slotIdx);
        return false;
    }
    if (outOrig) *outOrig = vtbl[slotIdx];
    vtbl[slotIdx] = replacement;
    VirtualProtect(&vtbl[slotIdx], sizeof(void*), oldProt, &oldProt);
    return true;
}

} // namespace

bool installObjectDrawerHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, ThreadPool* pool, LogFn logFn) {
    if (!rendMod || !cfg.optCullPrep) return false;

    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    g_qpcFreq = (freq.QuadPart > 0) ? freq.QuadPart : 1;

    uint8_t* base = reinterpret_cast<uint8_t*>(rendMod);
    g_visualTickPtr = base + proffsets::renddx9::kGlobal_ObjectDrawerVisualTick;
    g_vtableSoldier = exeMod ? (reinterpret_cast<uint8_t*>(exeMod) + proffsets::exe::kVtable_Soldier) : nullptr;
    g_vtableStaticMesh = base + proffsets::renddx9::kVtable_StaticMesh;
    g_vtableBundledMesh = base + proffsets::renddx9::kVtable_BundledMesh;
    g_vtableSkinnedMesh = base + proffsets::renddx9::kVtable_SkinnedMesh;
    g_vtableFlagPredicator = base + proffsets::renddx9::kVtable_FlagPredicator;
    g_vtableExeFlagPredicator = exeMod ? (reinterpret_cast<uint8_t*>(exeMod) + proffsets::exe::kVtable_ExeFlagPredicator) : nullptr;
    g_vtableBinTreeCuller = exeMod ? (reinterpret_cast<uint8_t*>(exeMod) + proffsets::exe::kVtable_BinTreeCuller) : nullptr;
    g_vtableQuadTreeCuller = exeMod ? (reinterpret_cast<uint8_t*>(exeMod) + kVtable_QuadTreeCuller) : nullptr;
    if (exeMod) {
        uint8_t* exeBase = reinterpret_cast<uint8_t*>(exeMod);
        g_fnObjGetAbsPos = exeBase + proffsets::exe::kFn_Obj_GetAbsPos;
        g_fnObjGetVisRad = exeBase + proffsets::exe::kFn_Obj_GetVisRad;
        g_fnObjGetChild  = exeBase + proffsets::exe::kFn_Obj_GetChild;
        g_fnTmplGetCullScale = exeBase + proffsets::exe::kFn_ObjTmpl_GetCullScale;
        g_cidPcoTemplate = *reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_PcoTemplate);
        g_cidSoldierTemplate = *reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_SoldierTemplate);
    }
    g_meshBoundsFinalize = reinterpret_cast<FnMeshBoundsFinalize>(
        base + proffsets::renddx9::kFn_MeshBoundsFinalize);
    g_pool = pool;
    g_mtCullPrep = cfg.mtCullPrep;

    // Pre-reserve scratch arenas to avoid first-frame spikes
    g_sortScratch.reserve(8192);
    g_sortTmp.reserve(8192);
    g_visDistCandidates.reserve(512);
    g_flatTasks.reserve(32);
    g_quadMirrorScratch.reserve(256);
    g_btFrustVisScratch.reserve(1024);
    g_btFrustAllScratch.reserve(512);
    for (uint32_t w = 0; w < kMaxGridWorkers; ++w) {
        g_gridVecOut[w].v.reserve(2048);
    }
    g_flatPlanes.reserve(512);
    g_flatRanges.reserve(64);
    g_hiddenFlags.reserve(4096);

    int ok = 0;
    using namespace proffsets::renddx9;

    ok += patchRel32Call(base, kCallSite_OD_UpdateVis_Sort, kFn_ObjectDrawer_Sort,
                         reinterpret_cast<void*>(&hookObjectDrawerSort), "updateVis.sort", logFn);
    ok += patchRel32Call(base, kCallSite_OD_Draw_Sort, kFn_ObjectDrawer_Sort,
                         reinterpret_cast<void*>(&hookObjectDrawerSort), "draw.sort", logFn);

    ok += patchRel32Call(base, kCallSite_OD_UpdateVis_BuildOcc, kFn_ObjectDrawer_BuildOccluders,
                         reinterpret_cast<void*>(&hookBuildOccluders), "updateVis.buildOcc", logFn);

    ok += patchRel32Call(base, kCallSite_OD_UpdateVis_Cull, kFn_ObjectDrawer_CullObjects,
                         reinterpret_cast<void*>(&hookCullObjects), "updateVis.cull", logFn);
    ok += patchRel32Call(base, kCallSite_OD_Draw_Cull, kFn_ObjectDrawer_CullObjects,
                         reinterpret_cast<void*>(&hookCullObjects), "draw.cull", logFn);

    ok += patchRel32Call(base, kCallSite_OD_UpdateVis_VisDist, kFn_ObjectDrawer_VisualDistUpd,
                         reinterpret_cast<void*>(&hookVisualDistanceUpdate), "updateVis.visDist", logFn);
    ok += patchRel32Call(base, kCallSite_OD_Draw_VisDist, kFn_ObjectDrawer_VisualDistUpd,
                         reinterpret_cast<void*>(&hookVisualDistanceUpdate), "draw.visDist", logFn);

    ok += patchVtableSlot(base, kVtable_ObjectDrawer, kSlot_ObjectDrawer_IsGeomOccluded,
                          kFn_ObjectDrawer_IsGeomOccluded,
                          reinterpret_cast<void*>(&hookIsGeometryOccluded), nullptr, "OD::isGeomOcc", logFn);
    ok += patchVtableSlot(base, kVtable_ObjectDrawer, kSlot_ObjectDrawer_IsBndsOccluded,
                          kFn_ObjectDrawer_IsBndsOccluded,
                          reinterpret_cast<void*>(&hookIsBoundsOccluded), nullptr, "OD::isBndsOcc", logFn);

    // QPC wrappers on updateVisible (+0x14), draw (+0x10), and draw.drawObj loop
    void* origVis = nullptr;
    if (patchVtableSlot(base, kVtable_ObjectDrawer, kSlot_ObjectDrawer_UpdateVisible,
                        kFn_ObjectDrawer_UpdateVisible,
                        reinterpret_cast<void*>(&hookObjectDrawerUpdateVisible), &origVis,
                        "OD::updateVisible", logFn)) {
        g_origUpdateVisible = reinterpret_cast<FnODFloat>(origVis);
    }
    void* origDraw = nullptr;
    if (patchVtableSlot(base, kVtable_ObjectDrawer, kSlot_ObjectDrawer_Draw,
                        kFn_ObjectDrawer_Draw,
                        reinterpret_cast<void*>(&hookObjectDrawerDraw), &origDraw,
                        "OD::draw", logFn)) {
        g_origDraw = reinterpret_cast<FnODFloat>(origDraw);
    }

    // Hook ObjectManager::getObjectsFromGrid (+0x40) and getNoCollisionObjectsFromGrid (+0x4C) in PRBF2.exe
    int okGrid = 0;
    if (exeMod && g_mtCullPrep) {
        uint8_t* exeBase = reinterpret_cast<uint8_t*>(exeMod);
        using namespace proffsets::exe;
        g_frustumInside       = reinterpret_cast<FnFrustumInside>(exeBase + kFn_Frustum_Inside);
        g_objMgrSetCullConsts = reinterpret_cast<FnObjMgrSetCullConsts>(exeBase + kFn_ObjMgr_SetCullConsts);
        g_objMgrCullHierarchy = reinterpret_cast<FnObjMgrCullHierarchy>(exeBase + kFn_ObjMgr_CullHierarchy);
        g_ptrVecResize        = reinterpret_cast<FnPtrVecResize>(exeBase + kFn_PtrVec_Resize);
        g_exeRendererPtr      = reinterpret_cast<void**>(exeBase + kGlobal_ExeRenderer);
        g_rendWhollyVisCount  = reinterpret_cast<uint32_t*>(exeBase + kGlobal_RendWhollyVisCount);
        g_rendCulledObjCount  = reinterpret_cast<uint32_t*>(exeBase + kGlobal_RendCulledObjCount);

        void* origG1 = nullptr;
        void* origG2 = nullptr;
        if (patchVtableSlot(exeBase, kVtable_ObjectManager, kSlot_ObjMgr_GetFromGrid,
                            kFn_ObjMgr_GetFromGrid,
                            reinterpret_cast<void*>(&hookGetObjectsFromGrid), &origG1,
                            "ObjMgr::getFromGrid", logFn)) {
            g_origGetFromGrid = reinterpret_cast<FnGetFromGrid>(origG1);
            ++okGrid;
        }
        if (patchVtableSlot(exeBase, kVtable_ObjectManager, kSlot_ObjMgr_GetNoCollFromGrid,
                            kFn_ObjMgr_GetNoCollFromGrid,
                            reinterpret_cast<void*>(&hookGetNoCollisionObjectsFromGrid), &origG2,
                            "ObjMgr::getNoCollFromGrid", logFn)) {
            g_origGetNoCollFromGrid = reinterpret_cast<FnGetFromGrid>(origG2);
            ++okGrid;
        }
        // Install BinTreeCuller mutation + getObjects(Frustum) vtable hooks for FlatBinTree cache
        int okBt = 0;
        void* oCreate = nullptr;
        void* oDestroy = nullptr;
        void* oUpdate = nullptr;
        void* oOpt = nullptr;
        void* oClear = nullptr;
        void* oDtor = nullptr;
        void* oFrust = nullptr;
        if (patchVtableSlot(exeBase, kVtable_BinTreeCuller, kSlot_BinTree_CreateObject,
                            kFn_BinTree_CreateObject, reinterpret_cast<void*>(&hookBinTreeCreateObject),
                            &oCreate, "BinTree::createObj", logFn)) {
            g_origBinTreeCreate = reinterpret_cast<FnBinTreeCreate>(oCreate);
            ++okBt;
        }
        if (patchVtableSlot(exeBase, kVtable_BinTreeCuller, kSlot_BinTree_DestroyObject,
                            kFn_BinTree_DestroyObject, reinterpret_cast<void*>(&hookBinTreeDestroyObject),
                            &oDestroy, "BinTree::destroyObj", logFn)) {
            g_origBinTreeDestroy = reinterpret_cast<FnBinTreeDestroy>(oDestroy);
            ++okBt;
        }
        if (patchVtableSlot(exeBase, kVtable_BinTreeCuller, kSlot_BinTree_UpdateObject,
                            kFn_BinTree_UpdateObject, reinterpret_cast<void*>(&hookBinTreeUpdateObject),
                            &oUpdate, "BinTree::updateObj", logFn)) {
            g_origBinTreeUpdate = reinterpret_cast<FnBinTreeUpdate>(oUpdate);
            ++okBt;
        }
        if (patchVtableSlot(exeBase, kVtable_BinTreeCuller, kSlot_BinTree_Optimize,
                            kFn_BinTree_Optimize, reinterpret_cast<void*>(&hookBinTreeOptimize),
                            &oOpt, "BinTree::optimize", logFn)) {
            g_origBinTreeOptimize = reinterpret_cast<FnBinTreeVoid>(oOpt);
            ++okBt;
        }
        if (patchVtableSlot(exeBase, kVtable_BinTreeCuller, kSlot_BinTree_Clear,
                            kFn_BinTree_Clear, reinterpret_cast<void*>(&hookBinTreeClear),
                            &oClear, "BinTree::clear", logFn)) {
            g_origBinTreeClear = reinterpret_cast<FnBinTreeVoid>(oClear);
            ++okBt;
        }
        if (patchVtableSlot(exeBase, kVtable_BinTreeCuller, kSlot_BinTree_Dtor,
                            kFn_BinTree_Dtor, reinterpret_cast<void*>(&hookBinTreeDtor),
                            &oDtor, "BinTree::dtor", logFn)) {
            g_origBinTreeDtor = reinterpret_cast<FnBinTreeDtor>(oDtor);
            ++okBt;
        }
        if (okBt == 6) {
            g_binTreeHooksInstalled = true;
            if (patchVtableSlot(exeBase, kVtable_BinTreeCuller, kSlot_BinTree_GetObjFrustum,
                                kFn_BinTree_GetObjFrustum, reinterpret_cast<void*>(&hookBinTreeGetObjectsFrustum),
                                &oFrust, "BinTree::getObjFrust", logFn)) {
                g_origBinTreeGetFrust = reinterpret_cast<FnBinTreeGetFrust>(oFrust);
                ++okBt;
            }
        }
        logFn("ObjectDrawer FlatBinTree hooks installed: %d/7", okBt);

        // Install QuadTreeCuller mirror hooks (verified PRBF2.exe + 0x5204F8 slots 5/8/11/19)
        int okQt = 0;
        void* oQCreate = nullptr;
        void* oQDestroy = nullptr;
        void* oQClear = nullptr;
        void* oQDtor = nullptr;
        if (patchVtableSlot(exeBase, kVtable_QuadTreeCuller, kSlot_QuadTree_CreateObject,
                            kFn_QuadTree_CreateObject, reinterpret_cast<void*>(&hookQuadTreeCreateObject),
                            &oQCreate, "QuadTree::createObj", logFn)) {
            g_origQuadCreate = reinterpret_cast<FnQuadTreeCreate>(oQCreate);
            ++okQt;
        }
        if (patchVtableSlot(exeBase, kVtable_QuadTreeCuller, kSlot_QuadTree_DestroyObject,
                            kFn_QuadTree_DestroyObject, reinterpret_cast<void*>(&hookQuadTreeDestroyObject),
                            &oQDestroy, "QuadTree::destroyObj", logFn)) {
            g_origQuadDestroy = reinterpret_cast<FnQuadTreeDestroy>(oQDestroy);
            ++okQt;
        }
        if (patchVtableSlot(exeBase, kVtable_QuadTreeCuller, kSlot_QuadTree_Clear,
                            kFn_QuadTree_Clear, reinterpret_cast<void*>(&hookQuadTreeClear),
                            &oQClear, "QuadTree::clear", logFn)) {
            g_origQuadClear = reinterpret_cast<FnQuadTreeVoid>(oQClear);
            ++okQt;
        }
        if (patchVtableSlot(exeBase, kVtable_QuadTreeCuller, kSlot_QuadTree_Dtor,
                            kFn_QuadTree_Dtor, reinterpret_cast<void*>(&hookQuadTreeDtor),
                            &oQDtor, "QuadTree::dtor", logFn)) {
            g_origQuadDtor = reinterpret_cast<FnQuadTreeDtor>(oQDtor);
            ++okQt;
        }
        g_quadTreeHooksInstalled = (okQt == 4);
        logFn("ObjectDrawer QuadTreeMirror hooks installed: %d/4", okQt);
    }

    logFn("ObjectDrawer Phase 1A/2A hooks installed: %d/9 patches, gridHooks=%d/2 (mt_cull=%d soldierVtbl=%p)",
          ok, okGrid, g_mtCullPrep ? 1 : 0, g_vtableSoldier);
    return ok == 9;
}

bool objectDrawerHasOccluders() {
    return !g_flatRanges.empty();
}

bool objectDrawerIsSphereBoxOccluded(const float worldMat[16], const float boxMin[3], const float boxMax[3], float radius) {
    const size_t numOccluders = g_flatRanges.size();
    if (numOccluders == 0) return false;

    const Plane3* planes = g_flatPlanes.data();
    const OccluderRange* ranges = g_flatRanges.data();
    const float cx = worldMat[12];
    const float cy = worldMat[13];
    const float cz = worldMat[14];
    const float negRadius = -radius;

    Vec3 corners[8];
    bool boxBuilt = false;

    for (size_t o = 0; o < numOccluders; ++o) {
        const Plane3* p = planes + ranges[o].start;
        const uint32_t pCount = ranges[o].count;
        bool hidden = true;

        for (uint32_t i = 0; i < pCount; ++i) {
            const Plane3& pl = p[i];
            const float dist = pl.normal.x * cx + pl.normal.y * cy + pl.normal.z * cz + pl.d;
            if (dist > 0.0f) {
                hidden = false;
                break;
            }
            if (dist > negRadius) {
                if (!boxBuilt) {
                    LocalBoundingBoxRaw lb{};
                    lb.minPt = {boxMin[0], boxMin[1], boxMin[2]};
                    lb.maxPt = {boxMax[0], boxMax[1], boxMax[2]};
                    Mat4 m{};
                    std::memcpy(m.m, worldMat, sizeof(m.m));
                    buildTransformedCorners(lb, m, corners);
                    boxBuilt = true;
                }
                for (uint32_t c = 0; c < 8; ++c) {
                    if (corners[c].x * pl.normal.x + corners[c].y * pl.normal.y +
                        corners[c].z * pl.normal.z + pl.d > 0.0f) {
                        hidden = false;
                        break;
                    }
                }
                if (!hidden) break;
            }
        }
        if (hidden) return true;
    }
    return false;
}

void objectDrawerGetLastCamera(float& x, float& y, float& z, uint32_t& visFrame) {
    x = g_lastCamX;
    y = g_lastCamY;
    z = g_lastCamZ;
    visFrame = g_lastCamVisFrame;
}

bool objectDrawerWasSoldierVisibleRecently(void* soldier) {
    if (!soldier || g_visFrameCounter == 0) return true;
    const uint32_t setIdx = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(soldier) * 2654435761u) >> 25) & (kSoldierVisSeenSets - 1u);
    const SoldierVisSeenSlot* base = &g_soldierVisSeen[setIdx * kSoldierVisSeenWays];
    if (base[0].soldier == soldier) return (g_visFrameCounter - base[0].seenFrame) <= 1u;
    if (base[1].soldier == soldier) return (g_visFrameCounter - base[1].seenFrame) <= 1u;
    return false;
}

void resetObjectDrawerCaches() {
    std::memset(g_soldierAnimCache, 0, sizeof(g_soldierAnimCache));
    std::memset(g_ragDollVisCache, 0, sizeof(g_ragDollVisCache));
}

void logObjectDrawerStats(LogFn logFn) {
    if (!logFn || g_statCullCalls == 0) return;
    logFn("ObjectDrawer stats: sortCalls=%llu sortObjs=%llu buildCalls=%llu occluders=%llu "
          "cullCalls=%llu tested=%llu hidden=%llu mtDispatches=%llu",
          static_cast<unsigned long long>(g_statSortCalls),
          static_cast<unsigned long long>(g_statSortObjects),
          static_cast<unsigned long long>(g_statBuildCalls),
          static_cast<unsigned long long>(g_statOccludersBuilt),
          static_cast<unsigned long long>(g_statCullCalls),
          static_cast<unsigned long long>(g_statCullTested),
          static_cast<unsigned long long>(g_statCullHidden),
          static_cast<unsigned long long>(g_statMtCullDispatches));
    if (g_statUpdateVisCalls > 0) {
        const double toMs = 1000.0 / static_cast<double>(g_qpcFreq);
        const double inv = 1.0 / static_cast<double>(g_statUpdateVisCalls);
        logFn("ObjectDrawer QPC/f: updateVis=%.3fms draw=%.3fms (total=%.3fms) | gridSplit=%.3f gridFused=%.3f rootOnly=%.3f (fused=%llu rootMob=%llu rootFull=%llu fb=%llu par=%llu flatReb=%llu flatFrust=%llu quadFast=%llu quadFb=%llu) sort=%.3f buildOcc=%.3f cull=%.3f visDist=%.3f (sFar=%.3f/%.1f skip=%.1f sClose=%.3f/%.1f sOth=%.3f/%.1f[m=%.1f,r=%.1f,rSkip=%.1f,v=%.1f] nonS=%.3f/%.1f)",
              g_ticksUpdateVis * toMs * inv,
              g_ticksDraw * toMs * inv,
              (g_ticksUpdateVis + g_ticksDraw) * toMs * inv,
              g_ticksGridCuller * toMs * inv,
              g_ticksGridPar * toMs * inv,
              g_ticksGridRootOnly * toMs * inv,
              static_cast<unsigned long long>(g_statGridFusedCalls),
              static_cast<unsigned long long>(g_statGridRootMobileCalls),
              static_cast<unsigned long long>(g_statGridRootFullCalls),
              static_cast<unsigned long long>(g_statGridFallbackCalls),
              static_cast<unsigned long long>(g_statGridParDispatches),
              static_cast<unsigned long long>(g_statFlatRebuilds),
              static_cast<unsigned long long>(g_statFlatFrustCalls),
              static_cast<unsigned long long>(g_statQuadFast),
              static_cast<unsigned long long>(g_statQuadFb),
              g_ticksSort * toMs * inv,
              g_ticksBuildOcc * toMs * inv,
              g_ticksCull * toMs * inv,
              g_ticksVisDist * toMs * inv,
              g_ticksVisSoldFar * toMs * inv,
              g_statVisSoldiersRun * inv,
              g_statVisSoldiersSkipped * inv,
              g_ticksVisSoldClose * toMs * inv,
              g_statVisSoldiersClose * inv,
              g_ticksVisSoldOther * toMs * inv,
              g_statVisSoldiersOther * inv,
              g_statVisSoldOthMode * inv,
              g_statVisSoldOthRag * inv,
              g_statVisRagSkipped * inv,
              g_statVisSoldOthVeh * inv,
              g_ticksVisNonSold * toMs * inv,
              g_statVisNonSoldiers * inv);
        if (g_visVtblStatCount > 0) {
            std::sort(g_visVtblStats, g_visVtblStats + g_visVtblStatCount,
                      [](const VisVtblStat& a, const VisVtblStat& b) { return a.ticks > b.ticks; });
            char buf[512];
            int pos = 0;
            const uint32_t show = std::min<uint32_t>(g_visVtblStatCount, 6u);
            for (uint32_t i = 0; i < show; ++i) {
                pos += std::snprintf(buf + pos, sizeof(buf) - static_cast<size_t>(pos),
                                     "%s%p(%.3fms/%.1f)", i ? " " : "",
                                     g_visVtblStats[i].vtbl,
                                     g_visVtblStats[i].ticks * toMs * inv,
                                     g_visVtblStats[i].calls * inv);
            }
            logFn("ObjectDrawer visDist non-soldier vtables: %s", buf);
        }
    }
}

} // namespace propti
