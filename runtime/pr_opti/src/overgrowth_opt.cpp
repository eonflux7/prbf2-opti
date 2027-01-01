#include "overgrowth_opt.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <vector>

#include "enqueue_opt.h"
#include "object_drawer_opt.h"
#include "overgrowth_internal.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "timing.h"

namespace propti::og {

namespace {

// ---------------------------------------------------------------------------
// Globals & telemetry
// ---------------------------------------------------------------------------

uint8_t* g_rendBase = nullptr;
ThreadPool* g_pool = nullptr;
bool g_logEnabled = false;

FnOgUpdate         g_ogUpdate = nullptr;
FnOgUpdate         g_ogBaseUpdateCells = nullptr;
FnOgResetPools     g_ogResetPools = nullptr;
FnOgAcquireGeom    g_ogAcquireGeom = nullptr;
FnOgSetDistFade    g_ogSetDistFade = nullptr;
FnAttachShadowRecv g_attachShadowRecv = nullptr;
FnIsMultisample    g_isMultisample = nullptr;

// Verified retail RendDX9.dll RVAs used to hoist frame-invariant shifted shadow frustums
// matching LightManager::attachShadowReceiver (RendDX9+0x161800).
constexpr uintptr_t kFn_Frustum_Copy       = 0x0F5FC0;
constexpr uintptr_t kFn_Frustum_SetViewMat = 0x07B1C0;
using FnFrustumCopy       = void (__attribute__((thiscall)) *)(void* dst, const void* src);
using FnFrustumSetViewMat = void (__attribute__((thiscall)) *)(void* frustum, const Mat4* viewMat);
FnFrustumCopy       g_frustumCopy = nullptr;
FnFrustumSetViewMat g_frustumSetViewMat = nullptr;
void*               g_vtableStaticMesh = nullptr;

struct alignas(16) ShiftedShadowFrustum {
    FrustumSphereSSE sse;
    uint8_t* record;
};
constexpr uint32_t kMaxHoistedShadowFrustums = 64u;
alignas(16) FrustumSphereSSE g_globalShadowFrustumSse{};
alignas(16) ShiftedShadowFrustum g_recordShadowFrustums[kMaxHoistedShadowFrustums]{};
uint32_t g_recordShadowFrustumCount = 0u;

inline void buildShiftedShadowFrustumSSE(const uint8_t* srcFrustum, float bias, FrustumSphereSSE& outSse) {
    alignas(16) uint8_t copyBuf[0x200];
    g_frustumCopy(copyBuf, srcFrustum);
    Mat4 T;
    std::memcpy(&T, copyBuf + 0x174, sizeof(Mat4));
    const float nx = *reinterpret_cast<const float*>(copyBuf + 0x40);
    const float ny = *reinterpret_cast<const float*>(copyBuf + 0x44);
    const float nz = *reinterpret_cast<const float*>(copyBuf + 0x48);
    T.m[12] += nx * bias;
    T.m[13] += ny * bias;
    T.m[14] += nz * bias;
    *reinterpret_cast<float*>(copyBuf + 0x1E0) += bias;
    g_frustumSetViewMat(copyBuf, &T);
    outSse = buildFrustumSphereSSE(reinterpret_cast<const Plane3*>(copyBuf));
}

void** g_rendererBasePtr = nullptr;
void** g_lightManagerPtr = nullptr;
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
// No-scroll cache for BaseUpdateCells (when self->updateBeforeRender == 0)
// ---------------------------------------------------------------------------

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

struct CellCand {
    OverGrowthCellRaw* cell;
    float minD2;
};

OgCellCache g_ogCellCache{};
std::vector<float> g_cellMinD2;
bool g_cellMinD2Valid = false;

inline float computeCellMinD2(const OverGrowthCellRaw* cell, const Vec3& camPos) noexcept {
    const float px = cell->pos.x;
    const float py = cell->pos.y;
    const float pz = cell->pos.z;
    const float sz = cell->size;
    const float dy = py - camPos.y;
    const float dy2 = dy * dy;
    const float dx0 = px - camPos.x;
    const float dx1 = (px + sz) - camPos.x;
    const float dz0 = pz - camPos.z;
    const float dz1 = (pz + sz) - camPos.z;
    const float d0 = dx0 * dx0 + dy2 + dz0 * dz0;
    const float d1 = dx1 * dx1 + dy2 + dz0 * dz0;
    const float d2 = dx1 * dx1 + dy2 + dz1 * dz1;
    const float d3 = dx0 * dx0 + dy2 + dz1 * dz1;
    float minD2 = (d0 < d1) ? d0 : d1;
    if (d2 < minD2) minD2 = d2;
    if (d3 < minD2) minD2 = d3;
    return minD2;
}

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
        g_cellMinD2Valid = false;
        return;
    }

    using FnGetPtr = const void* (__attribute__((thiscall)) *)(void*);
    const float* invView = static_cast<const float*>(
        reinterpret_cast<FnGetPtr>(vtblOf(view)[0x64 / 4])(view));
    if (!invView) {
        g_ogBaseUpdateCells(self, view);
        g_ogCellCache.valid = false;
        g_cellMinD2Valid = false;
        return;
    }

    const Vec3 newCam{invView[12], invView[13], invView[14]};
    const float cellSize = self->cellSize;
    const float viewDist = self->viewDistance;
    const float viewDistFade = self->viewDistanceFade;
    const int32_t gridSize = self->gridSize;
    const float invCellSize = 1.0f / cellSize;
    if (!std::isfinite(newCam.x) || !std::isfinite(newCam.z) ||
        !std::isfinite(invCellSize) ||
        std::fabs(newCam.x * invCellSize) >= 1.0e6f ||
        std::fabs(newCam.z * invCellSize) >= 1.0e6f) {
        g_ogBaseUpdateCells(self, view);
        g_ogCellCache.valid = false;
        g_cellMinD2Valid = false;
        return;
    }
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
        g_cellMinD2Valid = false;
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
    const float viewDistSq = viewDist * viewDist;
    const bool hasFade = (viewDistFade != 0.0f);
    const float fadeStart = 1.0f - viewDistFade;
    const float fadeStartDist = viewDist * fadeStart;
    const float fadeStartDistSq = (fadeStartDist > 0.0f) ? (fadeStartDist * fadeStartDist) : 0.0f;
    const float invFade = hasFade ? (1.0f / viewDistFade) : 0.0f;
    OverGrowthCellRaw** cells = self->cells;

