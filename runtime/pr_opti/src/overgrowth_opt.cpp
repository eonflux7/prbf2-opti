#include "overgrowth_opt.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <vector>

#include "enqueue_opt.h"
#include "object_drawer_opt.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "timing.h"

namespace propti {

namespace {

// ---------------------------------------------------------------------------
// Retail RendDX9.dll OverGrowth ABI structs (verified via disassembly 0x100CAD60)
// ---------------------------------------------------------------------------

struct LocalBoundingBoxRaw {
    Vec3 minPt;              // +0x00
    Vec3 maxPt;              // +0x0C
    float radiusFromOrigin;  // +0x18
    float pad1C;             // +0x1C
    uint8_t derivedDirty;    // +0x20
    uint8_t pad21[0x1B];     // +0x21..+0x3B
};
static_assert(sizeof(LocalBoundingBoxRaw) == 0x3C, "LocalBoundingBox is 0x3C bytes");

struct FrustumRaw {
    Plane3 planes[6];        // +0x000..+0x05F
    uint8_t pad60[0xFC];     // +0x060..+0x15B
    int32_t pVertexIndex[6]; // +0x15C..+0x173
};
static_assert(offsetof(FrustumRaw, pVertexIndex) == 0x15C, "frustum pVertexIndex");

struct OverGrowthInstanceRaw {
    int32_t geometryIndex;   // +0x00
    Mat4 transform;          // +0x04 (+0x34..+0x3C = translation)
    float scale;             // +0x44
    float cullRadius;        // +0x48
    float radiusToSame;      // +0x4C
    float radiusToOthers;    // +0x50
    float shadow;            // +0x54
    uint8_t generated;       // +0x58
    uint8_t pad59[3];        // +0x59..+0x5B
    float lodFadeState;      // +0x5C
};
static_assert(sizeof(OverGrowthInstanceRaw) == 0x60, "OverGrowthInstance is 0x60 bytes");

struct OverGrowthPatchRaw {
    Vec3 position;                                // +0x00
    VC71Vector<OverGrowthInstanceRaw> instances;  // +0x0C (+0x10=_First, +0x14=_Last)
    float coverage[16];                           // +0x1C
    LocalBoundingBoxRaw bounds;                   // +0x5C..+0x97
};
static_assert(sizeof(OverGrowthPatchRaw) == 0x98, "OverGrowthPatch is 0x98 bytes");

struct OverGrowthGeometryRecordRaw {
    uint8_t name[28];        // +0x00 VC7.1 std::string
    void* geometry;          // +0x1C
    uint32_t vertexCounts[2];// +0x20
    uint32_t indexCounts[2]; // +0x28
    void* objectTemplate;    // +0x30
    void* geometryTemplate;  // +0x34
    uint32_t poolUsed;       // +0x38
    VC71Vector<void*> pool;  // +0x3C
    float distanceScale;     // +0x4C
};
static_assert(sizeof(OverGrowthGeometryRecordRaw) == 0x50, "OverGrowthGeometryRecord is 0x50 bytes");

struct OverGrowthGeometryPairRaw {
    OverGrowthGeometryRecordRaw lod;   // +0x00
    OverGrowthGeometryRecordRaw full;  // +0x50
};
static_assert(sizeof(OverGrowthGeometryPairRaw) == 0xA0, "OverGrowthGeometryPair is 0xA0 bytes");

struct OverGrowthCellRaw {
    void* vptr;                                    // +0x00
    uint8_t visible;                               // +0x04
    uint8_t built;                                 // +0x05
    uint8_t empty;                                 // +0x06
    uint8_t pad07;                                 // +0x07
    Vec3 pos;                                      // +0x08
    float size;                                    // +0x14
    float fade;                                    // +0x18
    float distToCam;                               // +0x1C
    LocalBoundingBoxRaw bounds;                    // +0x20..+0x5B
    int32_t cellX;                                 // +0x5C
    int32_t cellZ;                                 // +0x60
    uint8_t hasCloseOverride;                      // +0x64
    uint8_t pad65[0x227];                          // +0x65..+0x28B
    VC71Vector<OverGrowthInstanceRaw*> lowLodInsts;// +0x28C..+0x29B
    uint8_t pad29C[4];                             // +0x29C..+0x29F
    OverGrowthPatchRaw* lastPatch;                 // +0x2A0
    void* batches[2];                              // +0x2A4 = m_meshA (non-tile_), +0x2A8 = m_meshB (tile_)
};
static_assert(offsetof(OverGrowthCellRaw, batches) == 0x2A4, "cell batches");
static_assert(offsetof(OverGrowthCellRaw, visible) == 0x04, "cell visible");
static_assert(offsetof(OverGrowthCellRaw, built) == 0x05, "cell built");
static_assert(offsetof(OverGrowthCellRaw, empty) == 0x06, "cell empty");
static_assert(offsetof(OverGrowthCellRaw, pos) == 0x08, "cell pos");
static_assert(offsetof(OverGrowthCellRaw, size) == 0x14, "cell size");
static_assert(offsetof(OverGrowthCellRaw, fade) == 0x18, "cell fade");
static_assert(offsetof(OverGrowthCellRaw, distToCam) == 0x1C, "cell distToCam");
static_assert(offsetof(OverGrowthCellRaw, bounds) == 0x20, "cell bounds");
static_assert(offsetof(OverGrowthCellRaw, cellX) == 0x5C, "cell cellX");
static_assert(offsetof(OverGrowthCellRaw, cellZ) == 0x60, "cell cellZ");
static_assert(offsetof(OverGrowthCellRaw, hasCloseOverride) == 0x64, "cell hasCloseOverride");
static_assert(offsetof(OverGrowthCellRaw, lowLodInsts) == 0x28C, "cell lowLodInsts");
static_assert(offsetof(OverGrowthCellRaw, lastPatch) == 0x2A0, "cell lastPatch");
static_assert(sizeof(OverGrowthCellRaw) == 0x2AC, "OverGrowthCell is 0x2AC bytes");

struct OverGrowthRaw {
    void* vptr;                                    // +0x00
    Vec3 cameraPosition;                           // +0x04
    int32_t gridSize;                              // +0x10
    float cellSize;                                // +0x14
    uint32_t randomSeed;                           // +0x18
    uint8_t enabled;                               // +0x1C
    uint8_t pad1D;                                 // +0x1D
    uint8_t initialized;                           // +0x1E
    uint8_t pad1F;                                 // +0x1F
    float viewDistanceFade;                        // +0x20
    float viewDistance;                            // +0x24
    float viewDistanceScale;                       // +0x28
    float heightFadeDivisor;                       // +0x2C
    float minHeightFade;                           // +0x30
    float nearFadeDistance;                        // +0x34
    uint8_t forceRebuild;                          // +0x38
    uint8_t pad39[0x13];                           // +0x39..+0x4B
    VC71Vector<OverGrowthGeometryPairRaw> geometries; // +0x4C (+0x50=_First)
    uint8_t pad5C[0x40];                           // +0x5C..+0x9B
    uint32_t pathLen;                              // +0x9C (m_path._Mysize)
    uint8_t padA0[0x0C];                           // +0xA0..+0xAB
    void* terrain;                                 // +0xAC
    uint8_t padB0[0x14];                           // +0xB0..+0xC3
    float closeDistance;                           // +0xC4
    float closeDistPercentage;                     // +0xC8
    float closeDistFade;                           // +0xCC
    uint32_t padD0;                                // +0xD0
    uint8_t drawNear;                              // +0xD4
    uint8_t updateBeforeRender;                    // +0xD5
    uint8_t padD6[2];                              // +0xD6..+0xD7
    int32_t patchCountX;                           // +0xD8
    int32_t patchCountZ;                           // +0xDC
    OverGrowthPatchRaw* patches;                   // +0xE0
    OverGrowthCellRaw** cells;                     // +0xE4
    uint8_t padE8[0x0C];                           // +0xE8..+0xF3
    float distScaleMul;                            // +0xF4
    float lodTimer;                                // +0xF8
};
static_assert(offsetof(OverGrowthRaw, cameraPosition) == 0x04, "cameraPosition");
static_assert(offsetof(OverGrowthRaw, gridSize) == 0x10, "gridSize");
static_assert(offsetof(OverGrowthRaw, initialized) == 0x1E, "initialized");
static_assert(offsetof(OverGrowthRaw, viewDistanceFade) == 0x20, "viewDistanceFade");
static_assert(offsetof(OverGrowthRaw, viewDistance) == 0x24, "viewDistance");
static_assert(offsetof(OverGrowthRaw, heightFadeDivisor) == 0x2C, "heightFadeDivisor");
static_assert(offsetof(OverGrowthRaw, minHeightFade) == 0x30, "minHeightFade");
static_assert(offsetof(OverGrowthRaw, nearFadeDistance) == 0x34, "nearFadeDistance");
static_assert(offsetof(OverGrowthRaw, forceRebuild) == 0x38, "forceRebuild");
static_assert(offsetof(OverGrowthRaw, geometries) == 0x4C, "geometries");
static_assert(offsetof(OverGrowthRaw, pathLen) == 0x9C, "pathLen");
static_assert(offsetof(OverGrowthRaw, terrain) == 0xAC, "terrain");
static_assert(offsetof(OverGrowthRaw, closeDistance) == 0xC4, "closeDistance");
static_assert(offsetof(OverGrowthRaw, drawNear) == 0xD4, "drawNear");
static_assert(offsetof(OverGrowthRaw, updateBeforeRender) == 0xD5, "updateBeforeRender");
static_assert(offsetof(OverGrowthRaw, patches) == 0xE0, "patches");
static_assert(offsetof(OverGrowthRaw, cells) == 0xE4, "cells");
static_assert(offsetof(OverGrowthRaw, distScaleMul) == 0xF4, "distScaleMul");
static_assert(offsetof(OverGrowthRaw, lodTimer) == 0xF8, "lodTimer");

// ---------------------------------------------------------------------------
// Function pointer types & globals
// ---------------------------------------------------------------------------

struct OverGrowthBatchRaw {
    void* vptr;              // +0x00
    void* vb;                // +0x04 (IDirect3DVertexBuffer9*)
    void* ib;                // +0x08 (IDirect3DIndexBuffer9*)
    uint8_t pad0C[0x168];    // +0x0C..+0x173
    uint8_t isLocked;        // +0x174
    uint8_t pad175[3];       // +0x175..+0x177
    void* vbPtr;             // +0x178
    void* ibPtr;             // +0x17C
    uint8_t pad180[8];       // +0x180..+0x187
    int32_t curIdxCount;     // +0x188
    int32_t curVertCount;    // +0x18C
    int32_t maxVertCount;    // +0x190
    int32_t maxIdxCount;     // +0x194
};
static_assert(offsetof(OverGrowthBatchRaw, vb) == 0x04, "batch vb");
static_assert(offsetof(OverGrowthBatchRaw, ib) == 0x08, "batch ib");
static_assert(offsetof(OverGrowthBatchRaw, curIdxCount) == 0x188, "batch curIdxCount");
static_assert(offsetof(OverGrowthBatchRaw, curVertCount) == 0x18C, "batch curVertCount");
static_assert(offsetof(OverGrowthBatchRaw, maxVertCount) == 0x190, "batch maxVertCount");
static_assert(offsetof(OverGrowthBatchRaw, maxIdxCount) == 0x194, "batch maxIdxCount");

struct OgPackedVert {
    int16_t px, py, pz, shadow;
    uint8_t nz, ny, nx, pad;
    int16_t u, v;
};
static_assert(sizeof(OgPackedVert) == 16, "OgPackedVert is 16 bytes");

struct OgCachedSubmesh {
    const float* verts = nullptr;      // stride 0x20: pos(3), norm(3), uv(2)
    const uint16_t* indices = nullptr;
    int32_t vertCount = 0;
    int32_t idxCount = 0;
    float atlas[4] = {1.0f, 1.0f, 0.0f, 0.0f};
    uint8_t batchIdx = 0;
};

struct OgCachedLodGeom {
    void* lodGeom = nullptr;
    bool resolved = false;
    bool valid = false;
    std::vector<OgCachedSubmesh> submeshes;
};

struct LowLodJob;

struct OgFastRebuildJob {
    LowLodJob* job = nullptr;
    Vec3 origin{};
    uint8_t useRetail = 0;
    uint8_t overflowed = 0;
    std::vector<OverGrowthInstanceRaw*> newInsts;
    std::vector<OgPackedVert> verts[2];
    std::vector<uint16_t> idxs[2];
};

using FnOgUpdate          = void (__attribute__((thiscall)) *)(OverGrowthRaw*, void*);
using FnOgResetPools      = void (__attribute__((thiscall)) *)(OverGrowthRaw*);
using FnOgAcquireGeom     = void* (__attribute__((thiscall)) *)(OverGrowthGeometryRecordRaw*, OverGrowthInstanceRaw*);
using FnOgSetDistFade     = void (__attribute__((thiscall)) *)(void*, float);
using FnAttachShadowRecv  = void (__attribute__((thiscall)) *)(void*, void*);
using FnIsMultisample     = uint8_t (__attribute__((thiscall)) *)(void*);
using FnGeomDraw          = void (__attribute__((thiscall)) *)(void*, void*, void*, int);
using FnAtlasLookup       = const float* (__attribute__((thiscall)) *)(void*, const void*);
using FnStrCtorCstr       = void* (__attribute__((thiscall)) *)(void*, const char*);
using FnStrDtor           = void (__attribute__((thiscall)) *)(void*);
using FnD3DBufLock        = int32_t (__stdcall *)(void*, uint32_t, uint32_t, void**, uint32_t);
using FnD3DBufUnlock      = int32_t (__stdcall *)(void*);

uint8_t* g_rendBase = nullptr;
ThreadPool* g_pool = nullptr;
bool g_mtOverGrowth = false;
bool g_logEnabled = false;

FnOgUpdate         g_ogUpdate = nullptr;
FnOgUpdate         g_ogBaseUpdateCells = nullptr;
FnOgResetPools     g_ogResetPools = nullptr;
FnOgAcquireGeom    g_ogAcquireGeom = nullptr;
FnOgSetDistFade    g_ogSetDistFade = nullptr;
FnAttachShadowRecv g_attachShadowRecv = nullptr;
FnIsMultisample    g_isMultisample = nullptr;
FnAtlasLookup      g_atlasLookup = nullptr;
FnStrCtorCstr*     g_iatStrCtorCstr = nullptr;
FnStrDtor*         g_iatStrDtor = nullptr;

void** g_rendererBasePtr = nullptr;
void** g_lightManagerPtr = nullptr;
void** g_objectDrawerPtr = nullptr;
uint8_t* g_drawObjInstsPtr = nullptr;
uint8_t* g_ogFrustumCullPtr = nullptr;
uint8_t* g_ogDistanceCullPtr = nullptr;

// Telemetry
uint64_t g_statCalls = 0;
uint64_t g_statPatchesVisited = 0;
uint64_t g_statInstsTested = 0;
uint64_t g_statInstsVisible = 0;
uint64_t g_statGeomsQueued = 0;
uint64_t g_statShadowSkips = 0;
uint64_t g_statShadowCalls = 0;
uint64_t g_statParallelBatches = 0;
uint64_t g_statLowLodRebuilds = 0;
uint64_t g_statLowLodFastReb = 0;
uint64_t g_statLowLodFbReb = 0;
uint64_t g_statFbCap = 0;
uint64_t g_statFbBatchNull = 0;
uint64_t g_statFbGeom = 0;
uint64_t g_statFbOverflow = 0;
uint64_t g_statFbUpload = 0;
uint64_t g_statFbOther = 0;
uint32_t g_geomFailStage = 0;
int64_t g_ticksTotal = 0;
int64_t g_ticksUpdateCells = 0;
int64_t g_ticksOgBase = 0;
int64_t g_ticksOgLod = 0;
int64_t g_ticksOgLodDiff = 0;
int64_t g_ticksOgLodReb = 0;
int64_t g_maxTicksOgLodReb = 0;
int64_t g_ticksOgCull = 0;
int64_t g_ticksOgRnd = 0;
int64_t g_ticksCull = 0;
int64_t g_ticksAcquire = 0;
int64_t g_ticksEnqueue = 0;

// ---------------------------------------------------------------------------
// Exact math helpers (matching OpenBF2 OverGrowthRender.cpp / RendDX9)
// ---------------------------------------------------------------------------

inline float clampFloat(float v, float lo, float hi) {
    if (v >= hi) v = hi;
    if (!(v >= lo)) v = lo;
    return v;
}

inline float minFloat(float a, float b) {
    return (a < b) ? a : b;
}

inline float maxFloat(float a, float b) {
    return (a < b) ? b : a;
}

inline bool boxIntersectsSphere(const LocalBoundingBoxRaw& b, const Vec3& p, float radius) {
    float dist = 0.0f;
    if (p.x < b.minPt.x) { const float t = p.x - b.minPt.x; dist = t * t; }
    else if (p.x > b.maxPt.x) { const float t = p.x - b.maxPt.x; dist = t * t; }
    if (p.y < b.minPt.y) { const float t = p.y - b.minPt.y; dist += t * t; }
    else if (p.y > b.maxPt.y) { const float t = p.y - b.maxPt.y; dist += t * t; }
    if (p.z < b.minPt.z) { const float t = p.z - b.minPt.z; dist += t * t; }
    else if (p.z > b.maxPt.z) { const float t = p.z - b.maxPt.z; dist += t * t; }
    return dist <= radius * radius;
}

struct alignas(16) OgFrustumSSE {
    __m128 nx0, ny0, nz0, d0; // planes 4, 5, 0, 1
    __m128 nx1, ny1, nz1, d1; // planes 2, 3, 2, 3
};

inline OgFrustumSSE buildOgFrustumSSE(const FrustumRaw& f) {
    const Plane3* p = f.planes;
    OgFrustumSSE s;
    s.nx0 = _mm_set_ps(p[1].nx, p[0].nx, p[5].nx, p[4].nx);
    s.ny0 = _mm_set_ps(p[1].ny, p[0].ny, p[5].ny, p[4].ny);
    s.nz0 = _mm_set_ps(p[1].nz, p[0].nz, p[5].nz, p[4].nz);
    s.d0  = _mm_set_ps(p[1].d,  p[0].d,  p[5].d,  p[4].d);
    s.nx1 = _mm_set_ps(p[3].nx, p[2].nx, p[3].nx, p[2].nx);
    s.ny1 = _mm_set_ps(p[3].ny, p[2].ny, p[3].ny, p[2].ny);
    s.nz1 = _mm_set_ps(p[3].nz, p[2].nz, p[3].nz, p[2].nz);
    s.d1  = _mm_set_ps(p[3].d,  p[2].d,  p[3].d,  p[2].d);
    return s;
}

inline bool frustumContainsSphereSSE(const OgFrustumSSE& f, const Vec3& p, float radius, bool& fullyInside) {
    const __m128 px = _mm_set1_ps(p.x);
    const __m128 py = _mm_set1_ps(p.y);
    const __m128 pz = _mm_set1_ps(p.z);
    const __m128 r  = _mm_set1_ps(radius);
    const __m128 d0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx0, px), _mm_mul_ps(f.ny0, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz0, pz), f.d0));
    if (_mm_movemask_ps(_mm_cmpgt_ps(d0, r)) != 0) return false;
    const __m128 d1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx1, px), _mm_mul_ps(f.ny1, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz1, pz), f.d1));
    if (_mm_movemask_ps(_mm_cmpgt_ps(d1, r)) != 0) return false;
    const __m128 s0 = _mm_add_ps(d0, r);
    const __m128 s1 = _mm_add_ps(d1, r);
    fullyInside = (_mm_movemask_ps(_mm_and_ps(s0, s1)) == 0xF);
    return true;
}

