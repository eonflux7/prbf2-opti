#include "od_internal.h"

#include <algorithm>
#include <cmath>
#include <malloc.h>

namespace propti::od {

std::vector<OccluderPlaneSoA4> g_flatPlanesSoA;
std::vector<OccluderRange> g_flatRanges;
void* g_lastOccRenderView = nullptr;
ObjectDrawerRaw* g_lastOccObjectDrawer = nullptr;
uint64_t g_statBuildCalls = 0;
uint64_t g_statOccludersBuilt = 0;
uint64_t g_statCullCalls = 0;
uint64_t g_statCullTested = 0;
uint64_t g_statCullHidden = 0;
uint64_t g_statMtCullDispatches = 0;
int64_t g_ticksBuildOcc = 0;
int64_t g_ticksCull = 0;

namespace {

constexpr uint8_t kFlagHidden      = 1u;
constexpr uint8_t kFlagHasGeom     = 2u;
constexpr uint8_t kFlagVisDistCand = 4u;
constexpr uint8_t kFlagNeedsMain   = 8u;

struct AlignedFlagBuffer {
    uint8_t* ptr = nullptr;
    size_t cap = 0;

    ~AlignedFlagBuffer() {
        if (ptr) {
            _aligned_free(ptr);
            ptr = nullptr;
            cap = 0;
        }
    }

    void reserve(size_t n) {
        if (n <= cap) return;
        size_t newCap = cap ? cap : 4096u;
        while (newCap < n) newCap *= 2u;
        newCap = (newCap + 63u) & ~static_cast<size_t>(63u);
        uint8_t* next = static_cast<uint8_t*>(_aligned_malloc(newCap, 64u));
        if (!next) return;
        if (ptr) _aligned_free(ptr);
        ptr = next;
        cap = newCap;
    }

    bool ensure(size_t n) {
        if (n > cap) reserve(n);
        return ptr != nullptr && cap >= n;
    }
};

AlignedFlagBuffer g_hiddenFlags;
std::vector<Plane3> g_buildPlanesScratch;
std::vector<void*> g_hiddenCandsScratch;

inline bool normalizeNormal(float& nx, float& ny, float& nz) {
    const float lenSq = nx * nx + ny * ny + nz * nz;
    constexpr float kEps = 1.1920928955078125e-7f;
    if (!std::isfinite(lenSq) || lenSq < kEps) {
        nx = ny = nz = 0.0f;
        return false;
    }
    if (std::fabs(lenSq - 1.0f) < kEps) return true;
    const float invLen = 1.0f / std::sqrt(lenSq);
    nx *= invLen;
    ny *= invLen;
    nz *= invLen;
    return true;
}

inline void appendPlanesSoA4(const Plane3* planes, size_t count, std::vector<OccluderPlaneSoA4>& out) {
    for (size_t i = 0; i < count; i += 4u) {
        OccluderPlaneSoA4 chunk;
        for (size_t k = 0; k < 4u; ++k) {
            const Plane3& pl = planes[(i + k < count) ? (i + k) : (count - 1u)];
            chunk.nx[k] = pl.nx;
            chunk.ny[k] = pl.ny;
            chunk.nz[k] = pl.nz;
            chunk.d[k]  = pl.d;
        }
        out.push_back(chunk);
    }
}

// Cold out-of-line OBB/AABB projected-radius (p-vertex) SSE2 occluder test.
// Factored out of isObbOccludedByArena so the hot sphere-reject loop keeps only
// vCx, vCy, vCz, vNegRadius + temporaries live inside x86-32's 8 XMM registers.
//
// BF2 Mat4 is row-major (row-vector * matrix):
//   row 0 = local X world basis (m[0], m[1], m[2])
//   row 1 = local Y world basis (m[4], m[5], m[6])
//   row 2 = local Z world basis (m[8], m[9], m[10])
//   row 3 = world translation   (m[12], m[13], m[14])
//
// Exact IEEE-754 NaN semantics are preserved via _mm_cmpnle_ps (i.e. !(x <= 0.0f))
// so NaN conservatively stays visible.
template <bool IsWorldAabb>
[[gnu::noinline]] static bool testObbAgainstOccluders(
    const LocalBoundingBoxRaw* lb,
    const float* m,
    const OccluderPlaneSoA4* planesSoA,
    const OccluderRange* ranges,
    size_t oStart,
    uint32_t cStart,
    int firstNeedMask,
    size_t numOccluders) {
    const float lcx = 0.5f * (lb->minPt.x + lb->maxPt.x);
    const float lcy = 0.5f * (lb->minPt.y + lb->maxPt.y);
    const float lcz = 0.5f * (lb->minPt.z + lb->maxPt.z);
    const __m128 vHx = _mm_set1_ps(std::fabs(0.5f * (lb->maxPt.x - lb->minPt.x)));
    const __m128 vHy = _mm_set1_ps(std::fabs(0.5f * (lb->maxPt.y - lb->minPt.y)));
    const __m128 vHz = _mm_set1_ps(std::fabs(0.5f * (lb->maxPt.z - lb->minPt.z)));

    float bcx, bcy, bcz;
    if constexpr (IsWorldAabb) {
        bcx = lcx;
        bcy = lcy;
        bcz = lcz;
    } else {
        bcx = lcx * m[0] + lcy * m[4] + lcz * m[8]  + m[12];
        bcy = lcx * m[1] + lcy * m[5] + lcz * m[9]  + m[13];
        bcz = lcx * m[2] + lcy * m[6] + lcz * m[10] + m[14];
    }
    const __m128 vZero = _mm_setzero_ps();
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));

