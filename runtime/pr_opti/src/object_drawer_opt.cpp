#include "object_drawer_opt.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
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

inline void* objectGeometry(void* obj) {
    return *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(obj) + 0x38);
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
    uint8_t pad13C[0x0C];                    // +0x13C..+0x147
    float minCullDistance;                   // +0x148
};
static_assert(offsetof(ObjectManagerRaw, quadTreeCuller) == 0x008, "quadTreeCuller offset");
static_assert(offsetof(ObjectManagerRaw, gridCuller) == 0x010, "gridCuller offset");
static_assert(offsetof(ObjectManagerRaw, noCollisionGridCuller) == 0x014, "noCollGrid offset");
static_assert(offsetof(ObjectManagerRaw, noCollisionQuadTreeCuller) == 0x018, "noCollQuad offset");
static_assert(offsetof(ObjectManagerRaw, rendVisibleObjects) == 0x11C, "rendVisibleObjects offset");
static_assert(offsetof(ObjectManagerRaw, rendAllVisibleObjects) == 0x12C, "rendAllVisibleObjects offset");
static_assert(offsetof(ObjectManagerRaw, minCullDistance) == 0x148, "minCullDistance offset");

using FnMeshBoundsFinalize = void (__attribute__((thiscall)) *)(LocalBoundingBoxRaw*);
using FnGetFromGrid = void (__attribute__((thiscall)) *)(ObjectManagerRaw*, const void*, VC71Vector<void*>*, void*, uint32_t, float, float);
using FnCullerGetObjects = void (__attribute__((thiscall)) *)(void*, const void*, VC71Vector<void*>*, VC71Vector<void*>*, void*);
using FnFrustumInside = uint8_t (__attribute__((thiscall)) *)(const void*, const Vec3*, float);
using FnObjMgrSetCullConsts = void (__attribute__((thiscall)) *)(ObjectManagerRaw*, void*, CullConstsRaw*, CullConstsRaw*);
using FnObjMgrCullHierarchy = void (__attribute__((thiscall)) *)(ObjectManagerRaw*, void*, VC71Vector<void*>*, void*, const CullConstsRaw*, const CullConstsRaw*);
using FnPtrVecResize = void (__attribute__((thiscall)) *)(VC71Vector<void*>*, uint32_t, void*);

uint8_t* g_visualTickPtr = nullptr;
void* g_vtableSoldier = nullptr;
void* g_vtableSkinnedMesh = nullptr;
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

constexpr uint32_t kMaxGridWorkers = 8u;
VC71Vector<void*> g_gridWorkerOut[kMaxGridWorkers]{};

ThreadPool* g_pool = nullptr;
bool g_mtCullPrep = false;

int64_t g_ticksGridCuller = 0;
int64_t g_ticksGridPar = 0;
uint64_t g_statGridParDispatches = 0;

std::vector<SortEntry> g_sortScratch;
std::vector<Plane3> g_flatPlanes;
std::vector<OccluderRange> g_flatRanges;
std::vector<uint8_t> g_hiddenFlags;

struct SoldierAnimCacheSlot {
    void* ptr = nullptr;
    uint32_t lastFrame = 0;
    float accumDt = 0.0f;
};
constexpr uint32_t kSoldierAnimCacheMask = 511u;
SoldierAnimCacheSlot g_soldierAnimCache[kSoldierAnimCacheMask + 1u];
uint32_t g_visFrameCounter = 0;
uint64_t g_statVisSoldiersRun = 0;
uint64_t g_statVisSoldiersSkipped = 0;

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
// 1. Key-cached sort (eliminates O(N log N) virtual calls in std::sort)
// ---------------------------------------------------------------------------

