#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <emmintrin.h>
#include <vector>

#include "pr_engine_abi.h"

namespace propti {

// ---------------------------------------------------------------------------
// Scalar math helpers (exact retail NaN / edge-case semantics)
// ---------------------------------------------------------------------------

inline float minFloat(float a, float b) noexcept {
    return (a < b) ? a : b;
}

inline float maxFloat(float a, float b) noexcept {
    return (a < b) ? b : a;
}

inline float clampFloat(float v, float lo, float hi) noexcept {
    if (v >= hi) v = hi;
    if (!(v >= lo)) v = lo;
    return v;
}

// Fast SSE floor matching frame_opt.cpp (assumes finite in-range float).
inline int32_t fastFloorInt(float x) noexcept {
    const int32_t i = _mm_cvttss_si32(_mm_set_ss(x));
    return i - (x < static_cast<float>(i) ? 1 : 0);
}

// Guarded floor matching light_mgr_opt.cpp: rejects NaN, Inf, and floats outside int32 range.
inline int32_t fastFloorIntGuarded(float v) noexcept {
    if (!(v >= -2147483648.0f && v < 2147483648.0f)) return 0;
    const int32_t i = static_cast<int32_t>(v);
    return i - (v < static_cast<float>(i) ? 1 : 0);
}

// ---------------------------------------------------------------------------
// Cache-line-aligned per-worker scratch vector
// ---------------------------------------------------------------------------

template <typename T, size_t Align = 64>
struct alignas(Align) AlignedVec {
    std::vector<T> v;
};

// ---------------------------------------------------------------------------
// SSE2 6-plane frustum tests (zero heap allocation, zero static state)
// ---------------------------------------------------------------------------

struct alignas(16) FrustumSphereSSE {
    __m128 nx0, ny0, nz0, d0; // planes 4, 5, 0, 1
    __m128 nx1, ny1, nz1, d1; // planes 2, 3, 2, 3
};
static_assert(sizeof(FrustumSphereSSE) == 128u, "FrustumSphereSSE must be 128 bytes");

struct alignas(16) FrustumSSE : FrustumSphereSSE {
    __m128 anx0, any0, anz0;  // |n| for planes 4, 5, 0, 1 (AABB test)
    __m128 anx1, any1, anz1;  // |n| for planes 2, 3, 2, 3 (AABB test)
};

inline FrustumSphereSSE buildFrustumSphereSSE(const Plane3 planes[6]) noexcept {
    FrustumSphereSSE f;
    f.nx0 = _mm_set_ps(planes[1].nx, planes[0].nx, planes[5].nx, planes[4].nx);
    f.ny0 = _mm_set_ps(planes[1].ny, planes[0].ny, planes[5].ny, planes[4].ny);
    f.nz0 = _mm_set_ps(planes[1].nz, planes[0].nz, planes[5].nz, planes[4].nz);
    f.d0  = _mm_set_ps(planes[1].d,  planes[0].d,  planes[5].d,  planes[4].d);
    f.nx1 = _mm_set_ps(planes[3].nx, planes[2].nx, planes[3].nx, planes[2].nx);
    f.ny1 = _mm_set_ps(planes[3].ny, planes[2].ny, planes[3].ny, planes[2].ny);
    f.nz1 = _mm_set_ps(planes[3].nz, planes[2].nz, planes[3].nz, planes[2].nz);
    f.d1  = _mm_set_ps(planes[3].d,  planes[2].d,  planes[3].d,  planes[2].d);
    return f;
}

inline FrustumSSE buildFrustumSSE(const Plane3 planes[6]) noexcept {
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    FrustumSSE f;
    static_cast<FrustumSphereSSE&>(f) = buildFrustumSphereSSE(planes);
    f.anx0 = _mm_and_ps(f.nx0, absMask);
    f.any0 = _mm_and_ps(f.ny0, absMask);
    f.anz0 = _mm_and_ps(f.nz0, absMask);
    f.anx1 = _mm_and_ps(f.nx1, absMask);
    f.any1 = _mm_and_ps(f.ny1, absMask);
    f.anz1 = _mm_and_ps(f.nz1, absMask);
    return f;
}

// RejectNaNAndEq == true  : uses _mm_cmpnle_ps (rejects d >= r and NaN; matches object_drawer_opt).
// RejectNaNAndEq == false : uses _mm_cmpgt_ps  (rejects d > r; matches overgrowth_opt).
template <bool RejectNaNAndEq>
inline bool frustumTestSphereSSE(const FrustumSphereSSE& f, float cx, float cy, float cz, float r) noexcept {
    const __m128 px = _mm_set1_ps(cx);
    const __m128 py = _mm_set1_ps(cy);
    const __m128 pz = _mm_set1_ps(cz);
    const __m128 rv = _mm_set1_ps(r);
    const __m128 d0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx0, px), _mm_mul_ps(f.ny0, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz0, pz), f.d0));
    if constexpr (RejectNaNAndEq) {
        if (_mm_movemask_ps(_mm_cmpnle_ps(d0, rv)) != 0) return false;
    } else {
        if (_mm_movemask_ps(_mm_cmpgt_ps(d0, rv)) != 0) return false;
    }
    const __m128 d1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx1, px), _mm_mul_ps(f.ny1, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz1, pz), f.d1));
    if constexpr (RejectNaNAndEq) {
        return _mm_movemask_ps(_mm_cmpnle_ps(d1, rv)) == 0;
    } else {
        return _mm_movemask_ps(_mm_cmpgt_ps(d1, rv)) == 0;
    }
}

