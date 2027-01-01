#include "overgrowth_internal.h"

#include <cmath>
#include <cstring>

#include "pr_patch.h"

namespace propti::og {

FnAtlasLookup g_atlasLookup = nullptr;
FnStrCtorCstr* g_iatStrCtorCstr = nullptr;
FnStrDtor* g_iatStrDtor = nullptr;
uint32_t g_geomFailStage = 0;
std::vector<OgCachedLodGeom> g_cachedLodGeoms;

namespace {
struct OgCachedLodGeomKey {
    const void* self = nullptr;
    const void* geomsFirst = nullptr;
    void* lodTmpl = nullptr;
};
std::vector<OgCachedLodGeomKey> g_cachedLodGeomKeys;
} // namespace

// Resolve per-(geometryIndex, submesh) atlas UV rect & batch index ONCE per map load,
// using RendDX9's own MSVCP71 std::string ctor/dtor and TextureAtlas::getRect (0x10015910).
const OgCachedLodGeom* ensureCachedLodGeom(const OverGrowthRaw* self, int32_t gIdx) {
    const uint32_t typeCount = static_cast<uint32_t>(self->geometries.size());
    if (static_cast<uint32_t>(gIdx) >= typeCount) return nullptr;
    if (g_cachedLodGeoms.size() < typeCount) {
        g_cachedLodGeoms.resize(typeCount);
    }
    if (g_cachedLodGeomKeys.size() < typeCount) {
        g_cachedLodGeomKeys.resize(typeCount);
    }
    OgCachedLodGeom& cache = g_cachedLodGeoms[gIdx];
    OgCachedLodGeomKey& key = g_cachedLodGeomKeys[gIdx];
    void* lodGeom = self->geometries.first[gIdx].lod.geometry;
    void* atlas = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(self) + 0xFC);

    if (!lodGeom || !g_atlasLookup || !g_iatStrCtorCstr || !g_iatStrDtor) {
        cache.lodGeom = lodGeom;
        cache.atlas = atlas;
        cache.resolved = true;
        cache.valid = false;
        cache.submeshes.clear();
        key = OgCachedLodGeomKey{self, self->geometries.first, nullptr};
        g_geomFailStage = 1;
        return nullptr;
    }

    using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
    void* lodTmpl = reinterpret_cast<FnGetPtr>(vtblOf(lodGeom)[0x38 / 4])(lodGeom);

    if (cache.resolved && cache.lodGeom == lodGeom && cache.atlas == atlas &&
        key.self == self && key.geomsFirst == self->geometries.first && key.lodTmpl == lodTmpl) {
        return cache.valid ? &cache : nullptr;
    }

    cache.lodGeom = lodGeom;
    cache.atlas = atlas;
    cache.resolved = true;
    cache.valid = false;
    cache.submeshes.clear();
    key = OgCachedLodGeomKey{self, self->geometries.first, lodTmpl};

    FnStrCtorCstr fnStrCtor = *g_iatStrCtorCstr;
    FnStrDtor fnStrDtor = *g_iatStrDtor;
    if (!fnStrCtor || !fnStrDtor) { g_geomFailStage = 2; return nullptr; }

    if (!lodTmpl) { g_geomFailStage = 3; return nullptr; }
    const auto* lgb = static_cast<const uint8_t*>(lodTmpl);
    if (!isReadable(lgb + 0xD0, 8)) { g_geomFailStage = 3; return nullptr; }
    const uint8_t* pD0 = *reinterpret_cast<const uint8_t* const*>(lgb + 0xD0);
    const uint8_t* pD0Last = *reinterpret_cast<const uint8_t* const*>(lgb + 0xD4);
    if (!pD0 || pD0Last <= pD0 || static_cast<size_t>(pD0Last - pD0) < 0x10u ||
        !isReadable(pD0 + 0x04, 8)) {
        g_geomFailStage = 4;
        return nullptr;
    }
    const uint8_t* pD4 = *reinterpret_cast<const uint8_t* const*>(pD0 + 0x04);
    const uint8_t* pD4Last = *reinterpret_cast<const uint8_t* const*>(pD0 + 0x08);
    if (!pD4 || pD4Last <= pD4 || static_cast<size_t>(pD4Last - pD4) < 0x10u ||
        !isReadable(pD4 + 0x04, 8)) {
        g_geomFailStage = 5;
        return nullptr;
    }
    const uint8_t* matFirst = *reinterpret_cast<const uint8_t* const*>(pD4 + 0x04);
    const uint8_t* matLast  = *reinterpret_cast<const uint8_t* const*>(pD4 + 0x08);
    if (!matFirst || matLast <= matFirst) { g_geomFailStage = 6; return nullptr; }