    const size_t cellCount = static_cast<size_t>(gridSize) * static_cast<size_t>(gridSize);
    if (g_cellMinD2.size() != cellCount) {
        g_cellMinD2.resize(cellCount);
    }

    int32_t wz = (wrapBase + camCellZ) % gridSize;
    if (wz < 0) wz += gridSize;
    int32_t wxStart = (wrapBase + camCellX) % gridSize;
    if (wxStart < 0) wxStart += gridSize;

    for (int32_t row = 0; row < gridSize; ++row) {
        const int32_t expZ = half - wz + camCellZ;
        if (++wz == gridSize) wz = 0;
        const int32_t rowBase = row * gridSize;
        int32_t wx = wxStart;
        for (int32_t col = 0; col < gridSize; ++col) {
            const int32_t idx = col + rowBase;
            OverGrowthCellRaw* cell = cells[idx];
            const int32_t expX = half - wx + camCellX;
            if (++wx == gridSize) wx = 0;
            if (!cell || !cell->built || cell->cellX != expX || cell->cellZ != expZ) {
                g_ogBaseUpdateCells(self, view);
                g_cellMinD2Valid = false;
                recordOgCellCache(self, gridSize, camCellX, camCellZ, cellSizeBits, viewDistBits,
                                  viewDistFadeBits, camXBits, camYBits, camZBits, forceAllVisible);
                return;
            }

            const float minD2 = computeCellMinD2(cell, newCam);
            g_cellMinD2[idx] = minD2;

            const bool inRange = (minD2 < viewDistSq);
            const bool visible = (inRange || forceAllVisible != 0);
            if (hasFade && visible && (fadeStartDist < 0.0f || minD2 > fadeStartDistSq)) {
                const float normDist = std::sqrt(minD2) * invViewDist;
                cell->fade = (normDist > fadeStart)
                    ? clampFloat((1.0f - normDist) * invFade, 0.0f, 1.0f)
                    : 1.0f;
            } else {
                cell->fade = 1.0f;
            }
            cell->visible = visible ? 1u : 0u;

            if (visible) {
                const float cdx = (cell->pos.x + halfCellSz) - newCam.x;
                const float cdy = cell->pos.y - newCam.y;
                const float cdz = (cell->pos.z + halfCellSz) - newCam.z;
                cell->distToCam = std::sqrt(cdx * cdx + cdy * cdy + cdz * cdz);
            }
        }
    }
    g_cellMinD2Valid = true;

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

struct VisibleInst {
    OverGrowthInstanceRaw* inst;
    float fade;
};

struct PatchSlice {
    OverGrowthInstanceRaw* first;
    uint32_t count;
    uint32_t prefixStart;
};

struct LowLodCellMargin {
    const OverGrowthCellRaw* cell = nullptr;
    const OverGrowthPatchRaw* patch = nullptr;
    Vec3 camPos{};
    float safeMarginSq = 0.0f;
    uint32_t closeDistBits = 0;
    uint32_t viewDistScaleBits = 0;
    uint32_t lowSize = 0;
    uint8_t hasClose = 0;
    uint8_t empty = 0;
    uint8_t valid = 0;
};

std::vector<TypeCullMeta> g_typeMeta;
std::vector<PatchSlice> g_patchSlices;
std::vector<uint32_t> g_patchStamp;
uint32_t g_patchStampGen = 0;
std::vector<uint32_t> g_geomStamp;
uint32_t g_geomStampGen = 0;
std::vector<LowLodJob> g_lowLodJobs;
std::vector<LowLodCellMargin> g_lowLodMargins;
std::vector<OgFastRebuildJob> g_fastRebJobs;
std::vector<uint32_t> g_fastRebOrder;
std::vector<uint32_t> g_fastPackIndices;
std::vector<CellCand> g_visCandCells;
std::vector<OverGrowthCellRaw*> g_visCells;
AlignedVec<VisibleInst> g_workerVis[kMaxWorkers];
std::vector<void*> g_queuedGeoms;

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

inline uint32_t beginPatchSliceCollection(int32_t patchesX, int32_t patchesZ) {
    g_patchSlices.clear();
    const size_t totalPatches = (patchesX > 0 && patchesZ > 0)
        ? static_cast<size_t>(patchesX) * static_cast<size_t>(patchesZ)
        : 0u;
    if (g_patchStamp.size() < totalPatches) {
        g_patchStamp.assign(totalPatches, 0u);
        g_patchStampGen = 0u;
    }
    if (++g_patchStampGen == 0u) {
        std::fill(g_patchStamp.begin(), g_patchStamp.end(), 0u);
        g_patchStampGen = 1u;
    }
    return g_patchStampGen;
}

inline void tryAppendPatchSlice(const OverGrowthPatchRaw* patch,
                                size_t pIdx,
                                uint32_t stampGen,
                                uint32_t& ioTotalInsts) {
    if (g_patchStamp[pIdx] == stampGen) return;
    const uint32_t cnt = static_cast<uint32_t>(patch->instances.size());
    if (cnt == 0u) return;
    g_patchStamp[pIdx] = stampGen;
    g_patchSlices.push_back(PatchSlice{patch->instances.first, cnt, ioTotalInsts});
    ioTotalInsts += cnt;
}

uint32_t collectInRangePatchSlices(OverGrowthRaw* self, const Vec3& camPos) {
    const int32_t gridSize = self->gridSize;
    const int32_t patchesX = self->patchCountX;
    const int32_t patchesZ = self->patchCountZ;
    const int32_t halfX = patchesX / 2;
    const int32_t halfZ = patchesZ / 2;
    const float reach = (self->closeDistFade + 1.0f) * self->closeDistance;

    const uint32_t stampGen = beginPatchSliceCollection(patchesX, patchesZ);
    uint32_t totalInsts = 0u;

    if (self->cells) {
        for (int32_t row = 0; row < gridSize; ++row) {
            const int32_t rowBase = row * gridSize;
            for (int32_t col = 0; col < gridSize; ++col) {
                const OverGrowthCellRaw* cell = self->cells[col + rowBase];
                if (!cell) continue;
                const int32_t x = halfX + cell->cellX;
                const int32_t z = halfZ + cell->cellZ;
                if (x < 0 || z < 0 || x >= patchesX || z >= patchesZ) continue;

                const size_t pIdx = static_cast<size_t>(x + z * patchesX);
                if (g_patchStamp[pIdx] == stampGen) continue;
                OverGrowthPatchRaw* patch = self->patches + pIdx;
                if (!boxIntersectsSphere(patch->bounds, camPos, reach)) continue;

                tryAppendPatchSlice(patch, pIdx, stampGen, totalInsts);
            }
        }
    }
    return totalInsts;
}

// Fast replacement for retail OverGrowth::update (0x1015F5E0) + OverGrowth::updateCells (0x100C9C30)
// when self->updateBeforeRender != 0. Eliminates per-frame vector heap allocations, redundant
// objectTemplate->vptr[+0x70]() + fdivp calls, and unnecessary occlusion calls when there are
// no active occluders.
void updateOverGrowthFast(OverGrowthRaw* self, void* view,
                          bool& outTypeMetaHoisted,
                          bool& outPatchSlicesReady,
                          uint32_t& outPatchTotalInsts) {
    outTypeMetaHoisted = false;
    outPatchSlicesReady = false;
    outPatchTotalInsts = 0u;

    if (!self->enabled) return;
    if (!self->initialized || self->forceRebuild || self->gridSize <= 0 ||
        self->cellSize <= 0.0f || self->viewDistance <= 0.0f ||
        !self->cells || !self->patches || !self->terrain || !view) {
        g_ogUpdate(self, view);
        g_ogCellCache.valid = false;
        g_cellMinD2Valid = false;
        g_lowLodMargins.clear();
        resetLowLodCaches();
        return;
    }

    using FnGetPtr           = const void* (__attribute__((thiscall)) *)(void*);
    using FnGetFloat         = float (__attribute__((thiscall)) *)(void*);
    using FnGetHeight        = float (__attribute__((thiscall)) *)(void*, float, float);
    using FnUpdateCellLowLod = void (__attribute__((thiscall)) *)(OverGrowthRaw*, OverGrowthCellRaw*, VC71Vector<OverGrowthInstanceRaw>*, uint8_t);
    using FnOgCellRender     = void (__attribute__((thiscall)) *)(OverGrowthCellRaw*, void*, const Vec3*, float);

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

    // Step C: fused grid sweep — evaluates lowLodDiff jobs, caches visible cell candidates
    // (reusing g_cellMinD2 from Step A when valid), and collects in-range patch slices for
    // hookOverGrowthRender Step 2 so the full grid is only scanned once per frame.
    const int32_t gridSize = self->gridSize;
    const int32_t patchesX = self->patchCountX;
    const int32_t patchesZ = self->patchCountZ;
    const int32_t halfX = patchesX / 2;
    const int32_t halfZ = patchesZ / 2;
    const float reach = (self->closeDistFade + 1.0f) * self->closeDistance;
    const Vec3 camPos = self->cameraPosition;
    OverGrowthCellRaw** cells = self->cells;
    uint64_t lowLodReb = 0;

    const bool checkDist = g_ogDistanceCullPtr && (*g_ogDistanceCullPtr != 0);
    const size_t cellCount = static_cast<size_t>(gridSize) * static_cast<size_t>(gridSize);
    const bool hasCachedMinD2 = g_cellMinD2Valid && (g_cellMinD2.size() == cellCount);

    const bool collectPatchSlices = (self->drawNear != 0);
    const uint32_t stampGen = collectPatchSlices ? beginPatchSliceCollection(patchesX, patchesZ) : 0u;
    uint32_t patchTotalInsts = 0u;

    const uint32_t closeDistBits = floatBits(self->closeDistance);
    const uint32_t viewDistScaleBits = floatBits(self->viewDistanceScale);
    if (g_lowLodMargins.size() != cellCount) {
        g_lowLodMargins.assign(cellCount, LowLodCellMargin{});
    }

    g_visCandCells.clear();
    uint32_t jobCount = 0u;
    size_t totalInsts = 0;

    for (int32_t row = 0; row < gridSize; ++row) {
        const int32_t rowBase = row * gridSize;
        for (int32_t col = 0; col < gridSize; ++col) {
            const int32_t idx = col + rowBase;
            OverGrowthCellRaw* cell = cells[idx];
            if (!cell) continue;

            if (cell->visible) {
                const float minD2 = hasCachedMinD2
                    ? g_cellMinD2[idx]
                    : (checkDist ? computeCellMinD2(cell, camPos) : 0.0f);
                g_visCandCells.push_back(CellCand{cell, minD2});
            }

            const int32_t x = halfX + cell->cellX;
            const int32_t z = halfZ + cell->cellZ;
            if (x < 0 || z < 0 || x >= patchesX || z >= patchesZ) continue;

            const size_t pIdx = static_cast<size_t>(x + z * patchesX);
            OverGrowthPatchRaw* patch = self->patches + pIdx;
            const bool inReach = boxIntersectsSphere(patch->bounds, camPos, reach);
            if (collectPatchSlices && inReach) {
                tryAppendPatchSlice(patch, pIdx, stampGen, patchTotalInsts);
            }
            if (!inReach && !cell->hasCloseOverride) continue;

            const uint8_t patchChanged = (cell->lastPatch != patch) ? 1u : 0u;
            if (!patchChanged) {
                const LowLodCellMargin& m = g_lowLodMargins[idx];
                if (m.valid && m.cell == cell && m.patch == patch &&
                    m.closeDistBits == closeDistBits &&
                    m.viewDistScaleBits == viewDistScaleBits &&
                    m.lowSize == static_cast<uint32_t>(cell->lowLodInsts.size()) &&
                    m.hasClose == cell->hasCloseOverride &&
                    m.empty == cell->empty) {
                    const float cdx = camPos.x - m.camPos.x;
                    const float cdy = camPos.y - m.camPos.y;
                    const float cdz = camPos.z - m.camPos.z;
                    if (cdx * cdx + cdy * cdy + cdz * cdz < m.safeMarginSq) {
                        continue;
                    }
                }
            }

            totalInsts += patch->instances.size();
            if (jobCount >= g_lowLodJobs.size()) {
                g_lowLodJobs.emplace_back();
            }
            LowLodJob& job = g_lowLodJobs[jobCount++];
            job.cell = cell;
            job.patch = patch;
            job.cellIdx = static_cast<uint32_t>(idx);
            job.minMargin = 0.0f;
            job.patchChanged = patchChanged;
            job.needsRebuild = 0u;
            job.invalidGeom = 0u;
        }
    }
    if (collectPatchSlices) {
        outPatchSlicesReady = true;
        outPatchTotalInsts = patchTotalInsts;
    }

    LowLodCtx lodCtx{g_lowLodJobs.data(), camPos, &g_typeMeta};
    if (g_pool && g_pool->workerCount() > 0 && totalInsts >= 1024u && jobCount >= 4u) {
        const uint32_t numSlots = g_pool->workerCount() + 1u;
        const uint32_t grain = std::max<uint32_t>(4u, jobCount / (numSlots * 2u));
        g_pool->parallelFor(jobCount, grain, &lowLodEvalWorkerSlice, &lodCtx);
    } else if (jobCount > 0u) {
        lowLodEvalWorkerSlice(0u, jobCount, 0u, &lodCtx);
    }
    const int64_t tDiff = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksOgLodDiff += (tDiff - tBase);

    // Collect dirty cells and update exact per-cell camera-delta margins on unchanged cells.
    uint32_t dirtyCount = 0;
    for (uint32_t ji = 0; ji < jobCount; ++ji) {
        LowLodJob& job = g_lowLodJobs[ji];
        LowLodCellMargin& m = g_lowLodMargins[job.cellIdx];
        if (!job.needsRebuild) {
            // 1cm safety pad covers float32 sqrt / triangle-inequality rounding.
            const float safe = (job.minMargin > 0.01f) ? (job.minMargin - 0.01f) : 0.0f;
            if (safe > 0.0f) {
                m.cell = job.cell;
                m.patch = job.patch;
                m.camPos = camPos;
                m.safeMarginSq = safe * safe;
                m.closeDistBits = closeDistBits;
                m.viewDistScaleBits = viewDistScaleBits;
                m.lowSize = static_cast<uint32_t>(job.cell->lowLodInsts.size());
                m.hasClose = job.cell->hasCloseOverride;
                m.empty = job.cell->empty;
                m.valid = 1u;
            } else {
                m.valid = 0u;
            }
            continue;
        }
        m.valid = 0u;
        if (dirtyCount >= g_fastRebJobs.size()) {
            g_fastRebJobs.emplace_back();
        }
        OgFastRebuildJob& rj = g_fastRebJobs[dirtyCount++];
        rj.job = &job;
        rj.useRetail = 0u;
        rj.overflowed = 0u;
    }

    if (dirtyCount > 0u) {
        const uint32_t typeCount = static_cast<uint32_t>(self->geometries.size());
        // Pre-warm atlas/submesh metadata once per map load so VirtualQuery never spikes mid-combat.
        if (g_cachedLodGeoms.size() < typeCount) {
            for (uint32_t gi = 0u; gi < typeCount; ++gi) {
                ensureCachedLodGeom(self, static_cast<int32_t>(gi));
            }
        }
        // Budget dirty-cell rebuilds: prioritize zoom-out cells (growing low-LOD sets) nearest-first
        // and allow up to 12/frame when zoom-out cells are pending (fast-pack only beyond 4/frame)
        // so sniper/TOW scope unzoom doesn't pop trees out for 2-4 frames.
        constexpr uint32_t kMaxDirtyRebuildsPerFrame = 4u;
        constexpr uint32_t kMaxDirtyRebuildsZoomOut = 12u;
        uint32_t zoomOutCount = 0u;
        for (uint32_t di = 0; di < dirtyCount; ++di) {
            const LowLodJob& job = *g_fastRebJobs[di].job;
            if (job.newInsts.size() > job.cell->lowLodInsts.size()) {
                ++zoomOutCount;
            }
        }
        const uint32_t cap = (zoomOutCount > 0u)
            ? std::min<uint32_t>(kMaxDirtyRebuildsZoomOut,
                                 std::max<uint32_t>(kMaxDirtyRebuildsPerFrame, zoomOutCount))
            : kMaxDirtyRebuildsPerFrame;
        g_fastRebOrder.resize(dirtyCount);
        for (uint32_t di = 0; di < dirtyCount; ++di) {
            g_fastRebOrder[di] = di;
        }
        const uint32_t selCount = (dirtyCount > cap) ? cap : dirtyCount;
        if (dirtyCount > kMaxDirtyRebuildsPerFrame) {
            std::partial_sort(
                g_fastRebOrder.begin(), g_fastRebOrder.begin() + selCount, g_fastRebOrder.end(),
                [&camPos](uint32_t ia, uint32_t ib) {
                    const OgFastRebuildJob& a = g_fastRebJobs[ia];
                    const OgFastRebuildJob& b = g_fastRebJobs[ib];
                    const bool aZoomOut = a.job->newInsts.size() > a.job->cell->lowLodInsts.size();
                    const bool bZoomOut = b.job->newInsts.size() > b.job->cell->lowLodInsts.size();
                    if (aZoomOut != bZoomOut) return aZoomOut;
                    const float ha = a.job->cell->size * 0.5f;
                    const float hb = b.job->cell->size * 0.5f;
                    const float dax = a.job->cell->pos.x + ha - camPos.x;
                    const float daz = a.job->cell->pos.z + ha - camPos.z;
                    const float dbx = b.job->cell->pos.x + hb - camPos.x;
                    const float dbz = b.job->cell->pos.z + hb - camPos.z;
                    return (dax * dax + daz * daz) < (dbx * dbx + dbz * dbz);
                });
        }
        dirtyCount = selCount;
        if (g_geomStamp.size() < typeCount) {
            g_geomStamp.assign(typeCount, 0u);
            g_geomStampGen = 0u;
        }
        if (++g_geomStampGen == 0u) {
            std::fill(g_geomStamp.begin(), g_geomStamp.end(), 0u);
            g_geomStampGen = 1u;
        }
        const uint32_t geomGen = g_geomStampGen;

        uint32_t retailPlanned = 0u;
        g_fastPackIndices.clear();
        for (uint32_t si = 0; si < dirtyCount; ++si) {
            const uint32_t di = g_fastRebOrder[si];
            OgFastRebuildJob& rj = g_fastRebJobs[di];
            LowLodJob& job = *rj.job;
            OverGrowthCellRaw* cell = job.cell;
            const size_t cellCap = cell->lowLodInsts.first
                ? static_cast<size_t>(cell->lowLodInsts.end - cell->lowLodInsts.first)
                : 0u;
            const auto& newInsts = job.newInsts;
            if (!cell->batches[0] || !cell->batches[1]) {
                if (retailPlanned >= kMaxDirtyRebuildsPerFrame) { rj.useRetail = 2u; continue; }
                rj.useRetail = 1u;
                ++retailPlanned;
                ++g_statFbBatchNull;
                continue;
            }
            if (job.invalidGeom) {
                if (retailPlanned >= kMaxDirtyRebuildsPerFrame) { rj.useRetail = 2u; continue; }
                rj.useRetail = 1u;
                ++retailPlanned;
                ++g_statFbOther;
                continue;
            }
            if (newInsts.size() > cellCap) {
                // Never reallocate VC7.1 vectors with MinGW's heap; let retail grow capacity.
                if (retailPlanned >= kMaxDirtyRebuildsPerFrame) { rj.useRetail = 2u; continue; }
                rj.useRetail = 1u;
                ++retailPlanned;
                ++g_statFbCap;
                continue;
            }
            // Ensure cached atlas/submesh metadata on main thread before any parallel packing,
            // deduplicated by geometryIndex across all dirty cells in this frame.
            int32_t lastGeomIdx = -1;
            for (const OverGrowthInstanceRaw* inst : newInsts) {
                const int32_t gIdx = inst->geometryIndex;
                if (gIdx == lastGeomIdx) continue;
                lastGeomIdx = gIdx;
                const uint32_t ug = static_cast<uint32_t>(gIdx);
                if (ug < typeCount && g_geomStamp[ug] == geomGen) continue;
                if (!ensureCachedLodGeom(self, gIdx)) {
                    if (retailPlanned >= kMaxDirtyRebuildsPerFrame) {
                        rj.useRetail = 2u;
                    } else {
                        rj.useRetail = 1u;
                        ++retailPlanned;
                        ++g_statFbGeom;
                    }
                    break;
                }
                if (ug < typeCount) g_geomStamp[ug] = geomGen;
            }
            if (rj.useRetail) continue;

            const float halfSz = cell->size * 0.5f;
            rj.origin = Vec3{cell->pos.x + halfSz, cell->pos.y, cell->pos.z + halfSz};
            if (!newInsts.empty()) {
                g_fastPackIndices.push_back(di);
            }
        }

        const uint32_t packCount = static_cast<uint32_t>(g_fastPackIndices.size());
        if (packCount >= 2u && g_pool && g_pool->active()) {
            OgPackCtx pCtx{g_fastRebJobs.data(), g_fastPackIndices.data(), g_cachedLodGeoms.data(), typeCount};
            g_pool->parallelFor(packCount, 1u, &ogPackCellWorkerSlice, &pCtx);
        } else {
            for (uint32_t pi = 0; pi < packCount; ++pi) {
                packFastRebuildJob(g_fastRebJobs[g_fastPackIndices[pi]], g_cachedLodGeoms.data(), typeCount);
            }
        }

        uint32_t retailExecuted = 0u;
        for (uint32_t si = 0; si < dirtyCount; ++si) {
            OgFastRebuildJob& rj = g_fastRebJobs[g_fastRebOrder[si]];
            if (rj.useRetail == 2u) continue;
            LowLodJob& job = *rj.job;
            OverGrowthCellRaw* cell = job.cell;
            OverGrowthPatchRaw* patch = job.patch;
            bool okFast = false;
            bool forceRetail = false;
            if (!rj.useRetail && !rj.overflowed) {
                OverGrowthInstanceRaw* instBeg = patch->instances.first;
                const size_t patchInstCount = instBeg ? static_cast<size_t>(patch->instances.last - instBeg) : 0u;
                const auto& newInsts = job.newInsts;
                const size_t newCount = newInsts.size();
                if (newCount == 0u) {
                    rj.verts[0].clear();
                    rj.verts[1].clear();
                    rj.idxs[0].clear();
                    rj.idxs[1].clear();
                }
                auto canUploadBatch = [](const OverGrowthBatchRaw* batch,
                                         const std::vector<OgPackedVert>& verts,
                                         const std::vector<uint16_t>& idxs) noexcept -> bool {
                    if (!batch) return false;
                    if (verts.empty() || idxs.empty()) return true;
                    if (!batch->vb || !batch->ib || batch->isLocked) return false;
                    return static_cast<int32_t>(verts.size()) <= batch->maxVertCount &&
                           static_cast<int32_t>(idxs.size()) <= batch->maxIdxCount;
                };
                auto* batchA = static_cast<OverGrowthBatchRaw*>(cell->batches[0]);
                auto* batchB = static_cast<OverGrowthBatchRaw*>(cell->batches[1]);
                if (canUploadBatch(batchA, rj.verts[0], rj.idxs[0]) &&
                    canUploadBatch(batchB, rj.verts[1], rj.idxs[1])) {
                    if (uploadBatchBuffers(batchA, rj.verts[0], rj.idxs[0])) {
                        if (uploadBatchBuffers(batchB, rj.verts[1], rj.idxs[1])) {
                            if (newCount > 0u) {
                                std::memcpy(cell->lowLodInsts.first, newInsts.data(),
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
                            // batchA already uploaded; force retail rebuild so batchA/batchB never split.
                            forceRetail = true;
                            ++g_statFbUpload;
                        }
                    } else {
                        ++g_statFbUpload;
                    }
                } else {
                    ++g_statFbUpload;
                }
            } else if (rj.overflowed) {
                ++g_statFbOverflow;
            }
            if (!okFast) {
                if (!forceRetail && retailExecuted >= kMaxDirtyRebuildsPerFrame) continue;
                ++retailExecuted;
                reinterpret_cast<FnUpdateCellLowLod>(vtblOf(self)[0x3C / 4])(
                    self, cell, &patch->instances, job.patchChanged);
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

    // Step D: cellCull — persistent vector, hoisted flags/frustum/farPlane, direct lock-free occluder query
    const Vec3 cullCam = camPos;
    const float terrainH = reinterpret_cast<FnGetHeight>(vtblOf(self->terrain)[0x6C / 4])(
        self->terrain, cullCam.x, cullCam.z);
    const float fadeMin = (self->heightFadeDivisor != 0.0f)
        ? clampFloat(std::fabs(cullCam.y - terrainH) / self->heightFadeDivisor,
                     self->minHeightFade, 1.0f)
        : 1.0f;

    const bool checkFrustCfg = g_ogFrustumCullPtr && (*g_ogFrustumCullPtr != 0);
    const float farPlane = checkDist ? reinterpret_cast<FnGetFloat>(vtblOf(view)[0x3C / 4])(view) : 0.0f;
    const float farPlaneSq = farPlane * farPlane;
    const FrustumRaw* frustum = checkFrustCfg
        ? static_cast<const FrustumRaw*>(reinterpret_cast<FnGetPtr>(vtblOf(view)[0x74 / 4])(view))
        : nullptr;
    const bool checkFrust = (frustum != nullptr);
    const bool hasOccluders = objectDrawerHasOccluders(view);
    const bool hasNearFade = (self->nearFadeDistance != 0.0f);
    const float invNearFade = hasNearFade ? (1.0f / self->nearFadeDistance) : 0.0f;

    g_visCells.clear();
    for (const CellCand& cand : g_visCandCells) {
        OverGrowthCellRaw* cell = cand.cell;
        if (cell->empty) continue;

        if (checkDist) {
            const float minD2 = cand.minD2;
            if (farPlane >= 0.0f ? (minD2 > farPlaneSq) : (std::sqrt(minD2) > farPlane)) {
                continue;
            }
        }

        if (checkFrust && !aabbIntersectsFrustum<false>(cell->bounds, *frustum)) {
            continue;
        }

        if (hasOccluders) {
            const LocalBoundingBoxRaw& b = cell->bounds;
            const float hx = 0.5f * (b.maxPt.x - b.minPt.x);
            const float hy = 0.5f * (b.maxPt.y - b.minPt.y);
            const float hz = 0.5f * (b.maxPt.z - b.minPt.z);
            if (hx >= 0.0f && hy >= 0.0f && hz >= 0.0f) {
                const float bmin[3] = {b.minPt.x, b.minPt.y, b.minPt.z};
                const float bmax[3] = {b.maxPt.x, b.maxPt.y, b.maxPt.z};
                const float rad = std::sqrt(hx * hx + hy * hy + hz * hz);
                if (objectDrawerIsAabbOccluded(bmin, bmax, rad)) {
                    continue;
                }
            }
        }

        g_visCells.push_back(cell);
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
    FrustumSSE frustumSse;
    const PatchSlice* slices;
    uint32_t sliceCount;
    const TypeCullMeta* typeMeta;
    uint32_t typeCount;
    Vec3 camPos;
    FrustumPlanesRaw frustumPlanes;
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
    const Plane3* frustumPlanes = ctx->frustumPlanes.planes;
    const FrustumSSE& frustumSse = ctx->frustumSse;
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
                const char* pf = reinterpret_cast<const char*>(&arr[i + 4]);
                _mm_prefetch(pf, _MM_HINT_T0);
                _mm_prefetch(pf + 64, _MM_HINT_T0);
            }
            OverGrowthInstanceRaw* inst = &arr[i];
            if (!drawObjInsts && inst->generated) continue;

            const uint32_t gIdx = static_cast<uint32_t>(inst->geometryIndex);
            if (gIdx >= typeCount) continue;
            const TypeCullMeta& tm = metas[gIdx];

            float distSq = 0.0f;
            float drawRadSq = 0.0f;
            evalInstanceCloseDist(inst, tm, camPos, distSq, drawRadSq);
            // Reject distance BEFORE expensive fdiv / frustum tests (~80% rejected immediately)
            if (!(distSq < drawRadSq)) continue;

            if (tm.valid) {
                const float px = inst->transform.m[12];
                const float py = inst->transform.m[13];
                const float pz = inst->transform.m[14];
                bool fullyInside = false;
                if (!frustumTestNodeSSE<false>(frustumSse, px, py, pz, tm.radius, fullyInside)) continue;
                if (!fullyInside) {
                    if (!obbIntersectsFrustumMask5(tm.bounds, frustumPlanes, inst->transform)) continue;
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

PR_HOOK_ALIGN void __attribute__((thiscall)) hookOverGrowthRender(OverGrowthRaw* self, void* view, float time) {
    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    if (!self || self->pathLen == 0) return;

    ++g_statCalls;

    // 1. Run cell streaming / distant batched streams
    bool typeMetaHoisted = false;
    bool patchSlicesReady = false;
    uint32_t totalInsts = 0u;
    if (self->updateBeforeRender) {
        updateOverGrowthFast(self, view, typeMetaHoisted, patchSlicesReady, totalInsts);
    } else {
        const int64_t tBase0 = g_logEnabled ? qpcNow() : 0;
        updateCellsNoScrollFast(self, view);
        if (g_logEnabled) g_ticksOgBase += (qpcNow() - tBase0);
    }
    const int64_t tUpd = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksUpdateCells += (tUpd - t0);

    if (!self->enabled || !self->patches || !self->drawNear || self->gridSize <= 0 || !view) {
        if (g_logEnabled) g_ticksTotal += (tUpd - t0);
        return;
    }

    g_ogResetPools(self);

    using FnGetPtr = const void* (__attribute__((thiscall)) *)(void*);

    const FrustumRaw* frustum = static_cast<const FrustumRaw*>(
        reinterpret_cast<FnGetPtr>(vtblOf(view)[0x74 / 4])(view));
    if (!frustum) {
        if (g_logEnabled) g_ticksTotal += (qpcNow() - t0);
        return;
    }

    // 2. Collect in-range patches (reuses Step C's fused scan when updateBeforeRender != 0)
    const Vec3 camPos = self->cameraPosition;
    if (!patchSlicesReady) {
        totalInsts = collectInRangePatchSlices(self, camPos);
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
    cullCtx.frustumSse = buildFrustumSSE(frustum->planes);
    cullCtx.slices = g_patchSlices.data();
    cullCtx.sliceCount = static_cast<uint32_t>(g_patchSlices.size());
    cullCtx.typeMeta = g_typeMeta.data();
    cullCtx.typeCount = typeCount;
    cullCtx.camPos = camPos;
    std::memcpy(cullCtx.frustumPlanes.planes, frustum->planes, sizeof(cullCtx.frustumPlanes.planes));
    cullCtx.drawObjInsts = g_drawObjInstsPtr ? (*g_drawObjInstsPtr != 0) : true;
    cullCtx.hasOccluders = objectDrawerHasOccluders(view);
    cullCtx.instantCloseSwitch = instantCloseSwitch;
    cullCtx.useLodTimer = useLodTimer;
    cullCtx.invCloseDistFade = invCloseDistFade;
    cullCtx.lodRateDt = lodRateDt;

    if (g_pool && g_pool->active() && totalInsts >= 2048) {
        const uint32_t grain = std::max<uint32_t>(64u, totalInsts / (numSlots * 4u));
        g_pool->parallelFor(totalInsts, grain, &ogCullWorkerSlice, &cullCtx);
    } else {
        ogCullWorkerSlice(0, totalInsts, 0, &cullCtx);
    }

    const int64_t tCull = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksCull += (tCull - tUpd);

    // 5. Hoist per-frame shifted shadow frustums (matching LightManager::attachShadowReceiver 0x10161800)
    //    and alpha-to-coverage flags ONCE — eliminates per-tree 488-byte frustum copies, fsincos & fdiv!
    void* lightMgr = g_lightManagerPtr ? *g_lightManagerPtr : nullptr;
    bool hasShadowRecords = false;
    bool hoistedShadowFrustums = false;
    uint32_t frameOrdinal = 0u;
    g_recordShadowFrustumCount = 0u;
    void* rendererBase = g_rendererBasePtr ? *g_rendererBasePtr : nullptr;
    if (lightMgr) {
        // LightManager::shadowRecords VC7.1 std::vector at +0x79C (_First=+0x7A0, _Last=+0x7A4, stride 0x498)
        const auto* lm = static_cast<const uint8_t*>(lightMgr);
        const uint8_t* first = *reinterpret_cast<const uint8_t* const*>(lm + 0x7A0);
        const uint8_t* last  = *reinterpret_cast<const uint8_t* const*>(lm + 0x7A4);
        hasShadowRecords = (first != last);
        if (hasShadowRecords && g_frustumCopy && g_frustumSetViewMat && rendererBase) {
            using FnGetUint = uint32_t (__attribute__((thiscall)) *)(void*);
            frameOrdinal = reinterpret_cast<FnGetUint>(vtblOf(rendererBase)[0x54 / 4])(rendererBase);
            const float bias = *reinterpret_cast<const float*>(lm + 0x16C);
            buildShiftedShadowFrustumSSE(lm + 0x278, bias, g_globalShadowFrustumSse);
            bool overflowed = false;
            for (const uint8_t* rec = first; rec < last; rec += 0x498u) {
                if (g_recordShadowFrustumCount >= kMaxHoistedShadowFrustums) {
                    overflowed = true;
                    break;
                }
                ShiftedShadowFrustum& sf = g_recordShadowFrustums[g_recordShadowFrustumCount++];
                buildShiftedShadowFrustumSSE(rec + 0x10, bias, sf.sse);
                sf.record = const_cast<uint8_t*>(rec);
            }
            hoistedShadowFrustums = (!overflowed && g_recordShadowFrustumCount > 0u);
        }
    }

    bool doubleAlphaA2C = false;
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
            const uint32_t gIdx = static_cast<uint32_t>(inst->geometryIndex);
            OverGrowthGeometryPairRaw* pair = types + gIdx;
            const float fade = vi.fade;

            void* fullGeom = nullptr;
            if (fade > 0.0f) {
                fullGeom = g_ogAcquireGeom(&pair->full, inst);
                if (fullGeom && hasShadowRecords) {
                    if (hoistedShadowFrustums && gIdx < typeCount && g_typeMeta[gIdx].valid &&
                        *reinterpret_cast<void**>(fullGeom) == g_vtableStaticMesh) {
                        const float px = inst->transform.m[12];
                        const float py = inst->transform.m[13];
                        const float pz = inst->transform.m[14];
                        const float rad = g_typeMeta[gIdx].radius;
                        bool matched = false;
                        if (frustumTestSphereSSE<false>(g_globalShadowFrustumSse, px, py, pz, rad)) {
                            for (uint32_t sfi = 0u; sfi < g_recordShadowFrustumCount; ++sfi) {
                                const ShiftedShadowFrustum& sf = g_recordShadowFrustums[sfi];
                                if (frustumTestSphereSSE<false>(sf.sse, px, py, pz, rad)) {
                                    auto* sm = static_cast<uint8_t*>(fullGeom);
                                    *reinterpret_cast<uint8_t**>(sm + 0x34C) = sf.record;
                                    *reinterpret_cast<uint32_t*>(sm + 0x350) = frameOrdinal;
                                    matched = true;
                                    break;
                                }
                            }
                        }
                        if (matched) ++g_statShadowCalls;
                        else ++g_statShadowSkips;
                    } else {
                        g_attachShadowRecv(lightMgr, fullGeom);
                        ++g_statShadowCalls;
                    }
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

} // namespace

} // namespace propti::og

namespace propti {

bool installOverGrowthHooks(HMODULE rendMod, const Config& cfg, ThreadPool* pool, LogFn logFn) {
    if (!rendMod || !cfg.mtOverGrowth) return false;

    using namespace og;
    g_logEnabled = cfg.logEnabled;
    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_pool = pool;

    using namespace proffsets::renddx9;
    g_ogUpdate          = reinterpret_cast<FnOgUpdate>(g_rendBase + kFn_OverGrowth_Update);
    g_ogBaseUpdateCells = reinterpret_cast<FnOgUpdate>(g_rendBase + kFn_OverGrowth_BaseUpdateCells);
    g_ogResetPools      = reinterpret_cast<FnOgResetPools>(g_rendBase + kFn_OverGrowth_ResetPools);
    g_ogAcquireGeom     = reinterpret_cast<FnOgAcquireGeom>(g_rendBase + kFn_OverGrowth_AcquireGeometry);
    g_ogSetDistFade     = reinterpret_cast<FnOgSetDistFade>(g_rendBase + kFn_OverGrowth_SetDistanceFade);
    g_attachShadowRecv  = reinterpret_cast<FnAttachShadowRecv>(g_rendBase + kFn_LightMgr_AttachShadowReceiver);
    g_frustumCopy       = reinterpret_cast<FnFrustumCopy>(g_rendBase + kFn_Frustum_Copy);
    g_frustumSetViewMat = reinterpret_cast<FnFrustumSetViewMat>(g_rendBase + kFn_Frustum_SetViewMat);
    g_vtableStaticMesh  = g_rendBase + kVtable_StaticMesh;
    g_isMultisample     = reinterpret_cast<FnIsMultisample>(g_rendBase + kFn_RendBase_IsMultisampleActive);
    // Verified RendDX9.dll RVAs for one-time low-LOD atlas lookup & MSVCP71 string IAT
    g_atlasLookup       = reinterpret_cast<FnAtlasLookup>(g_rendBase + kFn_OverGrowth_AtlasLookup);
    g_iatStrCtorCstr    = reinterpret_cast<FnStrCtorCstr*>(g_rendBase + kIat_Vc71Str_CtorCStr);
    g_iatStrDtor        = reinterpret_cast<FnStrDtor*>(g_rendBase + kIat_Vc71Str_Dtor);

    g_rendererBasePtr   = reinterpret_cast<void**>(g_rendBase + kGlobal_RendererBase);
    g_lightManagerPtr   = reinterpret_cast<void**>(g_rendBase + kGlobal_LightManager);
    g_drawObjInstsPtr   = g_rendBase + kGlobal_OverGrowthDrawObjectInsts;
    g_ogFrustumCullPtr  = g_rendBase + kGlobal_OgFrustumCull;
    g_ogDistanceCullPtr = g_rendBase + kGlobal_OgDistanceCull;

    g_typeMeta.reserve(64);
    g_patchSlices.reserve(128);
    g_lowLodJobs.reserve(256);
    g_cellMinD2.reserve(256);
    g_visCandCells.reserve(256);
    g_visCells.reserve(256);
    g_queuedGeoms.reserve(4096);
    for (uint32_t w = 0; w < kMaxWorkers; ++w) {
        g_workerVis[w].v.reserve(1024);
    }

    bool ok = patchVtableSlotRva(reinterpret_cast<void**>(g_rendBase + kVtable_OverGrowth),
                                 static_cast<size_t>(kSlot_OverGrowth_Render),
                                 g_rendBase, kFn_OverGrowth_Render,
                                 reinterpret_cast<const void*>(&hookOverGrowthRender),
                                 nullptr, logFn, "OverGrowth::render");
    if (ok && logFn) {
        logFn("OverGrowth Phase 2D hook installed (mt=1 workers=%u)",
              g_pool ? g_pool->workerCount() : 0u);
    }
    return ok;
}

void resetOverGrowthCaches() {
    og::g_ogCellCache.valid = false;
    og::g_cellMinD2Valid = false;
    og::g_lowLodMargins.clear();
    og::resetLowLodCaches();
}

void logOverGrowthStats(LogFn logFn) {
    using namespace og;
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