// Node test returning both intersection and conservative full containment.
// RejectNaNAndEq == true  : matches object_drawer_opt (_mm_cmpnle_ps reject, d < -r fullyInside).
// RejectNaNAndEq == false : matches overgrowth_opt (_mm_cmpgt_ps reject, signbit(d + r) fullyInside).
template <bool RejectNaNAndEq>
inline bool frustumTestNodeSSE(const FrustumSphereSSE& f, float cx, float cy, float cz, float r,
                               bool& fullyInside) noexcept {
    const __m128 px = _mm_set1_ps(cx);
    const __m128 py = _mm_set1_ps(cy);
    const __m128 pz = _mm_set1_ps(cz);
    const __m128 rv = _mm_set1_ps(r);
    const __m128 d0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx0, px), _mm_mul_ps(f.ny0, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz0, pz), f.d0));
    if constexpr (RejectNaNAndEq) {
        if (_mm_movemask_ps(_mm_cmpnle_ps(d0, rv)) != 0) return false;
    } else {
        if (_mm_movemask_ps(_mm_cmpgt_ps(d0, rv)) != 0) return false;
    }
    const __m128 d1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx1, px), _mm_mul_ps(f.ny1, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz1, pz), f.d1));
    if constexpr (RejectNaNAndEq) {
        if (_mm_movemask_ps(_mm_cmpnle_ps(d1, rv)) != 0) return false;
        const __m128 negR = _mm_xor_ps(rv, _mm_set1_ps(-0.0f));
        const int inMask = _mm_movemask_ps(_mm_and_ps(_mm_cmplt_ps(d0, negR), _mm_cmplt_ps(d1, negR)));
        fullyInside = (inMask == 0xF);
    } else {
        if (_mm_movemask_ps(_mm_cmpgt_ps(d1, rv)) != 0) return false;
        const __m128 s0 = _mm_add_ps(d0, rv);
        const __m128 s1 = _mm_add_ps(d1, rv);
        fullyInside = (_mm_movemask_ps(_mm_and_ps(s0, s1)) == 0xF);
    }
    return true;
}

// AABB center+extent test matching frame_opt.cpp::frustumInsideAabbSseF.
inline bool frustumInsideAabbCenterExtentSSE(const FrustumSSE& f, float cx, float cy, float cz,
                                             float hx, float hy, float hz) noexcept {
    const __m128 px = _mm_set1_ps(cx);
    const __m128 py = _mm_set1_ps(cy);
    const __m128 pz = _mm_set1_ps(cz);
    const __m128 ex = _mm_set1_ps(hx);
    const __m128 ey = _mm_set1_ps(hy);
    const __m128 ez = _mm_set1_ps(hz);
    const __m128 d0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx0, px), _mm_mul_ps(f.ny0, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz0, pz), f.d0));
    const __m128 r0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.anx0, ex), _mm_mul_ps(f.any0, ey)),
                                 _mm_mul_ps(f.anz0, ez));
    if (_mm_movemask_ps(_mm_cmpnle_ps(d0, r0)) != 0) return false;
    const __m128 d1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx1, px), _mm_mul_ps(f.ny1, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz1, pz), f.d1));
    const __m128 r1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.anx1, ex), _mm_mul_ps(f.any1, ey)),
                                 _mm_mul_ps(f.anz1, ez));
    return _mm_movemask_ps(_mm_cmpnle_ps(d1, r1)) == 0;
}