    for (size_t o = oStart; o < numOccluders; ++o) {
        const OccluderPlaneSoA4* p = planesSoA + ranges[o].soaStart;
        const uint32_t cCount = ranges[o].soaCount;
        const uint32_t iBegin = (o == oStart) ? cStart : 0u;
        bool hidden = true;

        for (uint32_t i = iBegin; i < cCount; ++i) {
            const __m128 nx = _mm_loadu_ps(p[i].nx);
            const __m128 ny = _mm_loadu_ps(p[i].ny);
            const __m128 nz = _mm_loadu_ps(p[i].nz);
            const __m128 d  = _mm_loadu_ps(p[i].d);

            __m128 ax, ay, az;
            if constexpr (IsWorldAabb) {
                ax = nx;
                ay = ny;
                az = nz;
            } else {
                ax = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(m[0]), nx),
                                           _mm_mul_ps(_mm_set1_ps(m[1]), ny)),
                                _mm_mul_ps(_mm_set1_ps(m[2]), nz));
                ay = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(m[4]), nx),
                                           _mm_mul_ps(_mm_set1_ps(m[5]), ny)),
                                _mm_mul_ps(_mm_set1_ps(m[6]), nz));
                az = _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(m[8]), nx),
                                           _mm_mul_ps(_mm_set1_ps(m[9]), ny)),
                                _mm_mul_ps(_mm_set1_ps(m[10]), nz));
            }
            const __m128 vProj = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(_mm_and_ps(ax, absMask), vHx),
                           _mm_mul_ps(_mm_and_ps(ay, absMask), vHy)),
                _mm_mul_ps(_mm_and_ps(az, absMask), vHz));
            const __m128 vBDist = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(nx, _mm_set1_ps(bcx)),
                           _mm_mul_ps(ny, _mm_set1_ps(bcy))),
                _mm_add_ps(_mm_mul_ps(nz, _mm_set1_ps(bcz)), d));
            const int failMask = _mm_movemask_ps(_mm_cmpnle_ps(_mm_add_ps(vBDist, vProj), vZero));
            const int mask = (o == oStart && i == cStart) ? firstNeedMask : 0xF;
            if ((failMask & mask) != 0) {
                hidden = false;
                break;
            }
        }
        if (hidden) return true;
    }
    return false;
}