inline uint32_t floatBits(float v) {
    uint32_t bits = 0;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

// O(1) exact local-space p-vertex test matching retail boxIntersectsFrustum(box, frustum, transform, mask = 5)
// (planes 0 and 2), with early exit on plane 0.
inline bool boxIntersectsFrustumMask5(const LocalBoundingBoxRaw& b, const FrustumRaw& f, const Mat4& xform) {
    const float* m = xform.m;
    const float minX = b.minPt.x, minY = b.minPt.y, minZ = b.minPt.z;
    const float maxX = b.maxPt.x, maxY = b.maxPt.y, maxZ = b.maxPt.z;

    const Plane3& p0 = f.planes[0];
    {
        const float nx = p0.nx, ny = p0.ny, nz = p0.nz;
        const float lx = m[0] * nx + m[1] * ny + m[2]  * nz;
        const float ly = m[4] * nx + m[5] * ny + m[6]  * nz;
        const float lz = m[8] * nx + m[9] * ny + m[10] * nz;
        const float ld = m[12] * nx + m[13] * ny + m[14] * nz + p0.d;
        const float px = (lx >= 0.0f) ? minX : maxX;
        const float py = (ly >= 0.0f) ? minY : maxY;
        const float pz = (lz >= 0.0f) ? minZ : maxZ;
        if (px * lx + py * ly + pz * lz + ld > 0.0f) return false;
    }

    const Plane3& p2 = f.planes[2];
    {
        const float nx = p2.nx, ny = p2.ny, nz = p2.nz;
        const float lx = m[0] * nx + m[1] * ny + m[2]  * nz;
        const float ly = m[4] * nx + m[5] * ny + m[6]  * nz;
        const float lz = m[8] * nx + m[9] * ny + m[10] * nz;
        const float ld = m[12] * nx + m[13] * ny + m[14] * nz + p2.d;
        const float px = (lx >= 0.0f) ? minX : maxX;
        const float py = (ly >= 0.0f) ? minY : maxY;
        const float pz = (lz >= 0.0f) ? minZ : maxZ;
        if (px * lx + py * ly + pz * lz + ld > 0.0f) return false;
    }

    return true;
}

// No-scroll cache for BaseUpdateCells (when self->updateBeforeRender == 0).
struct OgCellCache {
    OverGrowthRaw* self = nullptr;
    int32_t gridSize = 0;
    int32_t camCellX = 0;
    int32_t camCellZ = 0;
    uint32_t cellSizeBits = 0;
    uint32_t viewDistBits = 0;
    uint32_t viewDistFadeBits = 0;
    uint32_t camXBits = 0;
    uint32_t camYBits = 0;
    uint32_t camZBits = 0;
    uint8_t forceAllVisible = 0;
    bool valid = false;
};

OgCellCache g_ogCellCache{};

inline void recordOgCellCache(OverGrowthRaw* self, int32_t gridSize, int32_t camCellX, int32_t camCellZ,
                              uint32_t cellSizeBits, uint32_t viewDistBits, uint32_t viewDistFadeBits,
                              uint32_t camXBits, uint32_t camYBits, uint32_t camZBits,
                              uint8_t forceAllVisible) {
    g_ogCellCache.self = self;
    g_ogCellCache.gridSize = gridSize;
    g_ogCellCache.camCellX = camCellX;
    g_ogCellCache.camCellZ = camCellZ;
    g_ogCellCache.cellSizeBits = cellSizeBits;
    g_ogCellCache.viewDistBits = viewDistBits;
    g_ogCellCache.viewDistFadeBits = viewDistFadeBits;
    g_ogCellCache.camXBits = camXBits;
    g_ogCellCache.camYBits = camYBits;
    g_ogCellCache.camZBits = camZBits;
    g_ogCellCache.forceAllVisible = forceAllVisible;
    g_ogCellCache.valid = (self->enabled != 0 && self->initialized != 0 && self->forceRebuild == 0 &&
                           gridSize > 0 && self->cellSize > 0.0f && self->viewDistance > 0.0f &&
                           self->cells != nullptr);
}

// Fast path for retail OverGrowth::BaseUpdateCells (0x1015F2B0) when camera stays in the same grid cell.
void updateCellsNoScrollFast(OverGrowthRaw* self, void* view) {
    if (!self->enabled) return;

    if (!self->initialized || self->forceRebuild || self->gridSize <= 0 ||
        self->cellSize <= 0.0f || self->viewDistance <= 0.0f || !self->cells || !view) {
        g_ogBaseUpdateCells(self, view);
        g_ogCellCache.valid = false;
        return;
    }

    using FnGetPtr = const void* (__attribute__((thiscall)) *)(void*);
    const float* invView = static_cast<const float*>(
        reinterpret_cast<FnGetPtr>(vtblOf(view)[0x64 / 4])(view));
    if (!invView) {
        g_ogBaseUpdateCells(self, view);
        g_ogCellCache.valid = false;
        return;
    }

    const Vec3 newCam{invView[12], invView[13], invView[14]};
    const float cellSize = self->cellSize;
    const float viewDist = self->viewDistance;
    const float viewDistFade = self->viewDistanceFade;
    const int32_t gridSize = self->gridSize;
    const float invCellSize = 1.0f / cellSize;
    const int32_t camCellX = static_cast<int32_t>(newCam.x * invCellSize);
    const int32_t camCellZ = static_cast<int32_t>(newCam.z * invCellSize);
    const uint8_t forceAllVisible = *(g_rendBase + proffsets::renddx9::kGlobal_OgForceAllVisible);

    const uint32_t camXBits = floatBits(newCam.x);
    const uint32_t camYBits = floatBits(newCam.y);
    const uint32_t camZBits = floatBits(newCam.z);
    const uint32_t cellSizeBits = floatBits(cellSize);
    const uint32_t viewDistBits = floatBits(viewDist);
    const uint32_t viewDistFadeBits = floatBits(viewDistFade);

    // First call, changed instance/grid, or camera scrolled to a new cell: let retail build/wrap cleanly.
    if (!g_ogCellCache.valid ||
        g_ogCellCache.self != self ||
        g_ogCellCache.gridSize != gridSize ||
        g_ogCellCache.camCellX != camCellX ||
        g_ogCellCache.camCellZ != camCellZ) {
        g_ogBaseUpdateCells(self, view);
        recordOgCellCache(self, gridSize, camCellX, camCellZ, cellSizeBits, viewDistBits,
                          viewDistFadeBits, camXBits, camYBits, camZBits, forceAllVisible);
        return;
    }

    self->cameraPosition = newCam;

    // Bit-equal camera & parameters: skip per-cell loop completely.
    if (g_ogCellCache.camXBits == camXBits &&
        g_ogCellCache.camYBits == camYBits &&
        g_ogCellCache.camZBits == camZBits &&
        g_ogCellCache.cellSizeBits == cellSizeBits &&
        g_ogCellCache.viewDistBits == viewDistBits &&
        g_ogCellCache.viewDistFadeBits == viewDistFadeBits &&
        g_ogCellCache.forceAllVisible == forceAllVisible) {
        return;
    }

    const int32_t half = gridSize / 2;
    const int32_t wrapBase = gridSize * 100;
    const float halfCellSz = cellSize * 0.5f;
    const float invViewDist = 1.0f / viewDist;
    const bool hasFade = (viewDistFade != 0.0f);
    const float fadeStart = 1.0f - viewDistFade;
    const float invFade = hasFade ? (1.0f / viewDistFade) : 0.0f;
    OverGrowthCellRaw** cells = self->cells;

    for (int32_t row = 0; row < gridSize; ++row) {
        const int32_t expZ = half - ((wrapBase + row + camCellZ) % gridSize) + camCellZ;
        const int32_t rowBase = row * gridSize;
        for (int32_t col = 0; col < gridSize; ++col) {
            OverGrowthCellRaw* cell = cells[col + rowBase];
            const int32_t expX = half - ((wrapBase + col + camCellX) % gridSize) + camCellX;
            if (!cell || !cell->built || cell->cellX != expX || cell->cellZ != expZ) {
                g_ogBaseUpdateCells(self, view);
                recordOgCellCache(self, gridSize, camCellX, camCellZ, cellSizeBits, viewDistBits,
                                  viewDistFadeBits, camXBits, camYBits, camZBits, forceAllVisible);
                return;
            }

            const float px = cell->pos.x;
            const float py = cell->pos.y;
            const float pz = cell->pos.z;
            const float sz = cell->size;

            const float cdx = (px + halfCellSz) - newCam.x;
            const float cdy = py - newCam.y;
            const float cdz = (pz + halfCellSz) - newCam.z;
            cell->distToCam = std::sqrt(cdx * cdx + cdy * cdy + cdz * cdz);

            const float dx0 = px - newCam.x;
            const float dx1 = (px + sz) - newCam.x;
            const float dz0 = pz - newCam.z;
            const float dz1 = (pz + sz) - newCam.z;
            const float d0 = dx0 * dx0 + cdy * cdy + dz0 * dz0;
            const float d1 = dx1 * dx1 + cdy * cdy + dz0 * dz0;
            const float d2 = dx1 * dx1 + cdy * cdy + dz1 * dz1;
            const float d3 = dx0 * dx0 + cdy * cdy + dz1 * dz1;
            float minD2 = (d0 < d1) ? d0 : d1;
            if (d2 < minD2) minD2 = d2;
            if (d3 < minD2) minD2 = d3;
            const float distToPatch = std::sqrt(minD2);

            const float normDist = distToPatch * invViewDist;
            const bool inRange = (normDist < 1.0f);
            if (hasFade && normDist > fadeStart) {
                cell->fade = clampFloat((1.0f - normDist) * invFade, 0.0f, 1.0f);
            } else {
                cell->fade = 1.0f;
            }
            cell->visible = (inRange || forceAllVisible != 0) ? 1u : 0u;
        }
    }

    g_ogCellCache.camXBits = camXBits;
    g_ogCellCache.camYBits = camYBits;
    g_ogCellCache.camZBits = camZBits;
    g_ogCellCache.cellSizeBits = cellSizeBits;
    g_ogCellCache.viewDistBits = viewDistBits;
    g_ogCellCache.viewDistFadeBits = viewDistFadeBits;
    g_ogCellCache.forceAllVisible = forceAllVisible;
}

// ---------------------------------------------------------------------------
// Per-frame scratch arenas (zero alloc after warmup)
// ---------------------------------------------------------------------------

struct TypeCullMeta {
    float cullRadiusScale = 1.0f;
    float extraDist = 0.0f;
    float sqrtDistScale = 1.0f;
    float radius = 0.0f;
    LocalBoundingBoxRaw bounds{};
    bool valid = false;
};

struct VisibleInst {
    OverGrowthInstanceRaw* inst;
    float fade;
};

struct PatchSlice {
    OverGrowthInstanceRaw* first;
    uint32_t count;
    uint32_t prefixStart;
};

struct alignas(64) AlignedVisVec {
    std::vector<VisibleInst> v;
};

struct LowLodJob {
    OverGrowthCellRaw* cell;
    OverGrowthPatchRaw* patch;
    uint8_t patchChanged;
    uint8_t needsRebuild;
};

struct LowLodCtx {
    LowLodJob* jobs;
    Vec3 camPos;
    const std::vector<TypeCullMeta>* typeMeta;
};

std::vector<TypeCullMeta> g_typeMeta;
std::vector<PatchSlice> g_patchSlices;
std::vector<uint32_t> g_patchStamp;
uint32_t g_patchStampGen = 0;
std::vector<LowLodJob> g_lowLodJobs;
std::vector<OgCachedLodGeom> g_cachedLodGeoms;
std::vector<OgFastRebuildJob> g_fastRebJobs;
std::vector<uint32_t> g_fastPackIndices;
std::vector<OverGrowthCellRaw*> g_visCells;
AlignedVisVec g_workerVis[kMaxWorkers];
std::vector<void*> g_queuedGeoms;

// Resolve per-(geometryIndex, submesh) atlas UV rect & batch index ONCE per map load,
// using RendDX9's own MSVCP71 std::string ctor/dtor and TextureAtlas::getRect (0x10015910).
const OgCachedLodGeom* ensureCachedLodGeom(const OverGrowthRaw* self, int32_t gIdx) {
    const uint32_t typeCount = static_cast<uint32_t>(self->geometries.size());
    if (static_cast<uint32_t>(gIdx) >= typeCount) return nullptr;
    if (g_cachedLodGeoms.size() < typeCount) {
        g_cachedLodGeoms.resize(typeCount);
    }
    OgCachedLodGeom& cache = g_cachedLodGeoms[gIdx];
    void* lodGeom = self->geometries.first[gIdx].lod.geometry;
    if (cache.resolved && cache.lodGeom == lodGeom) {
        return cache.valid ? &cache : nullptr;
    }

    cache.lodGeom = lodGeom;
    cache.resolved = true;
    cache.valid = false;
    cache.submeshes.clear();

    if (!lodGeom || !g_atlasLookup || !g_iatStrCtorCstr || !g_iatStrDtor) { g_geomFailStage = 1; return nullptr; }
    FnStrCtorCstr fnStrCtor = *g_iatStrCtorCstr;
    FnStrDtor fnStrDtor = *g_iatStrDtor;
    if (!fnStrCtor || !fnStrDtor) { g_geomFailStage = 2; return nullptr; }

    using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
    void* lodTmpl = reinterpret_cast<FnGetPtr>(vtblOf(lodGeom)[0x38 / 4])(lodGeom);
    if (!lodTmpl) { g_geomFailStage = 3; return nullptr; }
    const auto* lgb = static_cast<const uint8_t*>(lodTmpl);
    if (!isReadable(lgb + 0xD0, sizeof(void*))) { g_geomFailStage = 3; return nullptr; }
    const uint8_t* pD0 = *reinterpret_cast<const uint8_t* const*>(lgb + 0xD0);
    if (!pD0 || !isReadable(pD0 + 0x04, sizeof(void*))) { g_geomFailStage = 4; return nullptr; }
    const uint8_t* pD4 = *reinterpret_cast<const uint8_t* const*>(pD0 + 0x04);
    if (!pD4 || !isReadable(pD4 + 0x04, 8)) { g_geomFailStage = 5; return nullptr; }
    const uint8_t* matFirst = *reinterpret_cast<const uint8_t* const*>(pD4 + 0x04);
    const uint8_t* matLast  = *reinterpret_cast<const uint8_t* const*>(pD4 + 0x08);
    if (!matFirst || matLast < matFirst) { g_geomFailStage = 6; return nullptr; }

    const ptrdiff_t matBytes = matLast - matFirst;
    const size_t subCount = static_cast<size_t>(matBytes) / 0x204u;
    if (subCount == 0u || subCount > 64u) { g_geomFailStage = 7; return nullptr; }

    void* atlas = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(self) + 0xFC);
    cache.submeshes.reserve(subCount);

    for (size_t s = 0; s < subCount; ++s) {
        const uint8_t* mat = matFirst + s * 0x204u;
        if (!isReadable(mat, 0x1ECu)) { g_geomFailStage = 8; return nullptr; }

        OgCachedSubmesh sm{};
        sm.verts = *reinterpret_cast<const float* const*>(mat + 0x1DC);
        sm.indices = *reinterpret_cast<const uint16_t* const*>(mat + 0x1E0);
        sm.vertCount = *reinterpret_cast<const int32_t*>(mat + 0x1E4);
        sm.idxCount = *reinterpret_cast<const int32_t*>(mat + 0x1E8);
        if (sm.vertCount < 0 || sm.idxCount < 0) { g_geomFailStage = 9; return nullptr; }
        if (sm.vertCount > 0 && (!sm.verts || !isReadable(sm.verts, static_cast<size_t>(sm.vertCount) * 0x20u))) {
            g_geomFailStage = 10; return nullptr;
        }
        if (sm.idxCount > 0 && (!sm.indices || !isReadable(sm.indices, static_cast<size_t>(sm.idxCount) * 2u))) {
            g_geomFailStage = 11; return nullptr;
        }

        const uint8_t* m28 = *reinterpret_cast<const uint8_t* const*>(mat + 0x28);
        if (!m28 || !isReadable(m28 + 0x2C, sizeof(void*))) { g_geomFailStage = 12; return nullptr; }
        const uint8_t* m2c = *reinterpret_cast<const uint8_t* const*>(m28 + 0x2C);
        if (!m2c || !isReadable(m2c + 0x58, sizeof(VC71String))) { g_geomFailStage = 13; return nullptr; }

        // Read & normalize slashes -> '/', lowercase (matches 0x100753E0/0x10076120), check "tile_"
        char norm[260];
        if (!readVc71String(reinterpret_cast<const VC71String*>(m2c + 0x58), norm, sizeof(norm) - 5u)) {
            g_geomFailStage = 14; return nullptr;
        }
        size_t rawLen = 0;
        for (; norm[rawLen] != '\0'; ++rawLen) {
            char c = norm[rawLen];
            if (c == '\\') norm[rawLen] = '/';
            else if (c >= 'A' && c <= 'Z') norm[rawLen] = static_cast<char>(c + ('a' - 'A'));
        }
        sm.batchIdx = (std::strstr(norm, "tile_") != nullptr) ? 1u : 0u;

        // Strip extension after last '/' and append ".dds" for atlas lookup
        const char* slash = std::strrchr(norm, '/');
        const char* base = slash ? (slash + 1) : norm;
        const char* dot = std::strrchr(base, '.');
        char ddsKey[264];
        const size_t stemLen = dot ? static_cast<size_t>(dot - norm) : rawLen;
        std::memcpy(ddsKey, norm, stemLen);
        std::memcpy(ddsKey + stemLen, ".dds", 5);

        if (atlas) {
            alignas(8) uint8_t vcStr[32]{};
            fnStrCtor(vcStr, ddsKey);
            const float* rect = g_atlasLookup(atlas, vcStr);
            if (rect && isReadable(rect, 16)) {
                sm.atlas[0] = rect[0];
                sm.atlas[1] = rect[1];
                sm.atlas[2] = rect[2];
                sm.atlas[3] = rect[3];
            }
            fnStrDtor(vcStr);
        }

        cache.submeshes.push_back(sm);
    }

    cache.valid = true;
    return &cache;
}