inline bool frustumInsideAabbSSE(const FrustumSSE& f, float minX, float minY, float minZ,
                                 float maxX, float maxY, float maxZ) noexcept {
    return frustumInsideAabbCenterExtentSSE(
        f,
        (minX + maxX) * 0.5f, (minY + maxY) * 0.5f, (minZ + maxZ) * 0.5f,
        (maxX - minX) * 0.5f, (maxY - minY) * 0.5f, (maxZ - minZ) * 0.5f);
}

// ---------------------------------------------------------------------------
// O(1) OBB / AABB p-vertex frustum tests
// ---------------------------------------------------------------------------

// Returns true iff all 8 world corners of `bounds` transformed by `world` lie strictly outside `pl` (dot + d > 0).
inline bool obbOutsidePlane(const LocalBoundingBoxRaw& bounds, const Mat4& world, const Plane3& pl) noexcept {
    const float* m = world.m;
    const float nx = pl.nx, ny = pl.ny, nz = pl.nz;
    const float lx = m[0] * nx + m[1] * ny + m[2]  * nz;
    const float ly = m[4] * nx + m[5] * ny + m[6]  * nz;
    const float lz = m[8] * nx + m[9] * ny + m[10] * nz;
    const float ld = m[12] * nx + m[13] * ny + m[14] * nz + pl.d;
    const float px = (lx >= 0.0f) ? bounds.minPt.x : bounds.maxPt.x;
    const float py = (ly >= 0.0f) ? bounds.minPt.y : bounds.maxPt.y;
    const float pz = (lz >= 0.0f) ? bounds.minPt.z : bounds.maxPt.z;
    return (px * lx + py * ly + pz * lz + ld) > 0.0f;
}

// Exact O(1) OBB-vs-6-plane-frustum rejection (matches enqueue_opt.cpp::obbOutsideFrustum).
inline bool obbOutsideFrustum(const LocalBoundingBoxRaw& bounds, const Mat4& world, const Plane3 planes[6]) noexcept {
    const float lcx = (bounds.minPt.x + bounds.maxPt.x) * 0.5f;
    const float lcy = (bounds.minPt.y + bounds.maxPt.y) * 0.5f;
    const float lcz = (bounds.minPt.z + bounds.maxPt.z) * 0.5f;
    const float hx  = (bounds.maxPt.x - bounds.minPt.x) * 0.5f;
    const float hy  = (bounds.maxPt.y - bounds.minPt.y) * 0.5f;
    const float hz  = (bounds.maxPt.z - bounds.minPt.z) * 0.5f;
    if (__builtin_expect(hx < 0.0f || hy < 0.0f || hz < 0.0f, 0)) {
        for (int p = 0; p < 6; ++p) {
            if (obbOutsidePlane(bounds, world, planes[p])) return true;
        }
        return false;
    }

    const float* m = world.m;
    const float cx = m[0] * lcx + m[4] * lcy + m[8]  * lcz + m[12];
    const float cy = m[1] * lcx + m[5] * lcy + m[9]  * lcz + m[13];
    const float cz = m[2] * lcx + m[6] * lcy + m[10] * lcz + m[14];
    const float exx = m[0] * hx, exy = m[1] * hx, exz = m[2]  * hx;
    const float eyx = m[4] * hy, eyy = m[5] * hy, eyz = m[6]  * hy;
    const float ezx = m[8] * hz, ezy = m[9] * hz, ezz = m[10] * hz;

    const __m128 signMask = _mm_set1_ps(-0.0f);
    const __m128 nx = _mm_set_ps(planes[3].nx, planes[2].nx, planes[1].nx, planes[0].nx);
    const __m128 ny = _mm_set_ps(planes[3].ny, planes[2].ny, planes[1].ny, planes[0].ny);
    const __m128 nz = _mm_set_ps(planes[3].nz, planes[2].nz, planes[1].nz, planes[0].nz);
    const __m128 pd = _mm_set_ps(planes[3].d,  planes[2].d,  planes[1].d,  planes[0].d);

    const __m128 dist = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(_mm_set1_ps(cx), nx), _mm_mul_ps(_mm_set1_ps(cy), ny)),
        _mm_add_ps(_mm_mul_ps(_mm_set1_ps(cz), nz), pd));

    const __m128 rx = _mm_andnot_ps(
        signMask,
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(exx), nx), _mm_mul_ps(_mm_set1_ps(exy), ny)),
                   _mm_mul_ps(_mm_set1_ps(exz), nz)));
    const __m128 ry = _mm_andnot_ps(
        signMask,
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(eyx), nx), _mm_mul_ps(_mm_set1_ps(eyy), ny)),
                   _mm_mul_ps(_mm_set1_ps(eyz), nz)));
    const __m128 rz = _mm_andnot_ps(
        signMask,
        _mm_add_ps(_mm_add_ps(_mm_mul_ps(_mm_set1_ps(ezx), nx), _mm_mul_ps(_mm_set1_ps(ezy), ny)),
                   _mm_mul_ps(_mm_set1_ps(ezz), nz)));
    const __m128 proj = _mm_add_ps(_mm_add_ps(rx, ry), rz);
    if (_mm_movemask_ps(_mm_cmpgt_ps(dist, proj)) != 0) return true;

    for (int p = 4; p < 6; ++p) {
        const Plane3& pl = planes[p];
        const float d = cx * pl.nx + cy * pl.ny + cz * pl.nz + pl.d;
        const float px = exx * pl.nx + exy * pl.ny + exz * pl.nz;
        const float py = eyx * pl.nx + eyy * pl.ny + eyz * pl.nz;
        const float pz = ezx * pl.nx + ezy * pl.ny + ezz * pl.nz;
        const float r = (px < 0.0f ? -px : px) + (py < 0.0f ? -py : py) + (pz < 0.0f ? -pz : pz);
        if (d > r) return true;
    }
    return false;
}