// Unified O(1) sphere-reject fast path + cold OBB/AABB fallback across SoA4 occluders.
// When outWorldMat == nullptr, bounds are treated as a world-space AABB (identity transform).
template <typename FetchBoxFn>
inline bool isObbOccludedByArena(float cx, float cy, float cz, float radius,
                                 bool precise,
                                 const OccluderPlaneSoA4* planesSoA,
                                 const OccluderRange* ranges,
                                 size_t numOccluders,
                                 FetchBoxFn&& fetchBox) {
    const __m128 vCx = _mm_set1_ps(cx);
    const __m128 vCy = _mm_set1_ps(cy);
    const __m128 vCz = _mm_set1_ps(cz);
    const __m128 vNegRadius = _mm_set1_ps(-radius);
    const __m128 vZero = _mm_setzero_ps();

    bool boxUnavailable = false;

    for (size_t o = 0; o < numOccluders; ++o) {
        const OccluderPlaneSoA4* p = planesSoA + ranges[o].soaStart;
        const uint32_t cCount = ranges[o].soaCount;
        bool hidden = true;

        for (uint32_t i = 0; i < cCount; ++i) {
            const __m128 nx = _mm_loadu_ps(p[i].nx);
            const __m128 ny = _mm_loadu_ps(p[i].ny);
            const __m128 nz = _mm_loadu_ps(p[i].nz);
            const __m128 d  = _mm_loadu_ps(p[i].d);

            const __m128 vDist = _mm_add_ps(
                _mm_add_ps(_mm_mul_ps(nx, vCx), _mm_mul_ps(ny, vCy)),
                _mm_add_ps(_mm_mul_ps(nz, vCz), d));

            if (!precise) {
                if (_mm_movemask_ps(_mm_cmpnle_ps(vDist, vNegRadius)) != 0) {
                    hidden = false;
                    break;
                }
                continue;
            }
            if (_mm_movemask_ps(_mm_cmpnle_ps(vDist, vZero)) != 0) {
                hidden = false;
                break;
            }
            const int needMask = _mm_movemask_ps(_mm_cmpnle_ps(vDist, vNegRadius));
            if (needMask != 0) {
                if (boxUnavailable) {
                    hidden = false;
                    break;
                }
                const LocalBoundingBoxRaw* lb = nullptr;
                const float* worldMat = nullptr;
                if (!fetchBox(lb, worldMat)) {
                    boxUnavailable = true;
                    hidden = false;
                    break;
                }
                if (worldMat == nullptr) {
                    return testObbAgainstOccluders<true>(
                        lb, nullptr, planesSoA, ranges, o, i, needMask, numOccluders);
                }
                return testObbAgainstOccluders<false>(
                    lb, worldMat, planesSoA, ranges, o, i, needMask, numOccluders);
            }
        }
        if (hidden) return true;
    }
    return false;
}

inline bool testObjectHidden(void* obj,
                             bool precise,
                             const OccluderPlaneSoA4* planesSoA,
                             const OccluderRange* ranges,
                             size_t numOccluders,
                             bool& outHasGeom,
                             bool& outIsVisDistCand) {
    const uint32_t flags = objectFlags(obj);
    outIsVisDistCand = (flags & 0x00001000u) != 0;
    const Vec3& centre = fastObjectAbsolutePosition(obj, flags);
    const float radius = fastObjectVisualBoundingRadius(obj, flags);
    void* geom = nullptr;
    bool geomLoaded = false;
    if (precise) {
        geom = objectGeometry(obj);
        geomLoaded = true;
    }
    const bool hidden = isObbOccludedByArena(
        centre.x, centre.y, centre.z, radius, precise, planesSoA, ranges, numOccluders,
        [obj, geom](const LocalBoundingBoxRaw*& outLb, const float*& outWorldMat) -> bool {
            if (!geom) return false;
            outLb = &geomLocalBounds(geom);
            outWorldMat = objectAbsoluteTransformation(obj).m;
            return true;
        });
    if (hidden && !geomLoaded) {
        geom = objectGeometry(obj);
    }
    outHasGeom = (geom != nullptr);
    return hidden;
}

struct ParallelCullCtx {
    void** objects;
    uint8_t* hiddenFlags;
    const OccluderPlaneSoA4* planesSoA;
    const OccluderRange* ranges;
    size_t numOccluders;
    bool precise;
};