void __attribute__((thiscall)) hookObjectDrawerSort(int /*count*/, void** first, void** last, uint32_t /*comp*/) {
    if (!first || !last || last <= first) return;
    const int64_t t0 = qpcNow();
    const size_t n = static_cast<size_t>(last - first);
    ++g_statSortCalls;
    g_statSortObjects += n;
    if (n <= 1) return;

    g_sortScratch.resize(n);
    SortEntry* entries = g_sortScratch.data();
    for (size_t i = 0; i < n; ++i) {
        void* obj = first[i];
        void* geom = obj ? objectGeometry(obj) : nullptr;
        entries[i].key = geom ? geomSortKey(geom) : 0xFFFFFFFFu;
        entries[i].obj = obj;
    }

    std::sort(entries, entries + n, [](const SortEntry& a, const SortEntry& b) {
        return a.key < b.key;
    });

    for (size_t i = 0; i < n; ++i) {
        first[i] = entries[i].obj;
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
        void* obj = *cur;
        if (!obj) continue;
        void* geom = objectGeometry(obj);
        if (!geom) continue;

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
            const size_t refCount = faces[0].edgeRefs ? faces[0].edgeRefs->size() : 0;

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
                    const uint16_t* refs = face.edgeRefs->first;
                    for (size_t ri = 0; ri < refCount; ++ri) {
                        const uint16_t ref = refs[ri];
                        edges[ref & 0xFFu].marks[(ref >> 8) ? 0 : 1] = selected;
                    }
                }
            }

            if (g_flatPlanes.size() == startPlane) continue;

            const Vec3* points = rec->points.first;
            for (size_t eIdx = 0; eIdx < edgeCount; ++eIdx) {
                const StaticMeshOccluderEdgeRaw& edge = edges[eIdx];
                if (static_cast<uint32_t>(edge.marks[0]) + edge.marks[1] != 1u) continue;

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

inline bool isThrottleable3pSoldier(void* obj) {
    if (!g_vtableSoldier || *reinterpret_cast<void**>(obj) != g_vtableSoldier) return false;
    const auto* b = static_cast<const uint8_t*>(obj);
    // Verified PRBF2.exe Soldier offsets:
    // +0x208 m_usedVehicleWeak, +0x20C m_refBlock1D8, +0x254 m_ragDoll, +0x2B8 m_characterMode (1 == 3P)
    if (*reinterpret_cast<const uint32_t*>(b + 0x2B8) != 1u) return false;
    if (*reinterpret_cast<void* const*>(b + 0x254) != nullptr) return false;
    if (*reinterpret_cast<void* const*>(b + 0x208) != nullptr) return false;
    if (*reinterpret_cast<void* const*>(b + 0x20C) != nullptr) return false;
    return true;
}

void __attribute__((thiscall)) hookVisualDistanceUpdate(ObjectDrawerRaw* self, VC71Vector<void*>* set, float time) {
    if (!self || !set || !g_visualTickPtr) return;
    if (self->byte0C && *g_visualTickPtr != 1) return;
    const int64_t t0 = qpcNow();

    if (!set->empty() && self->renderView) {
        const Mat4* viewMat = viewGetMatrixPtr(self->renderView);
        const float camX = viewMat->m[12];
        const float camY = viewMat->m[13];
        const float camZ = viewMat->m[14];
        const uint32_t frame = g_visFrameCounter;

        void** cur = set->first;
        void** end = set->last;
        for (; cur != end; ++cur) {
            void* obj = *cur;
            if ((objectFlags(obj) & 0x00001000u) == 0) continue;

            const Mat4& objMat = objectVisualAbsoluteTransformation(obj);
            const float dx = camX - objMat.m[12];
            const float dy = camY - objMat.m[13];
            const float dz = camZ - objMat.m[14];
            const float distSq = dx * dx + dy * dy + dz * dz;
            const float dist = std::sqrt(distSq);

            if (distSq >= (45.0f * 45.0f) && isThrottleable3pSoldier(obj)) {
                const uint32_t stride = (distSq >= (150.0f * 150.0f)) ? 4u
                                      : (distSq >= (90.0f * 90.0f))   ? 3u
                                                                      : 2u;
                const uintptr_t h = (reinterpret_cast<uintptr_t>(obj) * 2654435761u) >> 16;
                SoldierAnimCacheSlot& slot = g_soldierAnimCache[h & kSoldierAnimCacheMask];
                if (slot.ptr != obj || frame < slot.lastFrame) {
                    slot.ptr = obj;
                    slot.lastFrame = frame;
                    slot.accumDt = 0.0f;
                    ++g_statVisSoldiersRun;
                    objectHandleVisualUpdate(obj, time, dist);
                } else {
                    const uint32_t age = frame - slot.lastFrame;
                    const uint32_t phase = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(obj) >> 6) % stride);
                    if (age >= stride || (age >= stride - 1u && (frame % stride) == phase)) {
                        const float effDt = slot.accumDt + time;
                        slot.lastFrame = frame;
                        slot.accumDt = 0.0f;
                        ++g_statVisSoldiersRun;
                        objectHandleVisualUpdate(obj, effDt, dist);
                    } else {
                        slot.accumDt += time;
                        ++g_statVisSoldiersSkipped;
                    }
                }
            } else {
                ++g_statVisOthersMain;
                objectHandleVisualUpdate(obj, time, dist);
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
// Parallel ObjectManager::getObjectsFromGrid / getNoCollisionObjectsFromGrid
// ---------------------------------------------------------------------------

struct GridCullWorkCtx {
    ObjectManagerRaw* self;
    const void* frustum;
    void* predicator;
    bool frustumTestEachObject;
    CullConstsRaw baseConsts;
    void* const* visArr;
    uint32_t visCount;
    void* const* allArr;
    uint32_t allCount;
};

void gridCullWorkerSlice(uint32_t begin, uint32_t end, uint32_t workerIdx, void* rawCtx) {
    auto* ctx = static_cast<GridCullWorkCtx*>(rawCtx);
    const uint32_t wIdx = (workerIdx < kMaxGridWorkers) ? workerIdx : 0u;
    VC71Vector<void*>& wOut = g_gridWorkerOut[wIdx];

    CullConstsRaw c = ctx->baseConsts;
    CullConstsRaw sc = ctx->baseConsts;

    const uint32_t vCnt = ctx->visCount;
    for (uint32_t i = begin; i < end; ++i) {
        void* obj = nullptr;
        if (i < vCnt) {
            obj = ctx->visArr[i];
        } else {
            obj = ctx->allArr[i - vCnt];
            if (ctx->frustumTestEachObject) {
                const float radius = objectVisualBoundingRadius(obj);
                const Vec3& pos = objectAbsolutePosition(obj);
                if (!g_frustumInside(ctx->frustum, &pos, radius)) {
                    continue;
                }
            }
        }
        g_objMgrSetCullConsts(ctx->self, obj, &c, &sc);
        g_objMgrCullHierarchy(ctx->self, obj, &wOut, ctx->predicator, &c, &sc);
    }
}

void runGetObjectsFromGridFast(ObjectManagerRaw* self, bool collision, const void* frustum,
                               VC71Vector<void*>* out, void* predicator,
                               uint32_t frustumTestEachObject, float unused, float fadeStep) {
    // Only accelerate when our thread pool & exe helpers are available and predicator isn't the rare no-cull flag.
    if (!self || !frustum || !out || !g_mtCullPrep || !g_pool || !g_pool->active() ||
        !g_frustumInside || !g_objMgrSetCullConsts || !g_objMgrCullHierarchy ||
        !g_ptrVecResize || !g_exeRendererPtr || !*g_exeRendererPtr) {
        if (collision) g_origGetFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        else g_origGetNoCollFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        return;
    }

    // Check predicator no-distance-cull flag (0x01000000); defer that rare path to retail.
    if (predicator) {
        using FnPredFlags = uint32_t (__attribute__((thiscall)) *)(void*);
        if ((reinterpret_cast<FnPredFlags>(vtblOf(predicator)[0x04 / 4])(predicator) & 0x01000000u) != 0) {
            if (collision) g_origGetFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
            else g_origGetNoCollFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
            return;
        }
    }

    const int64_t t0 = qpcNow();

    // 1. Clear scratch vectors and query the grid + quadtree cullers (exact retail order).
    self->rendAllVisibleObjects.last = self->rendAllVisibleObjects.first;
    self->rendVisibleObjects.last = self->rendVisibleObjects.first;

    void* cullerA = collision ? self->gridCuller : self->noCollisionGridCuller;
    void* cullerB = collision ? self->quadTreeCuller : self->noCollisionQuadTreeCuller;
    if (cullerA) {
        reinterpret_cast<FnCullerGetObjects>(vtblOf(cullerA)[0x34 / 4])(
            cullerA, frustum, &self->rendVisibleObjects, &self->rendAllVisibleObjects, predicator);
    }
    if (cullerB) {
        reinterpret_cast<FnCullerGetObjects>(vtblOf(cullerB)[0x34 / 4])(
            cullerB, frustum, &self->rendVisibleObjects, &self->rendAllVisibleObjects, predicator);
    }

    const uint32_t visCount = static_cast<uint32_t>(self->rendVisibleObjects.size());
    const uint32_t allCount = static_cast<uint32_t>(self->rendAllVisibleObjects.size());
    if (g_rendWhollyVisCount) *g_rendWhollyVisCount += allCount;

    const int64_t t1 = qpcNow();
    g_ticksGridCuller += (t1 - t0);

    const uint32_t totalCand = visCount + allCount;
    if (totalCand == 0) {
        out->last = out->first;
        return;
    }

    // 2. Build CullConsts exactly matching PRBF2.exe 0x007257E4..0x007258A9.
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

    const uint32_t numSlots = std::min<uint32_t>(kMaxGridWorkers, g_pool->workerCount() + 1u);
    for (uint32_t w = 0; w < numSlots; ++w) {
        g_gridWorkerOut[w].last = g_gridWorkerOut[w].first;
    }

    GridCullWorkCtx ctx{};
    ctx.self = self;
    ctx.frustum = frustum;
    ctx.predicator = predicator;
    ctx.frustumTestEachObject = (frustumTestEachObject & 0xFFu) != 0;
    ctx.baseConsts = baseConsts;
    ctx.visArr = self->rendVisibleObjects.first;
    ctx.visCount = visCount;
    ctx.allArr = self->rendAllVisibleObjects.first;
    ctx.allCount = allCount;

    if (totalCand >= 128u) {
        ++g_statGridParDispatches;
        const uint32_t grain = std::max<uint32_t>(64u, totalCand / (numSlots * 4u));
        g_pool->parallelFor(totalCand, grain, &gridCullWorkerSlice, &ctx);
    } else {
        gridCullWorkerSlice(0, totalCand, 0, &ctx);
    }

    // 3. Deterministic concatenation into `out` (zero alloc once capacity warms up).
    uint32_t totalOut = 0;
    for (uint32_t w = 0; w < numSlots; ++w) {
        totalOut += static_cast<uint32_t>(g_gridWorkerOut[w].size());
    }

    const size_t outCap = out->first ? static_cast<size_t>(out->end - out->first) : 0u;
    if (totalOut > outCap) {
        g_ptrVecResize(out, totalOut, nullptr);
    } else {
        out->last = out->first + totalOut;
    }

    void** dst = out->first;
    for (uint32_t w = 0; w < numSlots; ++w) {
        const size_t cnt = g_gridWorkerOut[w].size();
        if (cnt > 0) {
            std::memcpy(dst, g_gridWorkerOut[w].first, cnt * sizeof(void*));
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
    g_vtableSkinnedMesh = base + proffsets::renddx9::kVtable_SkinnedMesh;
    g_meshBoundsFinalize = reinterpret_cast<FnMeshBoundsFinalize>(
        base + proffsets::renddx9::kFn_MeshBoundsFinalize);
    g_pool = pool;
    g_mtCullPrep = cfg.mtCullPrep;

    // Pre-reserve scratch arenas to avoid first-frame spikes
    g_sortScratch.reserve(4096);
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
        logFn("ObjectDrawer QPC/f: updateVis=%.3fms draw=%.3fms (total=%.3fms) | gridCull=%.3f gridPar=%.3f (dispatches=%llu) sort=%.3f buildOcc=%.3f cull=%.3f visDist=%.3f (soldiersRun=%.1f skip=%.1f others=%.1f)",
              g_ticksUpdateVis * toMs * inv,
              g_ticksDraw * toMs * inv,
              (g_ticksUpdateVis + g_ticksDraw) * toMs * inv,
              g_ticksGridCuller * toMs * inv,
              g_ticksGridPar * toMs * inv,
              static_cast<unsigned long long>(g_statGridParDispatches),
              g_ticksSort * toMs * inv,
              g_ticksBuildOcc * toMs * inv,
              g_ticksCull * toMs * inv,
              g_ticksVisDist * toMs * inv,
              g_statVisSoldiersRun * inv,
              g_statVisSoldiersSkipped * inv,
              g_statVisOthersMain * inv);
    }
}

} // namespace propti