inline int16_t truncToI16(float v) {
    return static_cast<int16_t>(_mm_cvttss_si32(_mm_set_ss(v)));
}

inline uint8_t truncToU8(float v) {
    return static_cast<uint8_t>(_mm_cvttss_si32(_mm_set_ss(v)));
}

void packFastRebuildJob(OgFastRebuildJob& rj, const OgCachedLodGeom* lodGeoms, uint32_t typeCount) {
    rj.overflowed = 0u;
    rj.verts[0].clear();
    rj.verts[1].clear();
    rj.idxs[0].clear();
    rj.idxs[1].clear();

    OverGrowthCellRaw* cell = rj.job->cell;
    auto* batchA = static_cast<OverGrowthBatchRaw*>(cell->batches[0]);
    auto* batchB = static_cast<OverGrowthBatchRaw*>(cell->batches[1]);
    if (!batchA || !batchB) {
        rj.useRetail = 1u;
        return;
    }

    const float ox = rj.origin.x;
    const float oy = rj.origin.y;
    const float oz = rj.origin.z;
    constexpr float kPosScale = 109.22333526611328f;
    constexpr float kUvScale = 32767.0f;
    constexpr float kNormScale = 127.5f;

    const int32_t maxV[2] = {batchA->maxVertCount, batchB->maxVertCount};
    const int32_t maxI[2] = {batchA->maxIdxCount, batchB->maxIdxCount};

    for (const OverGrowthInstanceRaw* inst : rj.newInsts) {
        const uint32_t gIdx = static_cast<uint32_t>(inst->geometryIndex);
        if (gIdx >= typeCount) {
            rj.useRetail = 1u;
            return;
        }
        const OgCachedLodGeom& lg = lodGeoms[gIdx];
        if (!lg.valid) {
            rj.useRetail = 1u;
            return;
        }

        // Scaled 3x3 basis + translation (matches 0x10077FA0)
        const float* srcM = inst->transform.m;
        const float sc = inst->scale;
        const float m00 = srcM[0] * sc, m01 = srcM[1] * sc, m02 = srcM[2] * sc;
        const float m10 = srcM[4] * sc, m11 = srcM[5] * sc, m12 = srcM[6] * sc;
        const float m20 = srcM[8] * sc, m21 = srcM[9] * sc, m22 = srcM[10] * sc;
        const float tx = srcM[12], ty = srcM[13], tz = srcM[14];
        const int16_t shadowI16 = truncToI16(inst->shadow * kUvScale);

        for (const OgCachedSubmesh& sm : lg.submeshes) {
            const uint8_t b = sm.batchIdx;
            auto& outV = rj.verts[b];
            auto& outI = rj.idxs[b];
            const size_t baseV = outV.size();
            const size_t baseI = outI.size();
            if (static_cast<int32_t>(baseV + sm.vertCount) > maxV[b] ||
                static_cast<int32_t>(baseI + sm.idxCount) > maxI[b]) {
                rj.overflowed = 1u;
                return;
            }

            if (sm.vertCount > 0) {
                outV.resize(baseV + static_cast<size_t>(sm.vertCount));
                OgPackedVert* dst = outV.data() + baseV;
                const float* src = sm.verts;
                const float a0 = sm.atlas[0], a1 = sm.atlas[1], a2 = sm.atlas[2], a3 = sm.atlas[3];
                for (int32_t v = 0; v < sm.vertCount; ++v, src += 8) {
                    const float px = src[0], py = src[1], pz = src[2];
                    const float wx = px * m00 + py * m10 + pz * m20 + tx - ox;
                    const float wy = px * m01 + py * m11 + pz * m21 + ty - oy;
                    const float wz = px * m02 + py * m12 + pz * m22 + tz - oz;

                    const float su = clampFloat(src[6], -1.0f, 1.0f);
                    const float sv = clampFloat(src[7], -1.0f, 1.0f);

                    const float nx = src[3], ny = src[4], nz = src[5];
                    float wnx = nx * m00 + ny * m10 + nz * m20;
                    float wny = nx * m01 + ny * m11 + nz * m21;
                    float wnz = nx * m02 + ny * m12 + nz * m22;
                    const float nLenSq = wnx * wnx + wny * wny + wnz * wnz;
                    if (nLenSq > 1.0e-12f) {
                        const float invLen = 1.0f / std::sqrt(nLenSq);
                        wnx *= invLen;
                        wny *= invLen;
                        wnz *= invLen;
                    }

                    OgPackedVert& pv = dst[v];
                    pv.px = truncToI16(wx * kPosScale);
                    pv.py = truncToI16(wy * kPosScale);
                    pv.pz = truncToI16(wz * kPosScale);
                    pv.shadow = shadowI16;
                    pv.nz = truncToU8((wnz + 1.0f) * kNormScale);
                    pv.ny = truncToU8((wny + 1.0f) * kNormScale);
                    pv.nx = truncToU8((wnx + 1.0f) * kNormScale);
                    pv.pad = 0u;
                    pv.u = truncToI16((su * a0 + a2) * kUvScale);
                    pv.v = truncToI16((sv * a1 + a3) * kUvScale);
                }
            }

            if (sm.idxCount > 0) {
                outI.resize(baseI + static_cast<size_t>(sm.idxCount));
                uint16_t* dstI = outI.data() + baseI;
                const uint16_t* srcI = sm.indices;
                const uint16_t vOff = static_cast<uint16_t>(baseV);
                for (int32_t k = 0; k < sm.idxCount; ++k) {
                    dstI[k] = static_cast<uint16_t>(srcI[k] + vOff);
                }
            }
        }
    }
}