void cullSliceWorker(uint32_t begin, uint32_t end, uint32_t /*workerIdx*/, void* rawCtx) {
    auto* ctx = static_cast<ParallelCullCtx*>(rawCtx);
    void** objs = ctx->objects;
    uint8_t* flags = ctx->hiddenFlags;
    const OccluderPlaneSoA4* planesSoA = ctx->planesSoA;
    const OccluderRange* ranges = ctx->ranges;
    const size_t numOcc = ctx->numOccluders;
    const bool precise = ctx->precise;

    for (uint32_t i = begin; i < end; ++i) {
        void* obj = objs[i];
        if (!obj) {
            flags[i] = 0u;
            continue;
        }
        const uint32_t oFlags = objectFlags(obj);
        // Defer dirty or vtable-overridden objects to the main thread so workers never trigger
        // lazy virtual cache mutations on shared GeometryTemplate or parent transform chains.
        if (!objSafeForParallelPosRad(obj, oFlags)) {
            flags[i] = kFlagNeedsMain;
            continue;
        }
        const Vec3& centre = fastObjectAbsolutePosition(obj, oFlags);
        const float radius = fastObjectVisualBoundingRadius(obj, oFlags);
        bool needMain = false;
        const bool hidden = isObbOccludedByArena(
            centre.x, centre.y, centre.z, radius, precise, planesSoA, ranges, numOcc,
            [obj, oFlags, &needMain](const LocalBoundingBoxRaw*& outLb, const float*& outWorldMat) -> bool {
                // Allow read-only finalized StaticMesh objects to run the OBB test on workers
                // without calling virtual getters or mutating shared bounds/transform caches.
                // Verified against retail RendDX9+0x1040E0 (StaticMesh::getLocalBounds -> *(this+0x30C)+0x04)
                // and PRBF2+0x31DB50 (Object::getAbsoluteTransformation -> this+0x88 when (flags&0x88000)!=0x80000).
                if ((oFlags & 0x00080000u) == 0u && g_vtableStaticMesh && g_fnObjGetAbsPos &&
                    vtblOf(obj)[0x80 / 4] == static_cast<const uint8_t*>(g_fnObjGetAbsPos) + 0x40) {
                    void* geom = objectGeometry(obj);
                    if (geom && *reinterpret_cast<void**>(geom) == g_vtableStaticMesh) {
                        const auto* lod = *reinterpret_cast<const uint8_t* const*>(
                            static_cast<const uint8_t*>(geom) + 0x30C);
                        if (lod) {
                            const auto* lb = reinterpret_cast<const LocalBoundingBoxRaw*>(lod + 0x04);
                            if (!lb->derivedDirty) {
                                outLb = lb;
                                outWorldMat = reinterpret_cast<const float*>(
                                    static_cast<const uint8_t*>(obj) + 0x88);
                                return true;
                            }
                        }
                    }
                }
                needMain = true;
                return false;
            });
        // Check hidden BEFORE needMain: a later occluder may have fully hidden the sphere.
        if (hidden) {
            const bool hasGeom = (objectGeometry(obj) != nullptr);
            const bool isCand = (oFlags & 0x00001000u) != 0;
            flags[i] = static_cast<uint8_t>(kFlagHidden | (hasGeom ? kFlagHasGeom : 0u) | (isCand ? kFlagVisDistCand : 0u));
        } else if (needMain) {
            flags[i] = kFlagNeedsMain;
        } else {
            flags[i] = 0u;
        }
    }
}

} // namespace

void reserveOccluderArenas() {
    g_flatPlanesSoA.reserve(128);
    g_flatRanges.reserve(64);
    g_buildPlanesScratch.reserve(64);
    g_hiddenCandsScratch.reserve(64);
    g_hiddenFlags.reserve(4096);
}

void resetOdOccluders() {
    g_flatPlanesSoA.clear();
    g_flatRanges.clear();
    g_lastOccRenderView = nullptr;
    g_lastOccObjectDrawer = nullptr;
}

// ---------------------------------------------------------------------------
// Flat SoA4 occluder plane arena builder (zero heap allocs per occluder)
// ---------------------------------------------------------------------------