    const ptrdiff_t matBytes = matLast - matFirst;
    const size_t subCount = static_cast<size_t>(matBytes) / kStaticMeshMaterialSize;
    if (subCount == 0u || subCount > 64u) { g_geomFailStage = 7; return nullptr; }

    cache.submeshes.reserve(subCount);

    for (size_t s = 0; s < subCount; ++s) {
        const uint8_t* mat = matFirst + s * kStaticMeshMaterialSize;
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

    const int32_t maxV[2] = {batchA->maxVertCount, batchB->maxVertCount};
    const int32_t maxI[2] = {batchA->maxIdxCount, batchB->maxIdxCount};
    if (maxV[0] < 0 || maxV[1] < 0 || maxI[0] < 0 || maxI[1] < 0) {
        rj.overflowed = 1u;
        return;
    }

    const auto& newInsts = rj.job->newInsts;

    // Pre-pass: validate geometry indices and accumulate exact vertex/index counts
    // so output buffers resize once outside the per-instance loop.
    size_t sumV[2] = {0u, 0u};
    size_t sumI[2] = {0u, 0u};
    for (const OverGrowthInstanceRaw* inst : newInsts) {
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
        for (const OgCachedSubmesh& sm : lg.submeshes) {
            const uint8_t b = sm.batchIdx;
            if (static_cast<size_t>(sm.vertCount) > static_cast<size_t>(maxV[b]) - sumV[b] ||
                static_cast<size_t>(sm.idxCount) > static_cast<size_t>(maxI[b]) - sumI[b] ||
                (sm.idxCount > 0 && sumV[b] + static_cast<size_t>(sm.vertCount) > 65536u)) {
                rj.overflowed = 1u;
                return;
            }
            sumV[b] += static_cast<size_t>(sm.vertCount);
            sumI[b] += static_cast<size_t>(sm.idxCount);
        }
    }

    rj.verts[0].resize(sumV[0]);
    rj.verts[1].resize(sumV[1]);
    rj.idxs[0].resize(sumI[0]);
    rj.idxs[1].resize(sumI[1]);

    const float ox = rj.origin.x;
    const float oy = rj.origin.y;
    const float oz = rj.origin.z;
    constexpr float kPosScale = 109.22333526611328f;
    constexpr float kUvScale = 32767.0f;
    constexpr float kNormScale = 127.5f;
    const __m128 vPosScale = _mm_set1_ps(kPosScale);
    const __m128 vUvScale = _mm_set1_ps(kUvScale);
    const __m128 vNormScale = _mm_set1_ps(kNormScale);
    const __m128 vOne = _mm_set1_ps(1.0f);
    const __m128 vNegOne = _mm_set1_ps(-1.0f);
    const __m128 vHalf = _mm_set1_ps(0.5f);
    const __m128 vOneHalf = _mm_set1_ps(1.5f);
    const __m128 vEps = _mm_set1_ps(1.0e-12f);
    const __m128i vMaskFF = _mm_set1_epi32(0xFF);

    size_t curV[2] = {0u, 0u};
    size_t curI[2] = {0u, 0u};
    OgPackedVert* vBase[2] = {rj.verts[0].data(), rj.verts[1].data()};
    uint16_t* iBase[2] = {rj.idxs[0].data(), rj.idxs[1].data()};

    for (const OverGrowthInstanceRaw* inst : newInsts) {
        const OgCachedLodGeom& lg = lodGeoms[static_cast<uint32_t>(inst->geometryIndex)];

        // Scaled 3x3 basis + translation (matches 0x10077FA0)
        const float* srcM = inst->transform.m;
        const float sc = inst->scale;
        const float m00 = srcM[0] * sc, m01 = srcM[1] * sc, m02 = srcM[2] * sc;
        const float m10 = srcM[4] * sc, m11 = srcM[5] * sc, m12 = srcM[6] * sc;
        const float m20 = srcM[8] * sc, m21 = srcM[9] * sc, m22 = srcM[10] * sc;
        const float rtx = srcM[12] - ox;
        const float rty = srcM[13] - oy;
        const float rtz = srcM[14] - oz;
        const int16_t shadowI16 = truncToI16(inst->shadow * kUvScale);

        const __m128 vM00 = _mm_set1_ps(m00), vM01 = _mm_set1_ps(m01), vM02 = _mm_set1_ps(m02);
        const __m128 vM10 = _mm_set1_ps(m10), vM11 = _mm_set1_ps(m11), vM12 = _mm_set1_ps(m12);
        const __m128 vM20 = _mm_set1_ps(m20), vM21 = _mm_set1_ps(m21), vM22 = _mm_set1_ps(m22);
        const __m128 vTx = _mm_set1_ps(rtx), vTy = _mm_set1_ps(rty), vTz = _mm_set1_ps(rtz);
        const __m128i vShadowI32 = _mm_set1_epi32(shadowI16);

        for (const OgCachedSubmesh& sm : lg.submeshes) {
            const uint8_t b = sm.batchIdx;
            const size_t baseV = curV[b];
            const size_t baseI = curI[b];

            if (sm.vertCount > 0) {
                OgPackedVert* dst = vBase[b] + baseV;
                const float* src = sm.verts;
                const float a0 = sm.atlas[0], a1 = sm.atlas[1], a2 = sm.atlas[2], a3 = sm.atlas[3];
                const __m128 vA0 = _mm_set1_ps(a0), vA1 = _mm_set1_ps(a1);
                const __m128 vA2 = _mm_set1_ps(a2), vA3 = _mm_set1_ps(a3);

                int32_t v = 0;
                for (; v + 4 <= sm.vertCount; v += 4, src += 32) {
                    __m128 px = _mm_loadu_ps(src + 0);
                    __m128 py = _mm_loadu_ps(src + 8);
                    __m128 pz = _mm_loadu_ps(src + 16);
                    __m128 nx = _mm_loadu_ps(src + 24);
                    _MM_TRANSPOSE4_PS(px, py, pz, nx);

                    __m128 ny = _mm_loadu_ps(src + 4);
                    __m128 nz = _mm_loadu_ps(src + 12);
                    __m128 su = _mm_loadu_ps(src + 20);
                    __m128 sv = _mm_loadu_ps(src + 28);
                    _MM_TRANSPOSE4_PS(ny, nz, su, sv);

                    const __m128 wx = _mm_mul_ps(
                        _mm_add_ps(_mm_add_ps(_mm_mul_ps(px, vM00), _mm_mul_ps(py, vM10)),
                                   _mm_add_ps(_mm_mul_ps(pz, vM20), vTx)),
                        vPosScale);
                    const __m128 wy = _mm_mul_ps(
                        _mm_add_ps(_mm_add_ps(_mm_mul_ps(px, vM01), _mm_mul_ps(py, vM11)),
                                   _mm_add_ps(_mm_mul_ps(pz, vM21), vTy)),
                        vPosScale);
                    const __m128 wz = _mm_mul_ps(
                        _mm_add_ps(_mm_add_ps(_mm_mul_ps(px, vM02), _mm_mul_ps(py, vM12)),
                                   _mm_add_ps(_mm_mul_ps(pz, vM22), vTz)),
                        vPosScale);

                    // Order max(-1) before min(+1) so NaN clamps to -1, matching clampFloat().
                    su = _mm_min_ps(_mm_max_ps(su, vNegOne), vOne);
                    sv = _mm_min_ps(_mm_max_ps(sv, vNegOne), vOne);
                    const __m128 u = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(su, vA0), vA2), vUvScale);
                    const __m128 vCoord = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(sv, vA1), vA3), vUvScale);

                    __m128 wnx = _mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, vM00), _mm_mul_ps(ny, vM10)),
                                            _mm_mul_ps(nz, vM20));
                    __m128 wny = _mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, vM01), _mm_mul_ps(ny, vM11)),
                                            _mm_mul_ps(nz, vM21));
                    __m128 wnz = _mm_add_ps(_mm_add_ps(_mm_mul_ps(nx, vM02), _mm_mul_ps(ny, vM12)),
                                            _mm_mul_ps(nz, vM22));
                    const __m128 nLenSq = _mm_add_ps(
                        _mm_add_ps(_mm_mul_ps(wnx, wnx), _mm_mul_ps(wny, wny)),
                        _mm_mul_ps(wnz, wnz));
                    const __m128 validMask = _mm_cmpgt_ps(nLenSq, vEps);
                    const __m128 safeLenSq = _mm_or_ps(_mm_and_ps(validMask, nLenSq),
                                                       _mm_andnot_ps(validMask, vOne));
                    const __m128 r0 = _mm_rsqrt_ps(safeLenSq);
                    const __m128 nr = _mm_mul_ps(
                        r0, _mm_sub_ps(vOneHalf, _mm_mul_ps(_mm_mul_ps(vHalf, safeLenSq),
                                                            _mm_mul_ps(r0, r0))));
                    const __m128 invLen = _mm_or_ps(_mm_and_ps(validMask, nr),
                                                    _mm_andnot_ps(validMask, vOne));
                    wnx = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(wnx, invLen), vOne), vNormScale);
                    wny = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(wny, invLen), vOne), vNormScale);
                    wnz = _mm_mul_ps(_mm_add_ps(_mm_mul_ps(wnz, invLen), vOne), vNormScale);

                    const __m128i ipx = _mm_cvttps_epi32(wx);
                    const __m128i ipy = _mm_cvttps_epi32(wy);
                    const __m128i ipz = _mm_cvttps_epi32(wz);
                    const __m128i inx = _mm_cvttps_epi32(wnx);
                    const __m128i iny = _mm_cvttps_epi32(wny);
                    const __m128i inz = _mm_cvttps_epi32(wnz);
                    const __m128i iu  = _mm_cvttps_epi32(u);
                    const __m128i iv  = _mm_cvttps_epi32(vCoord);

                    const __m128i pxy16 = _mm_packs_epi32(ipx, ipy);
                    const __m128i d0 = _mm_unpacklo_epi16(pxy16, _mm_srli_si128(pxy16, 8));

                    const __m128i pzs16 = _mm_packs_epi32(ipz, vShadowI32);
                    const __m128i d1 = _mm_unpacklo_epi16(pzs16, _mm_srli_si128(pzs16, 8));

                    const __m128i d2 = _mm_or_si128(
                        _mm_or_si128(_mm_and_si128(inz, vMaskFF),
                                     _mm_slli_epi32(_mm_and_si128(iny, vMaskFF), 8)),
                        _mm_slli_epi32(_mm_and_si128(inx, vMaskFF), 16));

                    const __m128i uv16 = _mm_packs_epi32(iu, iv);
                    const __m128i d3 = _mm_unpacklo_epi16(uv16, _mm_srli_si128(uv16, 8));

                    const __m128i t0 = _mm_unpacklo_epi32(d0, d1);
                    const __m128i t1 = _mm_unpackhi_epi32(d0, d1);
                    const __m128i t2 = _mm_unpacklo_epi32(d2, d3);
                    const __m128i t3 = _mm_unpackhi_epi32(d2, d3);
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + v + 0), _mm_unpacklo_epi64(t0, t2));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + v + 1), _mm_unpackhi_epi64(t0, t2));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + v + 2), _mm_unpacklo_epi64(t1, t3));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + v + 3), _mm_unpackhi_epi64(t1, t3));
                }

                for (; v < sm.vertCount; ++v, src += 8) {
                    const float px = src[0], py = src[1], pz = src[2];
                    const float wx = px * m00 + py * m10 + pz * m20 + rtx;
                    const float wy = px * m01 + py * m11 + pz * m21 + rty;
                    const float wz = px * m02 + py * m12 + pz * m22 + rtz;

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
                curV[b] = baseV + static_cast<size_t>(sm.vertCount);
            }

            if (sm.idxCount > 0) {
                uint16_t* dstI = iBase[b] + baseI;
                const uint16_t* srcI = sm.indices;
                const uint16_t vOff = static_cast<uint16_t>(baseV);
                const __m128i vOffVec = _mm_set1_epi16(static_cast<int16_t>(vOff));
                int32_t k = 0;
                for (; k + 8 <= sm.idxCount; k += 8) {
                    const __m128i idx8 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(srcI + k));
                    _mm_storeu_si128(reinterpret_cast<__m128i*>(dstI + k), _mm_add_epi16(idx8, vOffVec));
                }
                for (; k < sm.idxCount; ++k) {
                    dstI[k] = static_cast<uint16_t>(srcI[k] + vOff);
                }
                curI[b] = baseI + static_cast<size_t>(sm.idxCount);
            }
        }
    }
}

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
    if (!batch->vb || !batch->ib || batch->isLocked) return false;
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

    const int32_t vbHr = vbLock(batch->vb, 0u, vBytes, &vbDst, 0u);
    if (vbHr < 0 || !vbDst) {
        if (vbHr >= 0) vbUnlock(batch->vb);
        return false;
    }
    const int32_t ibHr = ibLock(batch->ib, 0u, iBytes, &ibDst, 0u);
    if (ibHr < 0 || !ibDst) {
        if (ibHr >= 0) ibUnlock(batch->ib);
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

// Exact read-only diff against cell->lowLodInsts to avoid retail updateCellLowLod's
// per-instance virtual call + x87 fdivp when membership and flags are unchanged.
// When outNewInsts is provided and a mismatch is found, populates *outNewInsts in the
// same single pass so the main thread never recomputes drawRadSq / distSq / inClose.
bool cellLowLodMatchesExact(const OverGrowthCellRaw* cell,
                            const OverGrowthPatchRaw* patch,
                            const Vec3& camPos,
                            const std::vector<TypeCullMeta>& typeMeta,
                            std::vector<OverGrowthInstanceRaw*>* outNewInsts,
                            uint8_t* outInvalidGeom,
                            float* outMinMargin) {
    if (outInvalidGeom) *outInvalidGeom = 0u;
    if (outMinMargin) *outMinMargin = 0.0f;

    OverGrowthInstanceRaw* instBeg = patch->instances.first;
    OverGrowthInstanceRaw* instEnd = patch->instances.last;
    const size_t patchInstCount = instBeg ? static_cast<size_t>(instEnd - instBeg) : 0;

    OverGrowthInstanceRaw* const* lowBeg = cell->lowLodInsts.first;
    const size_t lowSize = cell->lowLodInsts.size();
    const uint32_t typeCount = static_cast<uint32_t>(typeMeta.size());

    size_t idx = 0;
    bool matched = true;
    float minMargin = 1.0e30f;
    for (size_t i = 0; i < patchInstCount; ++i) {
        if (i + 4 < patchInstCount) {
            const char* pf = reinterpret_cast<const char*>(&instBeg[i + 4]);
            _mm_prefetch(pf, _MM_HINT_T0);
            _mm_prefetch(pf + 64, _MM_HINT_T0);
        }
        OverGrowthInstanceRaw* inst = &instBeg[i];
        const uint32_t gIdx = static_cast<uint32_t>(inst->geometryIndex);
        if (gIdx >= typeCount) {
            if (outInvalidGeom) *outInvalidGeom = 1u;
            if (outNewInsts) outNewInsts->clear();
            return false;
        }
        const TypeCullMeta& tm = typeMeta[gIdx];
        float distSq = 0.0f, drawRadSq = 0.0f;
        const bool inClose = evalInstanceCloseDist(inst, tm, camPos, distSq, drawRadSq);
        if (matched && outMinMargin) {
            const float absDrawRad = std::fabs(tm.cullRadiusScale * inst->cullRadius + tm.extraDist);
            const float band = minMargin + 1e-4f;
            const float lo = (absDrawRad > band) ? (absDrawRad - band) : 0.0f;
            const float hi = absDrawRad + band;
            if (distSq >= lo * lo && distSq <= hi * hi) {
                const float margin = std::fabs(std::sqrt(distSq) - absDrawRad);
                if (margin < minMargin) minMargin = margin;
            }
        }

        if (matched) {
            if (idx < lowSize) {
                if (inClose) {
                    if (lowBeg[idx] == inst) {
                        if (!outNewInsts) return false;
                        matched = false;
                        outNewInsts->clear();
                        if (outNewInsts->capacity() < patchInstCount) {
                            outNewInsts->reserve(patchInstCount);
                        }
                        if (idx > 0u) outNewInsts->insert(outNewInsts->end(), lowBeg, lowBeg + idx);
                    }
                } else {
                    if (lowBeg[idx] != inst) {
                        if (!outNewInsts) return false;
                        matched = false;
                        outNewInsts->clear();
                        if (outNewInsts->capacity() < patchInstCount) {
                            outNewInsts->reserve(patchInstCount);
                        }
                        if (idx > 0u) outNewInsts->insert(outNewInsts->end(), lowBeg, lowBeg + idx);
                        outNewInsts->push_back(inst);
                    } else {
                        ++idx;
                    }
                }
            } else {
                if (!inClose) {
                    if (!outNewInsts) return false;
                    matched = false;
                    outNewInsts->clear();
                    if (outNewInsts->capacity() < patchInstCount) {
                        outNewInsts->reserve(patchInstCount);
                    }
                    if (idx > 0u) outNewInsts->insert(outNewInsts->end(), lowBeg, lowBeg + idx);
                    outNewInsts->push_back(inst);
                }
            }
        } else {
            if (!inClose) {
                outNewInsts->push_back(inst);
            }
        }
    }

    if (!matched) {
        return false;
    }

    const uint8_t expHasClose = (patchInstCount != lowSize) ? 1u : 0u;
    const uint8_t expEmpty = (lowSize == 0 || patchInstCount == 0) ? 1u : 0u;
    if (idx == lowSize && cell->hasCloseOverride == expHasClose && cell->empty == expEmpty) {
        if (outMinMargin) *outMinMargin = minMargin;
        return true;
    }
    if (outNewInsts) {
        if (idx > 0u) {
            outNewInsts->assign(lowBeg, lowBeg + idx);
        } else {
            outNewInsts->clear();
        }
    }
    return false;
}

static void buildLowLodInstsForChangedPatch(LowLodJob& job,
                                            const Vec3& camPos,
                                            const std::vector<TypeCullMeta>& typeMeta) {
    job.needsRebuild = 1u;
    job.invalidGeom = 0u;
    job.newInsts.clear();

    OverGrowthInstanceRaw* instBeg = job.patch->instances.first;
    const size_t patchInstCount = instBeg ? static_cast<size_t>(job.patch->instances.last - instBeg) : 0u;
    if (patchInstCount == 0u) return;

    const uint32_t typeCount = static_cast<uint32_t>(typeMeta.size());
    if (job.newInsts.capacity() < patchInstCount) {
        job.newInsts.reserve(patchInstCount);
    }
    for (size_t i = 0; i < patchInstCount; ++i) {
        if (i + 4 < patchInstCount) {
            const char* pf = reinterpret_cast<const char*>(&instBeg[i + 4]);
            _mm_prefetch(pf, _MM_HINT_T0);
            _mm_prefetch(pf + 64, _MM_HINT_T0);
        }
        OverGrowthInstanceRaw* inst = &instBeg[i];
        const uint32_t gIdx = static_cast<uint32_t>(inst->geometryIndex);
        if (gIdx >= typeCount) {
            job.invalidGeom = 1u;
            job.newInsts.clear();
            return;
        }
        if (!isInstanceInClose(inst, typeMeta[gIdx], camPos)) {
            job.newInsts.push_back(inst);
        }
    }
}

void lowLodEvalWorkerSlice(uint32_t begin, uint32_t end, uint32_t /*workerIdx*/, void* rawCtx) {
    auto* ctx = static_cast<LowLodCtx*>(rawCtx);
    LowLodJob* jobs = ctx->jobs;
    const Vec3 camPos = ctx->camPos;
    const std::vector<TypeCullMeta>& typeMeta = *ctx->typeMeta;
    for (uint32_t i = begin; i < end; ++i) {
        LowLodJob& job = jobs[i];
        if (job.patchChanged) {
            job.minMargin = 0.0f;
            buildLowLodInstsForChangedPatch(job, camPos, typeMeta);
        } else {
            job.invalidGeom = 0u;
            float margin = 0.0f;
            job.needsRebuild = cellLowLodMatchesExact(
                job.cell, job.patch, camPos, typeMeta, &job.newInsts, &job.invalidGeom, &margin) ? 0u : 1u;
            job.minMargin = job.needsRebuild ? 0.0f : margin;
        }
    }
}

void resetLowLodCaches() {
    g_cachedLodGeoms.clear();
    g_cachedLodGeomKeys.clear();
}

} // namespace propti::og