struct OgPackCtx {
    OgFastRebuildJob* jobs;
    const uint32_t* indices;
    const OgCachedLodGeom* lodGeoms;
    uint32_t typeCount;
};

void ogPackCellWorkerSlice(uint32_t begin, uint32_t end, uint32_t /*workerIdx*/, void* rawCtx) {
    auto* ctx = static_cast<const OgPackCtx*>(rawCtx);
    for (uint32_t i = begin; i < end; ++i) {
        packFastRebuildJob(ctx->jobs[ctx->indices[i]], ctx->lodGeoms, ctx->typeCount);
    }
}

bool uploadBatchBuffers(OverGrowthBatchRaw* batch,
                        const std::vector<OgPackedVert>& verts,
                        const std::vector<uint16_t>& idxs) {
    if (!batch) return false;
    if (verts.empty() || idxs.empty()) {
        batch->curVertCount = 0;
        batch->curIdxCount = 0;
        return true;
    }
    if (!batch->vb || !batch->ib) return false;
    const uint32_t vCount = static_cast<uint32_t>(verts.size());
    const uint32_t iCount = static_cast<uint32_t>(idxs.size());
    if (static_cast<int32_t>(vCount) > batch->maxVertCount ||
        static_cast<int32_t>(iCount) > batch->maxIdxCount) {
        return false;
    }

    const uint32_t vBytes = vCount * sizeof(OgPackedVert);
    const uint32_t iBytes = iCount * sizeof(uint16_t);
    void* vbDst = nullptr;
    void* ibDst = nullptr;
    void** vbVt = vtblOf(batch->vb);
    void** ibVt = vtblOf(batch->ib);
    auto vbLock = reinterpret_cast<FnD3DBufLock>(vbVt[0x2C / 4]);
    auto vbUnlock = reinterpret_cast<FnD3DBufUnlock>(vbVt[0x30 / 4]);
    auto ibLock = reinterpret_cast<FnD3DBufLock>(ibVt[0x2C / 4]);
    auto ibUnlock = reinterpret_cast<FnD3DBufUnlock>(ibVt[0x30 / 4]);

    if (vbLock(batch->vb, 0u, vBytes, &vbDst, 0u) < 0 || !vbDst) {
        return false;
    }
    if (ibLock(batch->ib, 0u, iBytes, &ibDst, 0u) < 0 || !ibDst) {
        vbUnlock(batch->vb);
        return false;
    }

    std::memcpy(vbDst, verts.data(), vBytes);
    std::memcpy(ibDst, idxs.data(), iBytes);
    ibUnlock(batch->ib);
    vbUnlock(batch->vb);

    batch->curVertCount = static_cast<int32_t>(vCount);
    batch->curIdxCount = static_cast<int32_t>(iCount);
    return true;
}