PR_HOOK_ALIGN void __attribute__((thiscall)) hookBuildOccluders(ObjectDrawerRaw* self, VC71Vector<void*>* objects) {
    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    ++g_statBuildCalls;
    g_flatPlanesSoA.clear();
    g_flatRanges.clear();
    g_lastOccRenderView = nullptr;
    g_lastOccObjectDrawer = nullptr;

    if (!self || !self->byte60 || !self->renderView || !objects || objects->empty()) {
        if (g_logEnabled) g_ticksBuildOcc += (qpcNow() - t0);
        return;
    }

    if (!anyActiveOccluderLeaves()) {
        if (g_logEnabled) g_ticksBuildOcc += (qpcNow() - t0);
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

        // Verified against RendDX9+0x0FC120: StaticMesh occluder records vector at +0x33C/+0x340.
        int recordCount;
        if (g_vtableStaticMesh) {
            const auto* gb = static_cast<const uint8_t*>(geom);
            const uint8_t* rFirst = *reinterpret_cast<const uint8_t* const*>(gb + 0x33C);
            if (!rFirst) continue;
            const uint8_t* rLast = *reinterpret_cast<const uint8_t* const*>(gb + 0x340);
            if (rLast <= rFirst) continue;
            recordCount = static_cast<int>(static_cast<size_t>(rLast - rFirst) / 0x24u);
        } else {
            recordCount = geomOccluderRecordCount(geom);
        }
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

            for (size_t eIdx = 0; eIdx < edgeCount; ++eIdx) {
                edges[eIdx].marks[0] = 0u;
                edges[eIdx].marks[1] = 0u;
            }

            g_buildPlanesScratch.clear();

            for (size_t fIdx = 0; fIdx < faceCount; ++fIdx) {
                const StaticMeshOccluderFaceRaw& face = faces[fIdx];
                const Plane3& plane = face.plane;
                const double dist = static_cast<double>(plane.nx) * camX +
                                    static_cast<double>(plane.ny) * camY +
                                    static_cast<double>(plane.nz) * camZ +
                                    plane.d;
                uint8_t selected = 0;
                if (!(dist <= 0.0)) {
                    const double facing = -static_cast<double>(fwdX) * plane.nx -
                                          static_cast<double>(fwdY) * plane.ny -
                                          static_cast<double>(fwdZ) * plane.nz;
                    if (facing > angleThreshold) {
                        g_buildPlanesScratch.push_back(plane);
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

            if (g_buildPlanesScratch.empty()) continue;

            const Vec3* points = rec->points.first;
            if (!points) continue;
            const size_t pointCount = (rec->points.last > rec->points.first)
                ? static_cast<size_t>(rec->points.last - rec->points.first)
                : 0u;
            bool occluderValid = true;
            for (size_t eIdx = 0; eIdx < edgeCount; ++eIdx) {
                const StaticMeshOccluderEdgeRaw& edge = edges[eIdx];
                if (static_cast<uint32_t>(edge.marks[0]) + edge.marks[1] != 1u) continue;
                if (edge.points[0] >= pointCount || edge.points[1] >= pointCount) {
                    occluderValid = false;
                    break;
                }

                const Vec3& a = points[edge.points[0]];
                const Vec3& b = points[edge.points[1]];
                const double ax = static_cast<double>(a.x) - camX;
                const double ay = static_cast<double>(a.y) - camY;
                const double az = static_cast<double>(a.z) - camZ;
                const double ex = static_cast<double>(b.x) - a.x;
                const double ey = static_cast<double>(b.y) - a.y;
                const double ez = static_cast<double>(b.z) - a.z;

                Plane3 sil;
                sil.nx = static_cast<float>(ez * ay - ey * az);
                sil.ny = static_cast<float>(az * ex - ez * ax);
                sil.nz = static_cast<float>(ey * ax - ay * ex);
                if (!normalizeNormal(sil.nx, sil.ny, sil.nz)) {
                    // Reject entire occluder if a silhouette edge degenerates; dropping a single
                    // boundary plane would widen the hull and risk false culling.
                    occluderValid = false;
                    break;
                }
                if (edge.marks[0]) {
                    sil.nx = -sil.nx;
                    sil.ny = -sil.ny;
                    sil.nz = -sil.nz;
                }
                sil.d = static_cast<float>(-(static_cast<double>(sil.nx) * b.x +
                                             static_cast<double>(sil.ny) * b.y +
                                             static_cast<double>(sil.nz) * b.z));
                if (!std::isfinite(sil.d)) {
                    occluderValid = false;
                    break;
                }
                g_buildPlanesScratch.push_back(sil);
            }
            if (!occluderValid) continue;

            const uint32_t soaStart = static_cast<uint32_t>(g_flatPlanesSoA.size());
            appendPlanesSoA4(g_buildPlanesScratch.data(), g_buildPlanesScratch.size(), g_flatPlanesSoA);
            const uint32_t soaCount = static_cast<uint32_t>(g_flatPlanesSoA.size()) - soaStart;
            g_flatRanges.push_back(OccluderRange{soaStart, soaCount});
        }
    }

    if (!g_flatRanges.empty()) {
        g_lastOccRenderView = self->renderView;
        g_lastOccObjectDrawer = self;
    }
    g_statOccludersBuilt += g_flatRanges.size();
    if (g_logEnabled) g_ticksBuildOcc += (qpcNow() - t0);
}

// ---------------------------------------------------------------------------
// O(N) single-pass + Phase 2A parallel occluder culling
// ---------------------------------------------------------------------------

PR_HOOK_ALIGN void __attribute__((thiscall)) hookCullObjects(ObjectDrawerRaw* self, VC71Vector<void*>* set) {
    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    ++g_statCullCalls;
    if (!self || !set || set->empty()) return;

    const size_t numOcc = g_flatRanges.size();
    if (numOcc == 0) {
        if (g_logEnabled) g_ticksCull += (qpcNow() - t0);
        return; // Fast O(1) exit when no occluders exist this frame
    }

    void** first = set->first;
    const size_t count = set->size();
    g_statCullTested += count;

    const bool precise = self->byte68 != 0;
    const OccluderPlaneSoA4* planesSoA = g_flatPlanesSoA.data();
    const OccluderRange* ranges = g_flatRanges.data();
    const bool trackCands = g_visDistCandValid && first == g_visDistCandFirst && count == g_visDistCandSize;
    if (trackCands) g_hiddenCandsScratch.clear();

    uint32_t hiddenWithGeom = 0;
    size_t write = 0;

    if (g_mtCullPrep && g_pool && g_pool->active() && count >= 256u &&
        count * g_flatPlanesSoA.size() >= 2048u && g_hiddenFlags.ensure(count)) {
        ++g_statMtCullDispatches;
        ParallelCullCtx ctx{first, g_hiddenFlags.ptr, planesSoA, ranges, numOcc, precise};
        g_pool->parallelFor(static_cast<uint32_t>(count), 64, &cullSliceWorker, &ctx);

        const uint8_t* flags = g_hiddenFlags.ptr;
        for (size_t i = 0; i < count; ++i) {
            if (!first[i]) continue;
            uint8_t f = flags[i];
            if (f & kFlagNeedsMain) {
                bool hasGeom = false;
                bool isCand = false;
                const bool hidden = testObjectHidden(first[i], precise, planesSoA, ranges, numOcc, hasGeom, isCand);
                f = hidden
                    ? static_cast<uint8_t>(kFlagHidden | (hasGeom ? kFlagHasGeom : 0u) | (isCand ? kFlagVisDistCand : 0u))
                    : 0u;
            }
            if (f & kFlagHidden) {
                if (f & kFlagHasGeom) ++hiddenWithGeom;
                if (trackCands && (f & kFlagVisDistCand)) g_hiddenCandsScratch.push_back(first[i]);
            } else {
                first[write++] = first[i];
            }
        }
    } else {
        for (size_t i = 0; i < count; ++i) {
            void* obj = first[i];
            if (!obj) continue;
            bool hasGeom = false;
            bool isCand = false;
            if (testObjectHidden(obj, precise, planesSoA, ranges, numOcc, hasGeom, isCand)) {
                if (hasGeom) ++hiddenWithGeom;
                if (trackCands && isCand) g_hiddenCandsScratch.push_back(obj);
            } else {
                first[write++] = obj;
            }
        }
    }

    if (write != count && first == g_visDistCandFirst) {
        if (trackCands) {
            if (g_hiddenCandsScratch.size() > 8u) {
                std::sort(g_hiddenCandsScratch.begin(), g_hiddenCandsScratch.end());
            }
            filterVisDistCandidates(write, g_hiddenCandsScratch.data(), g_hiddenCandsScratch.size());
        } else {
            g_visDistCandValid = false;
        }
    }
    g_statCullHidden += (count - write);
    set->last = first + write;
    self->dword7C += hiddenWithGeom;
    if (g_logEnabled) g_ticksCull += (qpcNow() - t0);
}

// ---------------------------------------------------------------------------
// isGeometryOccluded (+0x38) & isBoundsOccluded (+0x3C) using flat SoA4 arena
// ---------------------------------------------------------------------------

PR_HOOK_ALIGN bool __attribute__((thiscall)) hookIsGeometryOccluded(ObjectDrawerRaw* self, void* geometry) {
    if (!self || !self->byte60 || !geometry || g_flatRanges.empty()) return false;

    const Mat4* transform = geomTransformation(geometry);
    if (!transform) return false;
    const float radius = geomBoundingRadius(geometry);
    const bool precise = (self->byte68 != 0);

    const bool hidden = isObbOccludedByArena(
        transform->m[12], transform->m[13], transform->m[14], radius, precise,
        g_flatPlanesSoA.data(), g_flatRanges.data(), g_flatRanges.size(),
        [geometry, transform](const LocalBoundingBoxRaw*& outLb, const float*& outWorldMat) -> bool {
            outLb = &geomLocalBounds(geometry);
            outWorldMat = transform->m;
            return true;
        });
    if (hidden) {
        ++self->dword80;
        return true;
    }
    return false;
}

PR_HOOK_ALIGN bool __attribute__((thiscall)) hookIsBoundsOccluded(ObjectDrawerRaw* self, LocalBoundingBoxRaw* bounds) {
    if (!self || !self->byte60 || !bounds || g_flatRanges.empty()) return false;

    if (bounds->derivedDirty && g_meshBoundsFinalize) {
        g_meshBoundsFinalize(bounds);
    }

    float cx, cy, cz, radius;
    if (!bounds->derivedDirty) {
        cx = bounds->centre.x;
        cy = bounds->centre.y;
        cz = bounds->centre.z;
        radius = bounds->radiusFromCentre;
    } else {
        cx = 0.5f * (bounds->minPt.x + bounds->maxPt.x);
        cy = 0.5f * (bounds->minPt.y + bounds->maxPt.y);
        cz = 0.5f * (bounds->minPt.z + bounds->maxPt.z);
        const float hx = 0.5f * (bounds->maxPt.x - bounds->minPt.x);
        const float hy = 0.5f * (bounds->maxPt.y - bounds->minPt.y);
        const float hz = 0.5f * (bounds->maxPt.z - bounds->minPt.z);
        radius = std::sqrt(hx * hx + hy * hy + hz * hz);
    }

    const bool hidden = isObbOccludedByArena(
        cx, cy, cz, radius,
        self->byte68 != 0,
        g_flatPlanesSoA.data(), g_flatRanges.data(), g_flatRanges.size(),
        [bounds](const LocalBoundingBoxRaw*& outLb, const float*& outWorldMat) -> bool {
            outLb = bounds;
            outWorldMat = nullptr;
            return true;
        });
    if (hidden) {
        ++self->dword84;
        return true;
    }
    return false;
}

} // namespace propti::od

namespace propti {

bool objectDrawerHasOccluders(void* renderView) {
    if (od::g_flatRanges.empty()) return false;
    if (!od::g_lastOccObjectDrawer || od::g_lastOccObjectDrawer->byte60 == 0) return false;
    if (renderView != nullptr && renderView != od::g_lastOccRenderView) return false;
    return true;
}

bool objectDrawerIsSphereBoxOccluded(const float worldMat[16], const float boxMin[3], const float boxMax[3], float radius) {
    const size_t numOccluders = od::g_flatRanges.size();
    if (numOccluders == 0 || !worldMat || !boxMin || !boxMax) return false;

    LocalBoundingBoxRaw lb{};
    return od::isObbOccludedByArena(
        worldMat[12], worldMat[13], worldMat[14], radius, true,
        od::g_flatPlanesSoA.data(), od::g_flatRanges.data(), numOccluders,
        [&](const LocalBoundingBoxRaw*& outLb, const float*& outWorldMat) -> bool {
            lb.minPt = {boxMin[0], boxMin[1], boxMin[2]};
            lb.maxPt = {boxMax[0], boxMax[1], boxMax[2]};
            outLb = &lb;
            outWorldMat = worldMat;
            return true;
        });
}

bool objectDrawerIsAabbOccluded(const float minPt[3], const float maxPt[3], float radius) {
    const size_t numOccluders = od::g_flatRanges.size();
    if (numOccluders == 0 || !minPt || !maxPt) return false;

    const float cx = 0.5f * (minPt[0] + maxPt[0]);
    const float cy = 0.5f * (minPt[1] + maxPt[1]);
    const float cz = 0.5f * (minPt[2] + maxPt[2]);
    LocalBoundingBoxRaw lb{};
    return od::isObbOccludedByArena(
        cx, cy, cz, radius, true,
        od::g_flatPlanesSoA.data(), od::g_flatRanges.data(), numOccluders,
        [&](const LocalBoundingBoxRaw*& outLb, const float*& outWorldMat) -> bool {
            lb.minPt = {minPt[0], minPt[1], minPt[2]};
            lb.maxPt = {maxPt[0], maxPt[1], maxPt[2]};
            outLb = &lb;
            outWorldMat = nullptr;
            return true;
        });
}

} // namespace propti