// Exact O(1) local-space p-vertex test for mask = 5 (planes 0 and 2), matching overgrowth_opt.cpp.
inline bool obbIntersectsFrustumMask5(const LocalBoundingBoxRaw& bounds, const Plane3 planes[6],
                                      const Mat4& world) noexcept {
    if (obbOutsidePlane(bounds, world, planes[0])) return false;
    if (obbOutsidePlane(bounds, world, planes[2])) return false;
    return true;
}

// Exact world-space p-vertex test using FrustumRaw::pVertexIndex.
// Mask5 == false : tests all 6 planes (matches overgrowth_opt.cpp::boxIntersectsFrustumAll6).
// Mask5 == true  : tests planes 0 and 2 only (bitmask 0x5).
template <bool Mask5 = false>
inline bool aabbIntersectsFrustum(const LocalBoundingBoxRaw& b, const FrustumRaw& f) noexcept {
    if constexpr (Mask5) {
        for (int i : {0, 2}) {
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
    } else {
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
}

// ---------------------------------------------------------------------------
// 4-pass 8-bit LSD radix sort on 8-byte { uint32_t key; T* ptr; } entries
// ---------------------------------------------------------------------------

template <typename T>
struct KeyPtrEntry {
    uint32_t key;
    T* ptr;
};
static_assert(sizeof(KeyPtrEntry<void>) == 2 * sizeof(void*), "KeyPtrEntry must have no tail padding");

// Sorts entries[0..n) ascending by .key using tmp[0..n) as scratch when n >= radixCutoff.
// Zero heap allocations. Returns the pointer (entries or tmp) holding the sorted output.
template <typename T>
[[nodiscard]] inline KeyPtrEntry<T>* radixSortKeyPtr(KeyPtrEntry<T>* entries,
                                                     KeyPtrEntry<T>* tmp,
                                                     size_t n,
                                                     size_t radixCutoff = 128u) {
    if (n <= 1u) return entries;
    if (n < radixCutoff || !tmp) {
        std::sort(entries, entries + n, [](const KeyPtrEntry<T>& a, const KeyPtrEntry<T>& b) {
            return a.key < b.key;
        });
        return entries;
    }

    KeyPtrEntry<T>* src = entries;
    KeyPtrEntry<T>* dst = tmp;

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
            const uint32_t c = h[b];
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
    return src;
}

} // namespace propti