// Exact world-space 6-plane p-vertex test matching retail 0x101C8040 (called via 0x101C5B50).
inline bool boxIntersectsFrustumAll6(const LocalBoundingBoxRaw& b, const FrustumRaw& f) {
    for (int i = 0; i < 6; ++i) {
        const int32_t idx = f.pVertexIndex[i];
        float px = 0.0f, py = 0.0f, pz = 0.0f;
        if (static_cast<uint32_t>(idx) <= 7u) {
            px = (idx & 1) ? b.maxPt.x : b.minPt.x;
            py = (idx & 2) ? b.maxPt.y : b.minPt.y;
            pz = (idx & 4) ? b.maxPt.z : b.minPt.z;
        }
        const Plane3& pl = f.planes[i];
        if (px * pl.nx + py * pl.ny + pz * pl.nz + pl.d > 0.0f) {
            return false;
        }
    }
    return true;
}

// Populates per-geometry-type cull metadata. When scaleAndDistReady is true,
// skips redundant objectTemplate->vptr[+0x70]() and distance math already hoisted
// during updateOverGrowthFast.
void populateTypeCullMeta(const OverGrowthRaw* self, bool scaleAndDistReady, bool includeGeomBounds) {
    using FnGetPtr   = const void* (__attribute__((thiscall)) *)(void*);
    using FnGetFloat = float (__attribute__((thiscall)) *)(void*);

    const uint32_t typeCount = static_cast<uint32_t>(self->geometries.size());
    if (!scaleAndDistReady || g_typeMeta.size() != typeCount) {
        g_typeMeta.resize(typeCount);
        const float baseDist = self->closeDistance * self->viewDistanceScale;
        const OverGrowthGeometryPairRaw* types = self->geometries.first;
        for (uint32_t t = 0; t < typeCount; ++t) {
            const OverGrowthGeometryPairRaw& pair = types[t];
            TypeCullMeta& tm = g_typeMeta[t];
            tm.cullRadiusScale = pair.full.objectTemplate
                ? reinterpret_cast<FnGetFloat>(vtblOf(pair.full.objectTemplate)[0x70 / 4])(pair.full.objectTemplate)
                : 1.0f;
            tm.extraDist = baseDist * pair.full.distanceScale;
            tm.sqrtDistScale = std::sqrt(pair.full.distanceScale);
            if (!includeGeomBounds) {
                tm.valid = false;
            }
        }
    }

    if (includeGeomBounds) {
        const OverGrowthGeometryPairRaw* types = self->geometries.first;
        for (uint32_t t = 0; t < typeCount; ++t) {
            TypeCullMeta& tm = g_typeMeta[t];
            void* refGeom = types[t].full.geometry;
            if (refGeom) {
                // Finalizes lod0 bounds on main thread and returns exact lod0 bounding radius/box.
                tm.radius = reinterpret_cast<FnGetFloat>(vtblOf(refGeom)[0x44 / 4])(refGeom);
                const auto* lb = static_cast<const LocalBoundingBoxRaw*>(
                    reinterpret_cast<FnGetPtr>(vtblOf(refGeom)[0x40 / 4])(refGeom));
                if (lb) {
                    tm.bounds = *lb;
                    tm.valid = true;
                } else {
                    tm.valid = false;
                }
            } else {
                tm.valid = false;
            }
        }
    }
}

// Exact read-only diff against cell->lowLodInsts to avoid retail updateCellLowLod's
// per-instance virtual call + x87 fdivp when membership and flags are unchanged.
bool cellLowLodMatchesExact(const OverGrowthCellRaw* cell,
                            const OverGrowthPatchRaw* patch,
                            const Vec3& camPos,
                            const std::vector<TypeCullMeta>& typeMeta) {
    const OverGrowthInstanceRaw* instBeg = patch->instances.first;
    const OverGrowthInstanceRaw* instEnd = patch->instances.last;
    const size_t patchInstCount = instBeg ? static_cast<size_t>(instEnd - instBeg) : 0;

    OverGrowthInstanceRaw* const* lowBeg = cell->lowLodInsts.first;
    const size_t lowSize = cell->lowLodInsts.size();
    const uint32_t typeCount = static_cast<uint32_t>(typeMeta.size());

    size_t idx = 0;
    for (size_t i = 0; i < patchInstCount; ++i) {
        const OverGrowthInstanceRaw* inst = &instBeg[i];
        const uint32_t gIdx = static_cast<uint32_t>(inst->geometryIndex);
        if (gIdx >= typeCount) return false;
        const TypeCullMeta& tm = typeMeta[gIdx];
        const float drawRad = tm.cullRadiusScale * inst->cullRadius + tm.extraDist;
        const float drawRadSq = drawRad * drawRad;
        const float dx = camPos.x - inst->transform.m[12];
        const float dy = camPos.y - inst->transform.m[13];
        const float dz = camPos.z - inst->transform.m[14];
        const float distSq = dx * dx + dy * dy + dz * dz;
        // Matches retail: distSq / (drawRad * drawRad) <= 1.0f
        // (drawRad == 0 or underflow to 0 -> Inf/NaN -> false; negative drawRad squares positive).
        const bool inClose = (drawRadSq > 0.0f) && (distSq <= drawRadSq);

        if (idx < lowSize) {
            if (inClose) {
                if (lowBeg[idx] == inst) return false;
            } else {
                if (lowBeg[idx] != inst) return false;
                ++idx;
            }
        } else {
            if (!inClose) return false;
        }
    }

    if (idx != lowSize) return false;
    const uint8_t expHasClose = (patchInstCount != lowSize) ? 1u : 0u;
    const uint8_t expEmpty = (lowSize == 0 || patchInstCount == 0) ? 1u : 0u;
    if (cell->hasCloseOverride != expHasClose) return false;
    if (cell->empty != expEmpty) return false;
    return true;
}

void lowLodEvalWorkerSlice(uint32_t begin, uint32_t end, uint32_t /*workerIdx*/, void* rawCtx) {
    auto* ctx = static_cast<LowLodCtx*>(rawCtx);
    LowLodJob* jobs = ctx->jobs;
    const Vec3 camPos = ctx->camPos;
    const std::vector<TypeCullMeta>& typeMeta = *ctx->typeMeta;
    for (uint32_t i = begin; i < end; ++i) {
        LowLodJob& job = jobs[i];
        job.needsRebuild = job.patchChanged
            ? 1u
            : (cellLowLodMatchesExact(job.cell, job.patch, camPos, typeMeta) ? 0u : 1u);
    }
}

// Fast replacement for retail OverGrowth::update (0x1015F5E0) + OverGrowth::updateCells (0x100C9C30)
// when self->updateBeforeRender != 0. Eliminates per-frame vector heap allocations, redundant
// objectTemplate->vptr[+0x70]() + fdivp calls, and unnecessary isBoundsOccluded calls when
// there are no active occluders.
void updateOverGrowthFast(OverGrowthRaw* self, void* view, bool& outTypeMetaHoisted) {
    outTypeMetaHoisted = false;

    if (!self->enabled) return;
    if (!self->initialized || self->forceRebuild || self->gridSize <= 0 ||
        self->cellSize <= 0.0f || self->viewDistance <= 0.0f ||
        !self->cells || !self->patches || !self->terrain || !view) {
        g_ogUpdate(self, view);
        g_ogCellCache.valid = false;
        return;
    }

    using FnGetPtr            = const void* (__attribute__((thiscall)) *)(void*);
    using FnGetFloat          = float (__attribute__((thiscall)) *)(void*);
    using FnGetHeight         = float (__attribute__((thiscall)) *)(void*, float, float);
    using FnIsBoundsOccluded  = uint8_t (__attribute__((thiscall)) *)(void*, const LocalBoundingBoxRaw*);
    using FnUpdateCellLowLod  = void (__attribute__((thiscall)) *)(OverGrowthRaw*, OverGrowthCellRaw*, VC71Vector<OverGrowthInstanceRaw>*, uint8_t);
    using FnOgCellRender      = void (__attribute__((thiscall)) *)(OverGrowthCellRaw*, void*, const Vec3*, float);

    // Step A: BaseUpdateCells (no-scroll fast path; falls back to retail on scroll/unbuilt cell)
    const int64_t tA0 = g_logEnabled ? qpcNow() : 0;
    updateCellsNoScrollFast(self, view);
    const int64_t tBase = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksOgBase += (tBase - tA0);

    if (!self->enabled || !self->patches || !self->cells || !self->terrain || self->gridSize <= 0) {
        return;
    }

    // Step B: closeDistance + hoisted per-geometry-type cullRadiusScale/extraDist
    const float viewDistScaleMul = reinterpret_cast<FnGetFloat>(vtblOf(view)[0x28 / 4])(view);
    self->closeDistance = ((viewDistScaleMul * self->distScaleMul) * self->closeDistPercentage) * self->viewDistance;
    populateTypeCullMeta(self, /*scaleAndDistReady=*/false, /*includeGeomBounds=*/false);
    outTypeMetaHoisted = true;

    // Step C: lowLodDiff — only call retail updateCellLowLod when lastPatch or membership/flags differ
    const int32_t gridSize = self->gridSize;
    const int32_t patchesX = self->patchCountX;
    const int32_t patchesZ = self->patchCountZ;
    const int32_t halfX = patchesX / 2;
    const int32_t halfZ = patchesZ / 2;
    const float reach = (self->closeDistFade + 1.0f) * self->closeDistance;
    const Vec3 camPos = self->cameraPosition;
    OverGrowthCellRaw** cells = self->cells;
    uint64_t lowLodReb = 0;

    g_lowLodJobs.clear();
    size_t totalInsts = 0;

    for (int32_t row = 0; row < gridSize; ++row) {
        const int32_t rowBase = row * gridSize;
        for (int32_t col = 0; col < gridSize; ++col) {
            OverGrowthCellRaw* cell = cells[col + rowBase];
            if (!cell) continue;
            const int32_t x = halfX + cell->cellX;
            const int32_t z = halfZ + cell->cellZ;
            if (x < 0 || z < 0 || x >= patchesX || z >= patchesZ) continue;

            OverGrowthPatchRaw* patch = self->patches + (x + z * patchesX);
            if (!boxIntersectsSphere(patch->bounds, camPos, reach) && !cell->hasCloseOverride) continue;

            const uint8_t patchChanged = (cell->lastPatch != patch) ? 1u : 0u;
            if (!patchChanged) {
                totalInsts += patch->instances.size();
            }
            g_lowLodJobs.push_back(LowLodJob{cell, patch, patchChanged, 0u});
        }
    }

    const uint32_t jobCount = static_cast<uint32_t>(g_lowLodJobs.size());
    if (g_mtOverGrowth && g_pool && g_pool->workerCount() > 0 && totalInsts >= 1024u && g_lowLodJobs.size() >= 4u) {
        LowLodCtx lodCtx{g_lowLodJobs.data(), camPos, &g_typeMeta};
        const uint32_t numSlots = g_pool->workerCount() + 1u;
        const uint32_t grain = std::max<uint32_t>(1u, jobCount / (numSlots * 2u));
        g_pool->parallelFor(jobCount, grain, &lowLodEvalWorkerSlice, &lodCtx);
    } else {
        for (LowLodJob& job : g_lowLodJobs) {
            job.needsRebuild = job.patchChanged
                ? 1u
                : (cellLowLodMatchesExact(job.cell, job.patch, camPos, g_typeMeta) ? 0u : 1u);
        }
    }
    const int64_t tDiff = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksOgLodDiff += (tDiff - tBase);

    // Collect dirty cells and rebuild via cached zero-alloc SSE2 packer (parallel when >= 2 cells).
    uint32_t dirtyCount = 0;
    for (LowLodJob& job : g_lowLodJobs) {
        if (!job.needsRebuild) continue;
        if (dirtyCount >= g_fastRebJobs.size()) {
            g_fastRebJobs.emplace_back();
        }
        OgFastRebuildJob& rj = g_fastRebJobs[dirtyCount++];
        rj.job = &job;
        rj.useRetail = 0u;
        rj.overflowed = 0u;
        rj.newInsts.clear();
    }

    if (dirtyCount > 0u) {
        const uint32_t typeCount = static_cast<uint32_t>(self->geometries.size());
        g_fastPackIndices.clear();
        for (uint32_t di = 0; di < dirtyCount; ++di) {
            OgFastRebuildJob& rj = g_fastRebJobs[di];
            OverGrowthCellRaw* cell = rj.job->cell;
            OverGrowthPatchRaw* patch = rj.job->patch;
            OverGrowthInstanceRaw* instBeg = patch->instances.first;
            const size_t patchInstCount = instBeg ? static_cast<size_t>(patch->instances.last - instBeg) : 0u;
            const size_t cellCap = cell->lowLodInsts.first
                ? static_cast<size_t>(cell->lowLodInsts.end - cell->lowLodInsts.first)
                : 0u;
            if (!cell->batches[0] || !cell->batches[1]) {
                rj.useRetail = 1u;
                ++g_statFbBatchNull;
                continue;
            }
            if (rj.newInsts.capacity() < patchInstCount) {
                rj.newInsts.reserve(patchInstCount);
            }
            for (size_t i = 0; i < patchInstCount; ++i) {
                OverGrowthInstanceRaw* inst = &instBeg[i];
                const uint32_t gIdx = static_cast<uint32_t>(inst->geometryIndex);
                if (gIdx >= typeCount) {
                    rj.useRetail = 1u;
                    ++g_statFbOther;
                    break;
                }
                const TypeCullMeta& tm = g_typeMeta[gIdx];
                const float drawRad = tm.cullRadiusScale * inst->cullRadius + tm.extraDist;
                const float drawRadSq = drawRad * drawRad;
                const float dx = camPos.x - inst->transform.m[12];
                const float dy = camPos.y - inst->transform.m[13];
                const float dz = camPos.z - inst->transform.m[14];
                const float distSq = dx * dx + dy * dy + dz * dz;
                const bool inClose = (drawRadSq > 0.0f) && (distSq <= drawRadSq);
                if (!inClose) {
                    rj.newInsts.push_back(inst);
                }
            }
            if (rj.useRetail) continue;
            if (rj.newInsts.size() > cellCap) {
                // Never reallocate VC7.1 vectors with MinGW's heap; let retail grow capacity.
                rj.useRetail = 1u;
                ++g_statFbCap;
                continue;
            }
            // Ensure cached atlas/submesh metadata on main thread before any parallel packing.
            for (const OverGrowthInstanceRaw* inst : rj.newInsts) {
                if (!ensureCachedLodGeom(self, inst->geometryIndex)) {
                    rj.useRetail = 1u;
                    ++g_statFbGeom;
                    break;
                }
            }
            if (rj.useRetail) continue;

            const float halfSz = cell->size * 0.5f;
            rj.origin = Vec3{cell->pos.x + halfSz, cell->pos.y, cell->pos.z + halfSz};
            if (!rj.newInsts.empty()) {
                g_fastPackIndices.push_back(di);
            }
        }

        const uint32_t packCount = static_cast<uint32_t>(g_fastPackIndices.size());
        if (packCount >= 2u && g_mtOverGrowth && g_pool && g_pool->active()) {
            OgPackCtx pCtx{g_fastRebJobs.data(), g_fastPackIndices.data(), g_cachedLodGeoms.data(), typeCount};
            g_pool->parallelFor(packCount, 1u, &ogPackCellWorkerSlice, &pCtx);
        } else {
            for (uint32_t pi = 0; pi < packCount; ++pi) {
                packFastRebuildJob(g_fastRebJobs[g_fastPackIndices[pi]], g_cachedLodGeoms.data(), typeCount);
            }
        }

        for (uint32_t di = 0; di < dirtyCount; ++di) {
            OgFastRebuildJob& rj = g_fastRebJobs[di];
            OverGrowthCellRaw* cell = rj.job->cell;
            OverGrowthPatchRaw* patch = rj.job->patch;
            bool okFast = false;
            if (!rj.useRetail && !rj.overflowed) {
                OverGrowthInstanceRaw* instBeg = patch->instances.first;
                const size_t patchInstCount = instBeg ? static_cast<size_t>(patch->instances.last - instBeg) : 0u;
                const size_t newCount = rj.newInsts.size();
                if (newCount == 0u) {
                    rj.verts[0].clear();
                    rj.verts[1].clear();
                    rj.idxs[0].clear();
                    rj.idxs[1].clear();
                }
                auto* batchA = static_cast<OverGrowthBatchRaw*>(cell->batches[0]);
                auto* batchB = static_cast<OverGrowthBatchRaw*>(cell->batches[1]);
                if (uploadBatchBuffers(batchA, rj.verts[0], rj.idxs[0]) &&
                    uploadBatchBuffers(batchB, rj.verts[1], rj.idxs[1])) {
                    if (newCount > 0u) {
                        std::memcpy(cell->lowLodInsts.first, rj.newInsts.data(),
                                    newCount * sizeof(OverGrowthInstanceRaw*));
                    }
                    if (cell->lowLodInsts.first) {
                        cell->lowLodInsts.last = cell->lowLodInsts.first + newCount;
                    }
                    cell->hasCloseOverride = (patchInstCount != newCount) ? 1u : 0u;
                    cell->empty = (newCount == 0u || patchInstCount == 0u) ? 1u : 0u;
                    cell->bounds = patch->bounds;
                    cell->lastPatch = patch;
                    okFast = true;
                    ++g_statLowLodFastReb;
                } else {
                    ++g_statFbUpload;
                }
            } else if (rj.overflowed) {
                ++g_statFbOverflow;
            }
            if (!okFast) {
                reinterpret_cast<FnUpdateCellLowLod>(vtblOf(self)[0x3C / 4])(
                    self, cell, &patch->instances, rj.job->patchChanged);
                cell->lastPatch = patch;
                ++g_statLowLodFbReb;
            }
            ++lowLodReb;
        }
    }
    g_statLowLodRebuilds += lowLodReb;
    const int64_t tLod = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) {
        const int64_t rebDt = tLod - tDiff;
        g_ticksOgLodReb += rebDt;
        if (rebDt > g_maxTicksOgLodReb) g_maxTicksOgLodReb = rebDt;
        g_ticksOgLod += (tLod - tBase);
    }

    // Step D: cellCull — persistent vector, hoisted flags/frustum/farPlane, skip occlusion when no occluders
    const Vec3 cullCam = camPos;
    const float terrainH = reinterpret_cast<FnGetHeight>(vtblOf(self->terrain)[0x6C / 4])(
        self->terrain, cullCam.x, cullCam.z);
    const float fadeMin = (self->heightFadeDivisor != 0.0f)
        ? clampFloat(std::fabs(cullCam.y - terrainH) / self->heightFadeDivisor,
                     self->minHeightFade, 1.0f)
        : 1.0f;

    const bool checkDist = g_ogDistanceCullPtr && (*g_ogDistanceCullPtr != 0);
    const bool checkFrustCfg = g_ogFrustumCullPtr && (*g_ogFrustumCullPtr != 0);
    const float farPlane = checkDist ? reinterpret_cast<FnGetFloat>(vtblOf(view)[0x3C / 4])(view) : 0.0f;
    const float farPlaneSq = farPlane * farPlane;
    const FrustumRaw* frustum = checkFrustCfg
        ? static_cast<const FrustumRaw*>(reinterpret_cast<FnGetPtr>(vtblOf(view)[0x74 / 4])(view))
        : nullptr;
    const bool checkFrust = (frustum != nullptr);
    void* objDrawer = (objectDrawerHasOccluders() && g_objectDrawerPtr) ? *g_objectDrawerPtr : nullptr;
    const bool hasNearFade = (self->nearFadeDistance != 0.0f);
    const float invNearFade = hasNearFade ? (1.0f / self->nearFadeDistance) : 0.0f;

    g_visCells.clear();
    for (int32_t row = 0; row < gridSize; ++row) {
        const int32_t rowBase = row * gridSize;
        for (int32_t col = 0; col < gridSize; ++col) {
            OverGrowthCellRaw* cell = cells[col + rowBase];
            if (!cell || !cell->visible || cell->empty) continue;

            if (checkDist) {
                const float px = cell->pos.x;
                const float py = cell->pos.y;
                const float pz = cell->pos.z;
                const float sz = cell->size;
                const float dy = py - cullCam.y;
                const float dy2 = dy * dy;
                const float dx0 = px - cullCam.x;
                const float dx1 = (px + sz) - cullCam.x;
                const float dz0 = pz - cullCam.z;
                const float dz1 = (pz + sz) - cullCam.z;
                const float d0 = dx0 * dx0 + dy2 + dz0 * dz0;
                const float d1 = dx1 * dx1 + dy2 + dz0 * dz0;
                const float d2 = dx1 * dx1 + dy2 + dz1 * dz1;
                const float d3 = dx0 * dx0 + dy2 + dz1 * dz1;
                float minD2 = (d0 < d1) ? d0 : d1;
                if (d2 < minD2) minD2 = d2;
                if (d3 < minD2) minD2 = d3;
                if (farPlane >= 0.0f ? (minD2 > farPlaneSq) : (std::sqrt(minD2) > farPlane)) {
                    continue;
                }
            }

            if (checkFrust && !boxIntersectsFrustumAll6(cell->bounds, *frustum)) {
                continue;
            }

            if (objDrawer) {
                if (reinterpret_cast<FnIsBoundsOccluded>(vtblOf(objDrawer)[0x3C / 4])(
                        objDrawer, &cell->bounds) != 0) {
                    continue;
                }
            }

            g_visCells.push_back(cell);
        }
    }
    const int64_t tCull = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksOgCull += (tCull - tLod);

    // Step E: sort visible cells front-to-back and render
    if (g_visCells.size() > 1) {
        std::sort(g_visCells.begin(), g_visCells.end(),
                  [](const OverGrowthCellRaw* a, const OverGrowthCellRaw* b) {
                      return a->distToCam < b->distToCam;
                  });
    }
    for (OverGrowthCellRaw* cell : g_visCells) {
        const float origFade = cell->fade;
        const float renderFade = hasNearFade
            ? (origFade * clampFloat(cell->distToCam * invNearFade, fadeMin, 1.0f))
            : origFade;
        cell->fade = renderFade;
        reinterpret_cast<FnOgCellRender>(vtblOf(cell)[0x10 / 4])(cell, view, &cell->pos, renderFade);
        cell->fade = origFade;
    }
    if (g_logEnabled) g_ticksOgRnd += (qpcNow() - tCull);
}

struct alignas(16) OgCullCtx {
    OgFrustumSSE frustumSse;
    const PatchSlice* slices;
    uint32_t sliceCount;
    const TypeCullMeta* typeMeta;
    uint32_t typeCount;
    Vec3 camPos;
    FrustumRaw frustum;
    bool drawObjInsts;
    bool hasOccluders;
    bool instantCloseSwitch;
    bool useLodTimer;
    float invCloseDistFade;
    float lodRateDt;
};

void ogCullWorkerSlice(uint32_t begin, uint32_t end, uint32_t workerIdx, void* rawCtx) {
    auto* ctx = static_cast<const OgCullCtx*>(rawCtx);
    const uint32_t wIdx = (workerIdx < kMaxWorkers) ? workerIdx : 0u;
    auto& out = g_workerVis[wIdx].v;

    const PatchSlice* slices = ctx->slices;
    const uint32_t sliceCount = ctx->sliceCount;
    const TypeCullMeta* metas = ctx->typeMeta;
    const uint32_t typeCount = ctx->typeCount;
    const Vec3 camPos = ctx->camPos;
    const FrustumRaw& frustum = ctx->frustum;
    const OgFrustumSSE& frustumSse = ctx->frustumSse;
    const bool drawObjInsts = ctx->drawObjInsts;
    const bool hasOccluders = ctx->hasOccluders;
    const bool instantCloseSwitch = ctx->instantCloseSwitch;
    const bool useLodTimer = ctx->useLodTimer;
    const float invCloseDistFade = ctx->invCloseDistFade;
    const float lodRateDt = ctx->lodRateDt;

    // Binary search first slice containing 'begin'
    uint32_t s = 0;
    uint32_t lo = 0, hi = sliceCount;
    while (lo < hi) {
        const uint32_t mid = (lo + hi) >> 1;
        if (slices[mid].prefixStart + slices[mid].count <= begin) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    s = lo;

    uint32_t idx = begin;
    while (idx < end && s < sliceCount) {
        const PatchSlice& sl = slices[s];
        uint32_t localStart = idx - sl.prefixStart;
        uint32_t localEnd = std::min<uint32_t>(sl.count, end - sl.prefixStart);
        OverGrowthInstanceRaw* arr = sl.first;

        for (uint32_t i = localStart; i < localEnd; ++i) {
            if (i + 4 < localEnd) {
                _mm_prefetch(reinterpret_cast<const char*>(&arr[i + 4]), _MM_HINT_T0);
            }
            OverGrowthInstanceRaw* inst = &arr[i];
            if (!drawObjInsts && inst->generated) continue;

            const uint32_t gIdx = static_cast<uint32_t>(inst->geometryIndex);
            if (gIdx >= typeCount) continue;
            const TypeCullMeta& tm = metas[gIdx];

            const float drawRadius = tm.cullRadiusScale * inst->cullRadius + tm.extraDist;
            const float drawRadSq = drawRadius * drawRadius;
            const float dx = camPos.x - inst->transform.m[12];
            const float dy = camPos.y - inst->transform.m[13];
            const float dz = camPos.z - inst->transform.m[14];
            const float distSq = dz * dz + dx * dx + dy * dy;
            // Reject distance BEFORE expensive fdiv / frustum tests (~80% rejected immediately)
            if (!(distSq < drawRadSq)) continue;

            if (tm.valid) {
                const Vec3 pos{inst->transform.m[12], inst->transform.m[13], inst->transform.m[14]};
                bool fullyInside = false;
                if (!frustumContainsSphereSSE(frustumSse, pos, tm.radius, fullyInside)) continue;
                if (!fullyInside) {
                    if (!boxIntersectsFrustumMask5(tm.bounds, frustum, inst->transform)) continue;
                }
                if (hasOccluders) {
                    const float bmin[3] = {tm.bounds.minPt.x, tm.bounds.minPt.y, tm.bounds.minPt.z};
                    const float bmax[3] = {tm.bounds.maxPt.x, tm.bounds.maxPt.y, tm.bounds.maxPt.z};
                    if (objectDrawerIsSphereBoxOccluded(inst->transform.m, bmin, bmax, tm.radius)) continue;
                }
            }

            // Compute fade + lodFadeState in parallel (each instance is unique across patches)
            const float ratio = distSq / drawRadSq;
            float fade = instantCloseSwitch
                ? ((tm.sqrtDistScale > 0.0f && ratio < 1.0f) ? 1.0f : 0.0f)
                : clampFloat(((1.0f - std::sqrt(ratio)) * invCloseDistFade) * tm.sqrtDistScale,
                             0.0f, 1.0f);
            if (useLodTimer) {
                if (fade < 1.0f) {
                    float& state = inst->lodFadeState;
                    if (fade > 0.5f) {
                        state = maxFloat(0.0f, minFloat(state - lodRateDt, 2.0f - (fade + fade)));
                    } else {
                        state = minFloat(1.0f, maxFloat(lodRateDt + state, 1.0f - (fade + fade)));
                    }
                } else {
                    inst->lodFadeState = 0.0f;
                }
                fade = 1.0f - inst->lodFadeState;
            }

            out.push_back(VisibleInst{inst, fade});
        }

        idx = sl.prefixStart + localEnd;
        ++s;
    }
}

// ---------------------------------------------------------------------------
// Hooked OverGrowth::render
// ---------------------------------------------------------------------------

void __attribute__((thiscall)) hookOverGrowthRender(OverGrowthRaw* self, void* view, float time) {
    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    if (!self || self->pathLen == 0) return;

    ++g_statCalls;

    // 1. Run cell streaming / distant batched streams
    bool typeMetaHoisted = false;
    if (self->updateBeforeRender) {
        updateOverGrowthFast(self, view, typeMetaHoisted);
    } else {
        const int64_t tBase0 = g_logEnabled ? qpcNow() : 0;
        updateCellsNoScrollFast(self, view);
        if (g_logEnabled) g_ticksOgBase += (qpcNow() - tBase0);
    }
    const int64_t tUpd = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksUpdateCells += (tUpd - t0);

    if (!self->enabled || !self->patches || !self->drawNear || self->gridSize <= 0) {
        if (g_logEnabled) g_ticksTotal += (tUpd - t0);
        return;
    }

    g_ogResetPools(self);

    using FnGetPtr   = const void* (__attribute__((thiscall)) *)(void*);

    const FrustumRaw* frustum = static_cast<const FrustumRaw*>(
        reinterpret_cast<FnGetPtr>(vtblOf(view)[0x74 / 4])(view));
    if (!frustum) {
        if (g_logEnabled) g_ticksTotal += (qpcNow() - t0);
        return;
    }

    // 2. Collect in-range patches
    const int gridSize = self->gridSize;
    const int patchesX = self->patchCountX;
    const int patchesZ = self->patchCountZ;
    const int halfX = patchesX / 2;
    const int halfZ = patchesZ / 2;
    const float reach = (self->closeDistFade + 1.0f) * self->closeDistance;
    const Vec3 camPos = self->cameraPosition;

    g_patchSlices.clear();
    const size_t totalPatches = static_cast<size_t>(patchesX) * static_cast<size_t>(patchesZ);
    if (g_patchStamp.size() < totalPatches) {
        g_patchStamp.assign(totalPatches, 0u);
        g_patchStampGen = 0u;
    }
    if (++g_patchStampGen == 0u) {
        std::fill(g_patchStamp.begin(), g_patchStamp.end(), 0u);
        g_patchStampGen = 1u;
    }
    const uint32_t stampGen = g_patchStampGen;
    uint32_t totalInsts = 0;

    if (self->cells) {
        for (int row = 0; row < gridSize; ++row) {
            for (int col = 0; col < gridSize; ++col) {
                const OverGrowthCellRaw* cell = self->cells[col + row * gridSize];
                if (!cell) continue;
                const int x = halfX + cell->cellX;
                const int z = halfZ + cell->cellZ;
                if (x < 0 || z < 0 || x >= patchesX || z >= patchesZ) continue;

                const size_t pIdx = static_cast<size_t>(x + z * patchesX);
                if (g_patchStamp[pIdx] == stampGen) continue;
                OverGrowthPatchRaw* patch = self->patches + pIdx;
                if (!boxIntersectsSphere(patch->bounds, camPos, reach)) continue;

                const uint32_t cnt = static_cast<uint32_t>(patch->instances.size());
                if (cnt == 0) continue;
                g_patchStamp[pIdx] = stampGen;
                g_patchSlices.push_back(PatchSlice{patch->instances.first, cnt, totalInsts});
                totalInsts += cnt;
            }
        }
    }

    g_statPatchesVisited += g_patchSlices.size();
    g_statInstsTested += totalInsts;

    if (totalInsts == 0) {
        if (g_logEnabled) g_ticksTotal += (qpcNow() - t0);
        return;
    }

    // 3. Precompute per-geometry-type cull metadata ONCE per frame (~5-30 types);
    //    reuses cullRadiusScale/extraDist hoisted during updateOverGrowthFast when available.
    const uint32_t typeCount = static_cast<uint32_t>(self->geometries.size());
    populateTypeCullMeta(self, /*scaleAndDistReady=*/typeMetaHoisted, /*includeGeomBounds=*/true);
    OverGrowthGeometryPairRaw* types = self->geometries.first;

    // 4. Parallel distance + SSE frustum + occluder culling + fade math BEFORE acquireGeometry()!
    const bool instantCloseSwitch = (self->closeDistFade == 0.0f);
    const float invCloseDistFade = instantCloseSwitch ? 0.0f : (1.0f / self->closeDistFade);
    const float lodTimer = self->lodTimer;
    const bool useLodTimer = (lodTimer > 0.0f);
    const float lodRateDt = useLodTimer ? ((1.0f / lodTimer) * time) : 0.0f;

    const uint32_t numSlots = std::min<uint32_t>(kMaxWorkers, (g_pool ? g_pool->workerCount() : 0) + 1u);
    for (uint32_t w = 0; w < numSlots; ++w) {
        g_workerVis[w].v.clear();
    }

    OgCullCtx cullCtx{};
    cullCtx.frustumSse = buildOgFrustumSSE(*frustum);
    cullCtx.slices = g_patchSlices.data();
    cullCtx.sliceCount = static_cast<uint32_t>(g_patchSlices.size());
    cullCtx.typeMeta = g_typeMeta.data();
    cullCtx.typeCount = typeCount;
    cullCtx.camPos = camPos;
    cullCtx.frustum = *frustum;
    cullCtx.drawObjInsts = g_drawObjInstsPtr ? (*g_drawObjInstsPtr != 0) : true;
    cullCtx.hasOccluders = objectDrawerHasOccluders();
    cullCtx.instantCloseSwitch = instantCloseSwitch;
    cullCtx.useLodTimer = useLodTimer;
    cullCtx.invCloseDistFade = invCloseDistFade;
    cullCtx.lodRateDt = lodRateDt;

    if (g_mtOverGrowth && g_pool && g_pool->active() && totalInsts >= 2048) {
        const uint32_t grain = std::max<uint32_t>(64u, totalInsts / (numSlots * 4u));
        g_pool->parallelFor(totalInsts, grain, &ogCullWorkerSlice, &cullCtx);
    } else {
        ogCullWorkerSlice(0, totalInsts, 0, &cullCtx);
    }

    const int64_t tCull = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksCull += (tCull - tUpd);

    // 5. Hoist per-frame shadow & alpha-to-coverage flags ONCE
    void* lightMgr = g_lightManagerPtr ? *g_lightManagerPtr : nullptr;
    bool hasShadowRecords = false;
    if (lightMgr) {
        // LightManager::shadowRecords VC7.1 std::vector at +0x79C (_First=+0x7A0, _Last=+0x7A4)
        auto* lm = static_cast<const uint8_t*>(lightMgr);
        const void* first = *reinterpret_cast<void* const*>(lm + 0x7A0);
        const void* last  = *reinterpret_cast<void* const*>(lm + 0x7A4);
        hasShadowRecords = (first != last);
    }

    bool doubleAlphaA2C = false;
    void* rendererBase = g_rendererBasePtr ? *g_rendererBasePtr : nullptr;
    if (rendererBase && g_isMultisample) {
        if (g_isMultisample(rendererBase) != 0 &&
            static_cast<const uint8_t*>(rendererBase)[0x516] != 0) {
            doubleAlphaA2C = true;
        }
    }

    // 6. Main-thread pool acquisition, shadow attachment, and StaticMesh batching
    g_queuedGeoms.clear();
    uint64_t visCount = 0;

    for (uint32_t w = 0; w < numSlots; ++w) {
        const auto& vec = g_workerVis[w].v;
        visCount += vec.size();
        for (const VisibleInst& vi : vec) {
            OverGrowthInstanceRaw* inst = vi.inst;
            OverGrowthGeometryPairRaw* pair = types + inst->geometryIndex;
            const float fade = vi.fade;

            void* fullGeom = nullptr;
            if (fade > 0.0f) {
                fullGeom = g_ogAcquireGeom(&pair->full, inst);
                if (fullGeom && hasShadowRecords) {
                    g_attachShadowRecv(lightMgr, fullGeom);
                    ++g_statShadowCalls;
                } else {
                    ++g_statShadowSkips;
                }
            } else {
                ++g_statShadowSkips;
            }

            if (pair->lod.geometry && fade < 1.0f) {
                float alpha = clampFloat((1.0f - fade) + (1.0f - fade), 0.0f, 1.0f);
                if (doubleAlphaA2C) alpha += alpha;
                void* lodGeom = g_ogAcquireGeom(&pair->lod, inst);
                if (lodGeom) {
                    g_ogSetDistFade(lodGeom, alpha);
                    *reinterpret_cast<float*>(static_cast<uint8_t*>(lodGeom) + 0x25C) = inst->shadow;
                    g_queuedGeoms.push_back(lodGeom);
                }
            }

            if (fade > 0.0f && fullGeom) {
                float alpha = clampFloat(fade + fade, 0.0f, 1.0f);
                if (doubleAlphaA2C) alpha += alpha;
                g_ogSetDistFade(fullGeom, alpha);
                *reinterpret_cast<float*>(static_cast<uint8_t*>(fullGeom) + 0x25C) = inst->shadow;
                g_queuedGeoms.push_back(fullGeom);
            }
        }
    }

    g_statInstsVisible += visCount;
    g_statGeomsQueued += g_queuedGeoms.size();

    const int64_t tAcq = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksAcquire += (tAcq - tCull);

    // 7. Submit all visible OverGrowth StaticMesh instances through parallel StaticMesh enqueue!
    if (!g_queuedGeoms.empty()) {
        if (enqueueStaticMeshBatch(g_queuedGeoms.data(), static_cast<uint32_t>(g_queuedGeoms.size()), view)) {
            ++g_statParallelBatches;
        } else {
            for (void* geom : g_queuedGeoms) {
                reinterpret_cast<FnGeomDraw>(vtblOf(geom)[0x18 / 4])(geom, view, nullptr, 1);
            }
        }
    }

    if (g_logEnabled) {
        const int64_t tEnd = qpcNow();
        g_ticksEnqueue += (tEnd - tAcq);
        g_ticksTotal += (tEnd - t0);
    }
}

bool patchVtableSlotRva(uint8_t* base, uintptr_t vtableRva, int slotIdx, uintptr_t expectedFnRva,
                        void* replacement, void** outOrig, const char* label, LogFn logFn) {
    return patchVtableSlot(reinterpret_cast<void**>(base + vtableRva),
                           static_cast<size_t>(slotIdx),
                           reinterpret_cast<uintptr_t>(base + expectedFnRva),
                           replacement, outOrig, logFn, label);
}

} // namespace

bool installOverGrowthHooks(HMODULE rendMod, const Config& cfg, ThreadPool* pool, LogFn logFn) {
    if (!rendMod || !cfg.mtOverGrowth) return false;

    g_logEnabled = cfg.logEnabled;
    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_pool = pool;
    g_mtOverGrowth = cfg.mtOverGrowth;

    using namespace proffsets::renddx9;
    g_ogUpdate          = reinterpret_cast<FnOgUpdate>(g_rendBase + kFn_OverGrowth_Update);
    g_ogBaseUpdateCells = reinterpret_cast<FnOgUpdate>(g_rendBase + kFn_OverGrowth_BaseUpdateCells);
    g_ogResetPools      = reinterpret_cast<FnOgResetPools>(g_rendBase + kFn_OverGrowth_ResetPools);
    g_ogAcquireGeom     = reinterpret_cast<FnOgAcquireGeom>(g_rendBase + kFn_OverGrowth_AcquireGeometry);
    g_ogSetDistFade     = reinterpret_cast<FnOgSetDistFade>(g_rendBase + kFn_OverGrowth_SetDistanceFade);
    g_attachShadowRecv  = reinterpret_cast<FnAttachShadowRecv>(g_rendBase + kFn_LightMgr_AttachShadowReceiver);
    g_isMultisample     = reinterpret_cast<FnIsMultisample>(g_rendBase + kFn_RendBase_IsMultisampleActive);
    // Verified RendDX9.dll RVAs for one-time low-LOD atlas lookup (0x10015910) & MSVCP71 string IAT
    g_atlasLookup       = reinterpret_cast<FnAtlasLookup>(g_rendBase + 0x015910);
    g_iatStrCtorCstr    = reinterpret_cast<FnStrCtorCstr*>(g_rendBase + 0x1DB19C);
    g_iatStrDtor        = reinterpret_cast<FnStrDtor*>(g_rendBase + 0x1DB190);

    g_rendererBasePtr   = reinterpret_cast<void**>(g_rendBase + kGlobal_RendererBase);
    g_lightManagerPtr   = reinterpret_cast<void**>(g_rendBase + kGlobal_LightManager);
    g_objectDrawerPtr   = reinterpret_cast<void**>(g_rendBase + kGlobal_ObjectDrawer);
    g_drawObjInstsPtr   = g_rendBase + kGlobal_OverGrowthDrawObjectInsts;
    g_ogFrustumCullPtr  = g_rendBase + kGlobal_OgFrustumCull;
    g_ogDistanceCullPtr = g_rendBase + kGlobal_OgDistanceCull;

    g_typeMeta.reserve(64);
    g_patchSlices.reserve(128);
    g_lowLodJobs.reserve(256);
    g_visCells.reserve(256);
    g_queuedGeoms.reserve(4096);
    for (uint32_t w = 0; w < kMaxWorkers; ++w) {
        g_workerVis[w].v.reserve(1024);
    }

    bool ok = patchVtableSlotRva(g_rendBase, kVtable_OverGrowth, kSlot_OverGrowth_Render,
                                 kFn_OverGrowth_Render, reinterpret_cast<void*>(&hookOverGrowthRender),
                                 nullptr, "OverGrowth::render", logFn);
    if (ok) {
        logFn("OverGrowth Phase 2D hook installed (mt=%d workers=%u)",
              g_mtOverGrowth ? 1 : 0, g_pool ? g_pool->workerCount() : 0u);
    }
    return ok;
}

void resetOverGrowthCaches() {
    g_ogCellCache.valid = false;
    g_cachedLodGeoms.clear();
}

void logOverGrowthStats(LogFn logFn) {
    if (!logFn || g_statCalls == 0) return;
    const double toMs = 1000.0 / static_cast<double>(qpcFreq());
    const double invCalls = 1.0 / static_cast<double>(g_statCalls);
    logFn("OverGrowth QPC/f: calls=%llu total=%.3fms (cells=%.3f (base=%.3f lod=%.3f[diff=%.3f reb=%.3f maxReb=%.2fms] cull=%.3f rnd=%.3f reb=%llu[fast=%llu fb=%llu]) cull=%.3f acq=%.3f enq=%.3f) | "
          "patches=%.1f tested=%.1f vis=%.1f geoms=%.1f shadow(skip=%llu call=%llu) parBatches=%llu",
          static_cast<unsigned long long>(g_statCalls),
          g_ticksTotal * toMs * invCalls,
          g_ticksUpdateCells * toMs * invCalls,
          g_ticksOgBase * toMs * invCalls,
          g_ticksOgLod * toMs * invCalls,
          g_ticksOgLodDiff * toMs * invCalls,
          g_ticksOgLodReb * toMs * invCalls,
          g_maxTicksOgLodReb * toMs,
          g_ticksOgCull * toMs * invCalls,
          g_ticksOgRnd * toMs * invCalls,
          static_cast<unsigned long long>(g_statLowLodRebuilds),
          static_cast<unsigned long long>(g_statLowLodFastReb),
          static_cast<unsigned long long>(g_statLowLodFbReb),
          g_ticksCull * toMs * invCalls,
          g_ticksAcquire * toMs * invCalls,
          g_ticksEnqueue * toMs * invCalls,
          g_statPatchesVisited * invCalls,
          g_statInstsTested * invCalls,
          g_statInstsVisible * invCalls,
          g_statGeomsQueued * invCalls,
          static_cast<unsigned long long>(g_statShadowSkips),
          static_cast<unsigned long long>(g_statShadowCalls),
          static_cast<unsigned long long>(g_statParallelBatches));
    if (g_statLowLodFbReb > 0) {
        logFn("OverGrowth fbReasons: cap=%llu batchNull=%llu geom=%llu(stage=%u) ovf=%llu upl=%llu oth=%llu",
              static_cast<unsigned long long>(g_statFbCap),
              static_cast<unsigned long long>(g_statFbBatchNull),
              static_cast<unsigned long long>(g_statFbGeom),
              g_geomFailStage,
              static_cast<unsigned long long>(g_statFbOverflow),
              static_cast<unsigned long long>(g_statFbUpload),
              static_cast<unsigned long long>(g_statFbOther));
    }
}

} // namespace propti
