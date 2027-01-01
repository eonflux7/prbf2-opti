#include "light_mgr_opt.h"

#include <d3d9.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <string>
#include <vector>

#include "pr_math_sse.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"

namespace propti {

bool g_lightMgrAttached = false;

namespace {

using FnGatherLightsForGeometry = void (__attribute__((thiscall)) *)(
    void* self,
    void* geometry,
    VC71Vector<void*>* out,
    uint32_t maxLights,
    uint32_t required,
    uint32_t forbidden,
    int occlusionTest);

using FnGatherLightsForSphere = void (__attribute__((thiscall)) *)(
    void* self,
    const float* pos,
    float radius,
    VC71Vector<void*>* out,
    uint32_t maxLights,
    uint32_t required,
    uint32_t forbidden,
    int occlusionTest);

using FnLightMgrUpdate = void (__attribute__((thiscall)) *)(void* self, double time);

using FnSampleShadowMap = float (__attribute__((thiscall)) *)(void* self, float x, float z);

uint8_t* g_rendBase = nullptr;
bool g_enabled = false;
bool g_vtblMismatchLogged = false;
bool g_updateAttached = false;
bool g_sphereAttached = false;
bool g_gatherAttached = false;
bool g_shadowAttached = false;
bool g_shadowIOAttached = false;
bool g_ugRadFixed = false;
bool g_ugColorPassPatched = false;
uint8_t* g_ugStubPage = nullptr;
size_t   g_ugStubUsed = 0;
LogFn g_logFn = nullptr;
FnLightMgrUpdate g_origUpdate = nullptr;
FnGatherLightsForSphere g_origGatherSphere = nullptr;
FnGatherLightsForGeometry g_origGather = nullptr;
FnSampleShadowMap g_origSampleShadow = nullptr;
FnSampleShadowMap g_origSampleShadowIO = nullptr;

bool g_logEnabled = false;
bool g_profileEnabled = false;
uint64_t g_statSphereFastSkips = 0;
uint64_t g_statSpherePrefilterSkips = 0;
uint64_t g_statSphereFullCalls = 0;
uint64_t g_statFastSkips = 0;
uint64_t g_statGeomPrefilterSkips = 0;
uint64_t g_statFullCalls = 0;
uint64_t g_statUgDirectCells = 0;
uint64_t g_statUgEffectCells = 0;
uint64_t g_statUgFrames = 0;
alignas(64) std::atomic<uint32_t> g_statSampleShadowCalls{0};
alignas(64) std::atomic<uint32_t> g_statSampleShadowIOCalls{0};

// 100% lossless bounding-sphere + immutable template-flag pre-filter over LightManager::visibleLights,
// stored as 4-wide SoA4 blocks and rebuilt on every LightManager::update (+0x10) call.
// Avoids allocating temp vectors, sorting, and running ObjectManager::testRay when zero visible
// lights overlap the queried sphere/geometry and satisfy required/forbidden masks.
constexpr size_t kMaxCachedVisLights = 64u;
constexpr size_t kMaxVisLightBlocks = kMaxCachedVisLights / 4u;
static_assert((kMaxCachedVisLights % 4u) == 0u, "kMaxCachedVisLights must be a multiple of 4");

struct alignas(16) VisLightBlock4 {
    float x[4];
    float y[4];
    float z[4];
    float r[4];
    uint32_t flags[4];
};
static_assert(sizeof(VisLightBlock4) == 80, "VisLightBlock4 must be 80 bytes");

// Flag bits verified against retail RendDX9+0x0F1C10 (lightMatchesMask).
// Dynamic enabled/disabled bits (0x1/0x2) are excluded so mid-frame setEnabled() toggles
// cannot cause a false negative; all cached bits come from immutable LightSourceTemplate getters.
constexpr uint32_t kLightFlagSimpleMask = 0x1C0FCu; // bits 2..7, 14..16
constexpr uint32_t kLightFlagTypeMask   = 0x03C00u; // bits 10..13 (type 0..3 OR mask)
constexpr uint32_t kLightFlagValidBit   = 0x80000000u; // 0 on padded trailing lanes

VisLightBlock4 g_visLightBlocks[kMaxVisLightBlocks]{};
size_t g_cacheCount = 0u;
size_t g_cacheBlockCount = 0u;
bool g_cacheValid = false;
void* g_cacheMgr = nullptr;
void* const* g_cacheFirst = nullptr;
void* const* g_cacheLast = nullptr;
void* g_cacheFirstLight = nullptr;
void* g_cacheLastLight = nullptr;

inline void clearVisLightCache() noexcept {
    g_cacheValid = false;
    g_cacheCount = 0u;
    g_cacheBlockCount = 0u;
    g_cacheMgr = nullptr;
    g_cacheFirst = nullptr;
    g_cacheLast = nullptr;
    g_cacheFirstLight = nullptr;
    g_cacheLastLight = nullptr;
}

inline bool rebuildVisLightCache(void* mgr, const VC71Vector<void*>* visLights) {
    clearVisLightCache();
    if (!mgr || !visLights || !visLights->first || visLights->last <= visLights->first) return false;
    const size_t count = static_cast<size_t>(visLights->last - visLights->first);
    if (count == 0u || count > kMaxCachedVisLights) return false;

    using FnGetFloat = float (__attribute__((thiscall)) *)(void*);
    using FnGetVec3Ptr = const Vec3* (__attribute__((thiscall)) *)(void*);
    using FnGetBool = uint8_t (__attribute__((thiscall)) *)(void*);
    using FnGetInt = int (__attribute__((thiscall)) *)(void*);

    for (size_t i = 0u; i < count; ++i) {
        void* light = visLights->first[i];
        if (!light) return false;
        void** vtbl = *reinterpret_cast<void***>(light);
        if (!vtbl) return false;
        void* tpl = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(light) + 0x144);
        if (!tpl) return false;
        void** tvtbl = *reinterpret_cast<void***>(tpl);
        if (!tvtbl) return false;

        const float r = reinterpret_cast<FnGetFloat>(vtbl[0x90 / 4])(light);
        const Vec3* p = reinterpret_cast<FnGetVec3Ptr>(vtbl[0x68 / 4])(light);
        if (!p || !std::isfinite(r) || r < 0.0f ||
            !std::isfinite(p->x) || !std::isfinite(p->y) || !std::isfinite(p->z)) {
            return false;
        }

        uint32_t flags = kLightFlagValidBit;
        flags |= reinterpret_cast<FnGetBool>(tvtbl[0xF0 / 4])(tpl) ? 0x0008u : 0x0004u;
        if (reinterpret_cast<FnGetBool>(tvtbl[0xF8 / 4])(tpl))  flags |= 0x0010u;
        if (reinterpret_cast<FnGetBool>(tvtbl[0x100 / 4])(tpl)) flags |= 0x0020u;
        if (reinterpret_cast<FnGetBool>(tvtbl[0x110 / 4])(tpl)) flags |= 0x0040u;
        if (reinterpret_cast<FnGetBool>(tvtbl[0x108 / 4])(tpl)) flags |= 0x0080u;
        const int ltype = reinterpret_cast<FnGetInt>(tvtbl[0xE8 / 4])(tpl);
        if (ltype < 0 || ltype > 3) return false;
        flags |= (1u << (10 + ltype));
        if (reinterpret_cast<FnGetBool>(tvtbl[0x128 / 4])(tpl)) flags |= 0x4000u;
        if (reinterpret_cast<FnGetBool>(tvtbl[0x130 / 4])(tpl)) flags |= 0x8000u;
        if (reinterpret_cast<FnGetBool>(tvtbl[0x138 / 4])(tpl)) flags |= 0x10000u;

        VisLightBlock4& blk = g_visLightBlocks[i >> 2];
        const size_t lane = i & 3u;
        blk.x[lane] = p->x;
        blk.y[lane] = p->y;
        blk.z[lane] = p->z;
        blk.r[lane] = r;
        blk.flags[lane] = flags;
    }

    const size_t blockCount = (count + 3u) >> 2;
    const size_t rem = count & 3u;
    if (rem != 0u) {
        VisLightBlock4& tail = g_visLightBlocks[blockCount - 1u];
        for (size_t lane = rem; lane < 4u; ++lane) {
            tail.x[lane] = 0.0f;
            tail.y[lane] = 0.0f;
            tail.z[lane] = 0.0f;
            tail.r[lane] = -1e30f;
            tail.flags[lane] = 0u;
        }
    }

    g_cacheMgr = mgr;
    g_cacheCount = count;
    g_cacheBlockCount = blockCount;
    g_cacheFirst = visLights->first;
    g_cacheLast = visLights->last;
    g_cacheFirstLight = visLights->first[0];
    g_cacheLastLight = visLights->first[count - 1u];
    g_cacheValid = true;
    return true;
}

inline bool isVisLightCacheFresh(void* mgr, const VC71Vector<void*>* visLights) noexcept {
    if (!g_updateAttached || !g_cacheValid || !mgr || mgr != g_cacheMgr) return false;
    if (!visLights || !visLights->first || visLights->last <= visLights->first) return false;
    const size_t count = static_cast<size_t>(visLights->last - visLights->first);
    return count == g_cacheCount &&
           visLights->first == g_cacheFirst &&
           visLights->last == g_cacheLast &&
           visLights->first[0] == g_cacheFirstLight &&
           visLights->first[count - 1u] == g_cacheLastLight;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookLightMgrUpdate(void* self, double time) {
    clearVisLightCache();
    if (g_origUpdate) {
        g_origUpdate(self, time);
    }
    if (self) {
        const auto* visLights = reinterpret_cast<const VC71Vector<void*>*>(
            static_cast<const uint8_t*>(self) + proffsets::renddx9::kLightMgr_VisibleLightsOff);
        rebuildVisLightCache(self, visLights);
    }
}

inline bool anyVisLightMatchesSse4(float px, float py, float pz, float radius,
                                   uint32_t required, uint32_t forbidden) noexcept {
    if (!(radius >= 0.0f) || !std::isfinite(px) || !std::isfinite(py) || !std::isfinite(pz)) {
        return true; // fall back conservatively on NaN/negative radius
    }
    const uint32_t reqSimple = required & kLightFlagSimpleMask;
    const uint32_t forbSimple = forbidden & kLightFlagSimpleMask;
    if ((reqSimple & forbSimple) != 0u) {
        return false;
    }
    const uint32_t reqType = required & kLightFlagTypeMask;
    const uint32_t forbType = forbidden & kLightFlagTypeMask;
    const uint32_t simpleMask = reqSimple | forbSimple | kLightFlagValidBit;
    const uint32_t simpleWant = reqSimple | kLightFlagValidBit;

    const __m128 vx = _mm_set1_ps(px);
    const __m128 vy = _mm_set1_ps(py);
    const __m128 vz = _mm_set1_ps(pz);
    const __m128 vr = _mm_set1_ps(radius);
    const __m128 vZeroF = _mm_setzero_ps();
    const __m128i vZeroI = _mm_setzero_si128();
    const __m128i vSimpleMask = _mm_set1_epi32(static_cast<int32_t>(simpleMask));
    const __m128i vSimpleWant = _mm_set1_epi32(static_cast<int32_t>(simpleWant));
    const __m128i vReqType = _mm_set1_epi32(static_cast<int32_t>(reqType));
    const __m128i vForbType = _mm_set1_epi32(static_cast<int32_t>(forbType));

    for (size_t b = 0u; b < g_cacheBlockCount; ++b) {
        const VisLightBlock4& blk = g_visLightBlocks[b];
        const __m128 dx = _mm_sub_ps(vx, _mm_load_ps(blk.x));
        const __m128 dy = _mm_sub_ps(vy, _mm_load_ps(blk.y));
        const __m128 dz = _mm_sub_ps(vz, _mm_load_ps(blk.z));
        const __m128 sumR = _mm_add_ps(_mm_load_ps(blk.r), vr);
        const __m128 distSq = _mm_add_ps(_mm_add_ps(_mm_mul_ps(dx, dx), _mm_mul_ps(dy, dy)),
                                         _mm_mul_ps(dz, dz));
        const __m128 overlap = _mm_and_ps(_mm_cmple_ps(distSq, _mm_mul_ps(sumR, sumR)),
                                          _mm_cmpge_ps(sumR, vZeroF));
        const int overlapMask = _mm_movemask_ps(overlap);
        if (overlapMask == 0) continue;

        const __m128i fv = _mm_load_si128(reinterpret_cast<const __m128i*>(blk.flags));
        __m128i fOk = _mm_cmpeq_epi32(_mm_and_si128(fv, vSimpleMask), vSimpleWant);
        if (reqType != 0u) {
            // Retail RendDX9+0x0F1DA3: passes if any required type bit matches.
            const __m128i missReqType = _mm_cmpeq_epi32(_mm_and_si128(fv, vReqType), vZeroI);
            fOk = _mm_andnot_si128(missReqType, fOk);
        }
        if (forbType != 0u) {
            // Exact retail RendDX9+0x0F1DDA semantics: passes if any forbidden type bit matches.
            const __m128i missForbType = _mm_cmpeq_epi32(_mm_and_si128(fv, vForbType), vZeroI);
            fOk = _mm_andnot_si128(missForbType, fOk);
        }
        if ((overlapMask & _mm_movemask_ps(_mm_castsi128_ps(fOk))) != 0) {
            return true;
        }
    }
    return false;
}

static_assert(
    proffsets::renddx9::kSlot_LightMgr_SampleShadowIO ==
        proffsets::renddx9::kSlot_LightMgr_SampleShadow + 1,
    "kSlot_LightMgr_SampleShadowIO must immediately follow kSlot_LightMgr_SampleShadow");

struct SimpleShadowGridSample {
    int ix0;
    int ix1;
    uint32_t row0;
    uint32_t row1;
    float fx;
    float fz;
};

inline SimpleShadowGridSample computeSimpleShadowGrid(float x, float z, float limit,
                                                      uint32_t stride, uint32_t colOrg, uint32_t rowOrg) {
    if (!(x >= -limit)) x = -limit;
    else if (x > limit) x = limit;
    if (!(z >= -limit)) z = -limit;
    else if (z > limit) z = limit;

    x = x * 0.5f - 0.5f;
    z = z * 0.5f - 0.5f;
    const int ix0 = fastFloorIntGuarded(x);
    const int iz0 = fastFloorIntGuarded(z);
    const float fx = x - static_cast<float>(ix0);
    const float fz = z - static_cast<float>(iz0);
    const int ix1 = ix0 + 1;
    const int iz1 = iz0 + 1;

    const uint32_t row0 = (static_cast<uint32_t>(iz0) + rowOrg) * stride + colOrg;
    const uint32_t row1 = (static_cast<uint32_t>(iz1) + rowOrg) * stride + colOrg;
    return SimpleShadowGridSample{ix0, ix1, row0, row1, fx, fz};
}

inline float bilinearLerp(float a, float b, float c, float d, float fx, float fz) {
    const float top = a + (b - a) * fx;
    const float bot = c + (d - c) * fx;
    return top + (bot - top) * fz;
}

// Fast inline bilinear sampler for LightManager::sampleSimpleShadowMap (+0x2C4)
// Eliminates 8x CRT std::floor() + 4x virtual texel calls per query.
PR_HOOK_ALIGN float __attribute__((thiscall)) hookSampleSimpleShadowMap(void* self, float x, float z) {
    if (g_profileEnabled) g_statSampleShadowCalls.fetch_add(1u, std::memory_order_relaxed);
    const auto* lm = static_cast<const uint8_t*>(self);
    using namespace proffsets::renddx9;
    const uint8_t* map = *reinterpret_cast<const uint8_t* const*>(lm + kLightMgr_ShadowMapBytesOff);
    if (!map) return g_origSampleShadow ? g_origSampleShadow(self, x, z) : 1.0f;

    const float limit = *reinterpret_cast<const float*>(lm + kLightMgr_ShadowLimitOff);
    if (!(limit > 0.0f) || !std::isfinite(x) || !std::isfinite(z)) {
        return g_origSampleShadow ? g_origSampleShadow(self, x, z) : 1.0f;
    }
    const uint32_t stride = *reinterpret_cast<const uint32_t*>(lm + kLightMgr_ShadowStrideOff);
    const uint32_t colOrg = *reinterpret_cast<const uint32_t*>(lm + kLightMgr_ShadowColOrgOff);
    const uint32_t rowOrg = *reinterpret_cast<const uint32_t*>(lm + kLightMgr_ShadowRowOrgOff);
    const SimpleShadowGridSample g = computeSimpleShadowGrid(x, z, limit, stride, colOrg, rowOrg);

    const uint32_t rowCount = *reinterpret_cast<const uint32_t*>(lm + 0x1A0u);
    const uint64_t byteCount = static_cast<uint64_t>(rowCount) * static_cast<uint64_t>(stride);
    const int bx0 = g.ix0 >> 2;
    const int bx1 = g.ix1 >> 2;
    // Guard against signed underflow and upper-bound overflow before indexing map[].
    const int32_t idxA = static_cast<int32_t>(g.row0) + bx0;
    const int32_t idxB = static_cast<int32_t>(g.row0) + bx1;
    const int32_t idxC = static_cast<int32_t>(g.row1) + bx0;
    const int32_t idxD = static_cast<int32_t>(g.row1) + bx1;
    if ((idxA | idxB | idxC | idxD) < 0 ||
        static_cast<uint64_t>(idxA) >= byteCount ||
        static_cast<uint64_t>(idxB) >= byteCount ||
        static_cast<uint64_t>(idxC) >= byteCount ||
        static_cast<uint64_t>(idxD) >= byteCount) {
        return 1.0f;
    }

    const unsigned sh0 = static_cast<unsigned>((g.ix0 & 3) << 1);
    const unsigned sh1 = static_cast<unsigned>((g.ix1 & 3) << 1);

    constexpr float kScale = 0.3333333432674408f;
    const float a = static_cast<float>((map[idxA] >> sh0) & 3u) * kScale;
    const float b = static_cast<float>((map[idxB] >> sh1) & 3u) * kScale;
    const float c = static_cast<float>((map[idxC] >> sh0) & 3u) * kScale;
    const float d = static_cast<float>((map[idxD] >> sh1) & 3u) * kScale;

    return bilinearLerp(a, b, c, d, g.fx, g.fz);
}

// Fast inline bilinear sampler for LightManager::sampleSimpleShadowMapIO (+0x2C8)
PR_HOOK_ALIGN float __attribute__((thiscall)) hookSampleSimpleShadowMapIO(void* self, float x, float z) {
    if (g_profileEnabled) g_statSampleShadowIOCalls.fetch_add(1u, std::memory_order_relaxed);
    const auto* lm = static_cast<const uint8_t*>(self);
    using namespace proffsets::renddx9;
    const uint32_t* words = *reinterpret_cast<const uint32_t* const*>(lm + kLightMgr_ShadowIoWordsOff);
    if (!words) return g_origSampleShadowIO ? g_origSampleShadowIO(self, x, z) : 1.0f;
    const uint32_t* wordsLast = *reinterpret_cast<const uint32_t* const*>(lm + kLightMgr_ShadowIoWordsOff + 4u);
    const size_t wordCount = (wordsLast > words) ? static_cast<size_t>(wordsLast - words) : 0u;

    const float limit = *reinterpret_cast<const float*>(lm + kLightMgr_ShadowLimitOff);
    if (!(limit > 0.0f) || !std::isfinite(x) || !std::isfinite(z)) {
        return g_origSampleShadowIO ? g_origSampleShadowIO(self, x, z) : 1.0f;
    }
    const uint32_t stride = *reinterpret_cast<const uint32_t*>(lm + kLightMgr_ShadowIoStrideOff);
    const uint32_t colOrg = *reinterpret_cast<const uint32_t*>(lm + kLightMgr_ShadowIoColOrgOff);
    const uint32_t rowOrg = *reinterpret_cast<const uint32_t*>(lm + kLightMgr_ShadowIoRowOrgOff);
    const SimpleShadowGridSample g = computeSimpleShadowGrid(x, z, limit, stride, colOrg, rowOrg);

    // Guard against signed underflow and upper-bound overflow before shifting bit indices into words[].
    const int32_t bitA = static_cast<int32_t>(g.row0) + g.ix0;
    const int32_t bitB = static_cast<int32_t>(g.row0) + g.ix1;
    const int32_t bitC = static_cast<int32_t>(g.row1) + g.ix0;
    const int32_t bitD = static_cast<int32_t>(g.row1) + g.ix1;
    if ((bitA | bitB | bitC | bitD) < 0) {
        return 1.0f;
    }

    const uint32_t uA = static_cast<uint32_t>(bitA);
    const uint32_t uB = static_cast<uint32_t>(bitB);
    const uint32_t uC = static_cast<uint32_t>(bitC);
    const uint32_t uD = static_cast<uint32_t>(bitD);
    if ((uA >> 5) >= wordCount || (uB >> 5) >= wordCount ||
        (uC >> 5) >= wordCount || (uD >> 5) >= wordCount) {
        return 1.0f;
    }

    const float a = ((words[uA >> 5] >> (uA & 31u)) & 1u) ? 1.0f : 0.0f;
    const float b = ((words[uB >> 5] >> (uB & 31u)) & 1u) ? 1.0f : 0.0f;
    const float c = ((words[uC >> 5] >> (uC & 31u)) & 1u) ? 1.0f : 0.0f;
    const float d = ((words[uD >> 5] >> (uD & 31u)) & 1u) ? 1.0f : 0.0f;

    return bilinearLerp(a, b, c, d, g.fx, g.fz);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookGatherLightsForGeometry(
    void* self,
    void* geometry,
    VC71Vector<void*>* out,
    uint32_t maxLights,
    uint32_t required,
    uint32_t forbidden,
    int occlusionTest) {
    // LightManager::visibleLights sits at +0x1D0 (VC71Vector<LightSource*>).
    // After lazy first-call init flag (0x2395B4) clears, skip when visibleLights is empty or
    // no cached visible light overlaps the geometry bounding sphere. Match retail lm_gatherLights:
    // append without clearing out.
    if (self && g_rendBase) {
        const uint8_t initFlag = *reinterpret_cast<const uint8_t*>(
            g_rendBase + proffsets::renddx9::kFlag_LightMgr_SphereInit);
        if (initFlag == 0u) {
            const auto* visLights = reinterpret_cast<const VC71Vector<void*>*>(
                static_cast<const uint8_t*>(self) + proffsets::renddx9::kLightMgr_VisibleLightsOff);
            if (!visLights->first || visLights->first == visLights->last) {
                if (g_logEnabled) ++g_statFastSkips;
                return;
            }
            if (geometry && isVisLightCacheFresh(self, visLights)) {
                void** gvtbl = *reinterpret_cast<void***>(geometry);
                if (gvtbl) {
                    using FnGetMat = const float* (__attribute__((thiscall)) *)(void*);
                    using FnGetRad = float (__attribute__((thiscall)) *)(void*);
                    const float* mat = reinterpret_cast<FnGetMat>(gvtbl[0x48 / 4])(geometry);
                    const float r = reinterpret_cast<FnGetRad>(gvtbl[0x44 / 4])(geometry);
                    if (mat && std::isfinite(r)) {
                        if (!anyVisLightMatchesSse4(mat[12], mat[13], mat[14], r, required, forbidden)) {
                            if (g_logEnabled) ++g_statGeomPrefilterSkips;
                            return;
                        }
                        // Retail lm_gatherLightsForGeometry (RendDX9+0x0F1EB0) literally fetches
                        // mat (vptr+0x48) and r (vptr+0x44) and calls gatherLightsForSphere with
                        // mat+12, r, and identical trailing args; bypass it to drop 2 virtual calls.
                        if (g_origGatherSphere) {
                            if (g_logEnabled) ++g_statFullCalls;
                            g_origGatherSphere(self, mat + 12, r, out, maxLights, required, forbidden, occlusionTest);
                            return;
                        }
                    }
                }
            }
        }
    }
    if (g_logEnabled) ++g_statFullCalls;
    g_origGather(self, geometry, out, maxLights, required, forbidden, occlusionTest);
}

// Verified retail LightManager::gatherLightsForSphere (RendDX9+0x0F3FF0, slot +0x1C, ret 0x1C):
// After lazy first-call init flag (0x2395B4) clears, empty visibleLights (+0x1D4 == +0x1D8)
// jumps straight to exit without touching out or CollisionManager/ObjectManager+0x60.
PR_HOOK_ALIGN void __attribute__((thiscall)) hookGatherLightsForSphere(
    void* self,
    const float* pos,
    float radius,
    VC71Vector<void*>* out,
    uint32_t maxLights,
    uint32_t required,
    uint32_t forbidden,
    int occlusionTest) {
    if (self && g_rendBase) {
        const uint8_t initFlag = *reinterpret_cast<const uint8_t*>(
            g_rendBase + proffsets::renddx9::kFlag_LightMgr_SphereInit);
        if (initFlag == 0u) {
            const auto* visLights = reinterpret_cast<const VC71Vector<void*>*>(
                static_cast<const uint8_t*>(self) + proffsets::renddx9::kLightMgr_VisibleLightsOff);
            if (!visLights->first || visLights->first == visLights->last) {
                if (g_logEnabled) ++g_statSphereFastSkips;
                return;
            }
            if (pos && std::isfinite(radius) && isVisLightCacheFresh(self, visLights) &&
                !anyVisLightMatchesSse4(pos[0], pos[1], pos[2], radius, required, forbidden)) {
                if (g_logEnabled) ++g_statSpherePrefilterSkips;
                return;
            }
        }
    }
    if (g_logEnabled) ++g_statSphereFullCalls;
    g_origGatherSphere(self, pos, radius, out, maxLights, required, forbidden, occlusionTest);
}

bool patchVtblSlotExpected(void** vtbl, int slot, void* expected, void* replacement,
                           void** outOrig, const char* label, bool& outAttached) {
    if (vtbl[slot] == replacement) {
        outAttached = true;
        return true;
    }
    if (vtbl[slot] != expected) {
        return false;
    }
    // Publish g_orig* BEFORE swapping the vtable slot so concurrent callers never observe nullptr.
    if (outOrig) *outOrig = vtbl[slot];
    std::atomic_thread_fence(std::memory_order_release);
    if (!patchVtableSlot(vtbl, static_cast<size_t>(slot),
                         reinterpret_cast<uintptr_t>(expected),
                         replacement, nullptr, g_logFn, label)) {
        if (outOrig) *outOrig = nullptr;
        return false;
    }
    outAttached = true;
    return true;
}

// ---------------------------------------------------------------------------
// Wave C2: UndergrowthSystem::render (RendDX9+0x149BC0) Color Pass Optimization
// Replaces per-frame std::multimap<const char*, UndergrowthDrawItem> + 3x vector
// copies with a reusable flat vector and Direct-D3D per-cell bypass (Undergrowth.fx),
// preserving exact retail VS/PS bytecode (including PS log-depth), Z-prepass/stencil,
// point-light fallback, and StateManager mirrors.
// ---------------------------------------------------------------------------
constexpr uintptr_t kUg_PatchColorPassSite = 0x14A50C; // mov ecx,[g_StateManager]; call StateManager::push (11B)
constexpr uintptr_t kUg_ResumeFallbackRva  = 0x14A517;
constexpr uintptr_t kUg_EpilogueRva        = 0x14B04D; // pop ebx; pop edi; pop esi; mov esp,ebp; pop ebp; ret 4
constexpr uintptr_t kUg_Fn_ProfilerStop    = 0x047A00;
constexpr uintptr_t kUg_Fn_CalcCellAabb    = 0x145E00;
constexpr uintptr_t kUg_Fn_AabbRecalc      = 0x1C6570;
constexpr uintptr_t kUg_Fn_FrustumAabb     = 0x1C8040;
constexpr uintptr_t kUg_Fn_GetShadowList   = 0x15C860;
constexpr uintptr_t kUg_Fn_OpDelete        = 0x05FA30;
constexpr uintptr_t kUg_Fn_StateMgrPush    = 0x0265D0;
constexpr uintptr_t kUg_Fn_StateMgrPop     = 0x0265E0;
constexpr uintptr_t kUg_Fn_StateMgrPreDraw = 0x026CB0;
constexpr uintptr_t kUg_Fn_EffectSetTech   = 0x01DE10;
constexpr uintptr_t kUg_Fn_EffectBegin     = 0x01D930;
constexpr uintptr_t kUg_Fn_EffectBeginPass = 0x01DD60;
constexpr uintptr_t kUg_Fn_EffectEnd       = 0x01D990;
constexpr uintptr_t kUg_Fn_VbApply         = 0x014890;
constexpr uintptr_t kUg_Fn_IbApply         = 0x014670;
constexpr uintptr_t kUg_Fn_DrawIndexed     = 0x005790;
constexpr uintptr_t kUg_Fn_GpuIsNvidia     = 0x0011C0;
constexpr uintptr_t kUg_Global_GpuInfo     = 0x23B980;
constexpr uintptr_t kUg_Global_TechTable   = 0x239D08; // 20 const char* entries

// StateManager mirror offsets (OpenBF2-verified)
constexpr uintptr_t kUgSm_TexCellsOff      = 0x1208; // StateCell cells[16] (+0 = f0Device)
constexpr uintptr_t kUgSm_StreamVB0Off     = 0x1D70;
constexpr uintptr_t kUgSm_StreamOffset0Off = 0x1DB0;
constexpr uintptr_t kUgSm_StreamStride0Off = 0x1DF0;
constexpr uintptr_t kUgSm_CurIBOff         = 0x1E70;
constexpr uintptr_t kUgSm_VsConstOff       = 0x1EA8;

struct UgTechPlan {
    bool attempted = false;
    bool valid = false;
    int16_t vsPosOffsetReg = -1;
    int16_t vsTerrainUvReg = -1;
    int8_t  psTex1Stage = -1;
    int8_t  psTex2Stage = -1;
};

struct UgDrawItem {
    const char* techName;
    uint32_t    techIdx;
    void*       cell;
    void*       lights[4];
    uint32_t    lightCount;
    float       center[3];
    uint8_t     wasZPrepassed;
    uint32_t    origOrder;
};

IDirect3DDevice9* g_ugDevice = nullptr;
void*             g_ugEffect = nullptr;
void*             g_ugD3dxEffect = nullptr;
UgTechPlan        g_ugTechPlans[20]{};
std::vector<UgDrawItem> g_ugItems;

inline void clearUndergrowthPlans() noexcept {
    g_ugDevice = nullptr;
    g_ugEffect = nullptr;
    g_ugD3dxEffect = nullptr;
    for (auto& p : g_ugTechPlans) {
        p = UgTechPlan{};
    }
}

struct UgCtabEntry {
    std::string nameLower;
    uint16_t regSet = 0;
    uint16_t regIdx = 0;
    uint16_t regCnt = 0;
};

void parseUgShaderCtab(const DWORD* bytecode, size_t dwordCount, std::vector<UgCtabEntry>& out) {
    out.clear();
    if (!bytecode || dwordCount < 2u) return;
    size_t i = 1u;
    for (size_t guard = 0; guard < 8192u && i < dwordCount; ++guard) {
        const DWORD tok = bytecode[i];
        if (tok == 0x0000FFFFu) break;
        const DWORD op = tok & 0xFFFFu;
        if (op == 0xFFFEu) {
            const DWORD commentDwords = (tok >> 16) & 0x7FFFu;
            if (commentDwords > dwordCount || i + 1u > dwordCount - commentDwords) break;
            if (commentDwords >= 8u && bytecode[i + 1u] == 0x42415443u) { // 'CTAB'
                const uint8_t* ctab = reinterpret_cast<const uint8_t*>(&bytecode[i + 2u]);
                const size_t ctabLen = static_cast<size_t>(commentDwords - 1u) * 4u;
                if (ctabLen >= 28u) {
                    uint32_t numConsts = 0, constInfoOff = 0;
                    std::memcpy(&numConsts, ctab + 12u, 4u);
                    std::memcpy(&constInfoOff, ctab + 16u, 4u);
                    if (numConsts <= 256u && constInfoOff < ctabLen &&
                        constInfoOff + static_cast<size_t>(numConsts) * 20u <= ctabLen) {
                        for (uint32_t ci = 0; ci < numConsts; ++ci) {
                            const uint8_t* e = ctab + constInfoOff + ci * 20u;
                            uint32_t nameOff = 0;
                            uint16_t regSet = 0, regIdx = 0, regCnt = 0;
                            std::memcpy(&nameOff, e + 0u, 4u);
                            std::memcpy(&regSet,  e + 4u, 2u);
                            std::memcpy(&regIdx,  e + 6u, 2u);
                            std::memcpy(&regCnt,  e + 8u, 2u);
                            if (nameOff >= ctabLen) continue;
                            const char* nm = reinterpret_cast<const char*>(ctab + nameOff);
                            const size_t maxLen = ctabLen - nameOff;
                            size_t len = 0u;
                            while (len < maxLen && nm[len] != '\0') ++len;
                            if (len == 0u || len == maxLen) continue;
                            std::string low;
                            low.reserve(len);
                            for (size_t k = 0; k < len; ++k) {
                                low.push_back(static_cast<char>(toLowerAscii(static_cast<unsigned char>(nm[k]))));
                            }
                            out.push_back(UgCtabEntry{std::move(low), regSet, regIdx, regCnt});
                        }
                    }
                }
                return;
            }
            i += 1u + commentDwords;
        } else {
            const DWORD instLen = (tok >> 24) & 0xFu;
            i += 1u + instLen;
        }
    }
}

inline IDirect3DBaseTexture9* unwrapEngineTex(const void* engTex) noexcept {
    if (!engTex) return nullptr;
    return *reinterpret_cast<IDirect3DBaseTexture9* const*>(
        static_cast<const uint8_t*>(engTex) + proffsets::renddx9::kEngineTex_BaseTexOff);
}

inline bool vec4ApproxEq(const float a[4], const float b[4], float eps = 1e-3f) noexcept {
    return std::fabs(a[0] - b[0]) <= eps && std::fabs(a[1] - b[1]) <= eps &&
           std::fabs(a[2] - b[2]) <= eps && std::fabs(a[3] - b[3]) <= eps;
}

void captureUgTechPlan(UgTechPlan& plan, IDirect3DDevice9* dev, const uint8_t* smBytes,
                       const float expectedPosOff[4], const float expectedTerrUv[4],
                       IDirect3DBaseTexture9* expectedTex1, IDirect3DBaseTexture9* expectedTex2) {
    plan.attempted = true;
    plan.valid = false;

    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    if (FAILED(dev->GetVertexShader(&vs)) || !vs ||
        FAILED(dev->GetPixelShader(&ps)) || !ps) {
        if (vs) vs->Release();
        if (ps) ps->Release();
        return;
    }

    UINT vsBytes = 0, psBytes = 0;
    std::vector<UgCtabEntry> vsCtab, psCtab;
    bool ok = SUCCEEDED(vs->GetFunction(nullptr, &vsBytes)) && vsBytes >= 8u && vsBytes <= 65536u && (vsBytes & 3u) == 0u &&
              SUCCEEDED(ps->GetFunction(nullptr, &psBytes)) && psBytes >= 8u && psBytes <= 65536u && (psBytes & 3u) == 0u;
    if (ok) {
        std::vector<DWORD> vsCode(vsBytes / 4u), psCode(psBytes / 4u);
        if (SUCCEEDED(vs->GetFunction(vsCode.data(), &vsBytes)) &&
            SUCCEEDED(ps->GetFunction(psCode.data(), &psBytes))) {
            parseUgShaderCtab(vsCode.data(), vsCode.size(), vsCtab);
            parseUgShaderCtab(psCode.data(), psCode.size(), psCtab);
        } else {
            ok = false;
        }
    }
    // Release COM refs immediately — Effect::beginPass owns shader lifetimes.
    vs->Release();
    ps->Release();
    if (!ok) return;

    int16_t posReg = -1;
    int16_t uvReg = -1;
    for (const auto& e : vsCtab) {
        if (e.regSet != 2u || e.regCnt != 1u || e.regIdx >= 256u) continue;
        if (e.nameLower == "_posoffsetandscale") posReg = static_cast<int16_t>(e.regIdx);
        else if (e.nameLower == "_terraintexcoordscaleandoffset") uvReg = static_cast<int16_t>(e.regIdx);
    }

    int8_t tex1Stage = -1;
    int8_t tex2Stage = -1;
    for (const auto& e : psCtab) {
        if (e.regSet != 3u || e.regIdx >= 16u) continue;
        if (e.nameLower == "sampleterraincolormap") tex1Stage = static_cast<int8_t>(e.regIdx);
        else if (e.nameLower == "sampleterrainlightmap") tex2Stage = static_cast<int8_t>(e.regIdx);
    }

    if (posReg < 0) return;

    // Self-verify against StateManager mirrors immediately after the first retail cell draw
    const auto* smVsConst = reinterpret_cast<const float*>(smBytes + kUgSm_VsConstOff);
    if (!vec4ApproxEq(smVsConst + static_cast<size_t>(posReg) * 4u, expectedPosOff)) return;
    if (uvReg >= 0 && !vec4ApproxEq(smVsConst + static_cast<size_t>(uvReg) * 4u, expectedTerrUv)) return;
    if (tex1Stage >= 0) {
        auto* actualTex1 = *reinterpret_cast<IDirect3DBaseTexture9* const*>(
            smBytes + kUgSm_TexCellsOff + static_cast<size_t>(tex1Stage) * 16u);
        if (actualTex1 != expectedTex1) return;
    }
    if (tex2Stage >= 0) {
        auto* actualTex2 = *reinterpret_cast<IDirect3DBaseTexture9* const*>(
            smBytes + kUgSm_TexCellsOff + static_cast<size_t>(tex2Stage) * 16u);
        if (actualTex2 != expectedTex2) return;
    }

    plan.vsPosOffsetReg = posReg;
    plan.vsTerrainUvReg = uvReg;
    plan.psTex1Stage = tex1Stage;
    plan.psTex2Stage = tex2Stage;
    plan.valid = true;
}

inline void applyUgNvidiaStencil(void* sm, bool wasZPrepassed) {
    using FnSmSetRs = HRESULT (__stdcall *)(void* sm, uint32_t rs, uint32_t val);
    void** vt = *reinterpret_cast<void***>(sm);
    auto setRs = reinterpret_cast<FnSmSetRs>(vt[proffsets::renddx9::kSlot_StateMgr_SetRenderState]);
    if (wasZPrepassed) {
        setRs(sm, 0x34u, 1u);  // D3DRS_STENCILENABLE = TRUE
        setRs(sm, 0x38u, 3u);  // D3DRS_STENCILFUNC = D3DCMP_EQUAL
        setRs(sm, 0x39u, 10u); // D3DRS_STENCILREF = 10
        setRs(sm, 0x37u, 1u);  // D3DRS_STENCILPASS = KEEP
        setRs(sm, 0x36u, 1u);  // D3DRS_STENCILZFAIL = KEEP
        setRs(sm, 0x35u, 1u);  // D3DRS_STENCILFAIL = KEEP
        setRs(sm, 0x17u, 3u);  // D3DRS_ZFUNC = D3DCMP_EQUAL
    } else {
        setRs(sm, 0x34u, 0u);  // D3DRS_STENCILENABLE = FALSE
        setRs(sm, 0x17u, 2u);  // D3DRS_ZFUNC = D3DCMP_LESS
    }
}

PR_HOOK_ALIGN uint8_t __attribute__((thiscall)) fastUndergrowthColorPass(void* self) {
    if (!self || !g_rendBase) return 0u;

    auto* ug = static_cast<uint8_t*>(self);
    void* sm = *reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_StateManager);
    void* rendBaseObj = *reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_RendererBase);
    void* lightMgr = *reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_LightManager);
    void* effect = *reinterpret_cast<void**>(ug + 0x68);
    if (!sm || !rendBaseObj || !lightMgr || !effect) return 0u;

    IDirect3DDevice9* dev = *reinterpret_cast<IDirect3DDevice9**>(static_cast<uint8_t*>(rendBaseObj) + 0x0C);
    if (!dev) return 0u;

    void* d3dxEffect = *reinterpret_cast<void**>(static_cast<uint8_t*>(effect) + 0x08);
    if (!d3dxEffect) return 0u;

    if (dev != g_ugDevice || effect != g_ugEffect || d3dxEffect != g_ugD3dxEffect) {
        clearUndergrowthPlans();
        g_ugDevice = dev;
        g_ugEffect = effect;
        g_ugD3dxEffect = d3dxEffect;
    }

    // Read visibleCells VC71Vector<{float dist, void* cell}> at self+0x2E4
    struct VisCell { float dist; void* cell; };
    const auto* visFirst = *reinterpret_cast<const VisCell* const*>(ug + 0x2E8);
    const auto* visLast  = *reinterpret_cast<const VisCell* const*>(ug + 0x2EC);
    const size_t visCount = (visFirst && visLast > visFirst)
        ? static_cast<size_t>(visLast - visFirst) : 0u;

    using FnStateMgrPush    = void (__attribute__((thiscall)) *)(void*);
    using FnStateMgrPop     = void (__attribute__((thiscall)) *)(void*);
    using FnStateMgrPreDraw = void (__attribute__((thiscall)) *)(void*);
    using FnCalcCellAabb    = void (__attribute__((thiscall)) *)(void*, void*, void*, uint8_t);
    using FnAabbRecalc      = void (__attribute__((thiscall)) *)(void*);
    using FnFrustumAabb     = uint8_t (__attribute__((fastcall)) *)(const void*, const void*);
    using FnGetShadowList   = const void* (__attribute__((thiscall)) *)(void*);
    using FnOpDelete        = void (__cdecl *)(void*);
    using FnEffectSetTech   = uint8_t (__attribute__((thiscall)) *)(void*, const VC71String*);
    using FnEffectBegin     = uint32_t (__attribute__((thiscall)) *)(void*);
    using FnEffectBeginPass = void (__attribute__((thiscall)) *)(void*, uint32_t);
    using FnEffectEnd       = void (__attribute__((thiscall)) *)(void*);
    using FnVbApply         = void (__attribute__((thiscall)) *)(void*, uint32_t);
    using FnIbApply         = void (__attribute__((thiscall)) *)(void*);
    using FnDrawIndexed     = void (__attribute__((thiscall)) *)(void*, uint32_t, uint32_t, uint32_t, int, uint32_t, uint32_t);
    using FnGpuIsNvidia     = uint8_t (__attribute__((thiscall)) *)(void*);
    using FnParamSetVal     = void (__attribute__((thiscall)) *)(void*, const void*, uint32_t);
    using FnGetFrameCount   = uint32_t (__attribute__((thiscall)) *)(void*);
    using FnGetStats        = uint8_t* (__attribute__((thiscall)) *)(void*);
    using FnVc71StrCtorCStr = void* (__attribute__((thiscall)) *)(void*, const char*);
    using FnVc71StrDtor     = void (__attribute__((thiscall)) *)(void*);

    auto fnSmPush     = reinterpret_cast<FnStateMgrPush>(g_rendBase + kUg_Fn_StateMgrPush);
    auto fnSmPop      = reinterpret_cast<FnStateMgrPop>(g_rendBase + kUg_Fn_StateMgrPop);
    auto fnSmPreDraw  = reinterpret_cast<FnStateMgrPreDraw>(g_rendBase + kUg_Fn_StateMgrPreDraw);
    auto fnCalcAabb   = reinterpret_cast<FnCalcCellAabb>(g_rendBase + kUg_Fn_CalcCellAabb);
    auto fnAabbRecalc = reinterpret_cast<FnAabbRecalc>(g_rendBase + kUg_Fn_AabbRecalc);
    auto fnFrustAabb  = reinterpret_cast<FnFrustumAabb>(g_rendBase + kUg_Fn_FrustumAabb);
    auto fnShadowList = reinterpret_cast<FnGetShadowList>(g_rendBase + kUg_Fn_GetShadowList);
    auto fnOpDelete   = reinterpret_cast<FnOpDelete>(g_rendBase + kUg_Fn_OpDelete);
    auto fnEffSetTech = reinterpret_cast<FnEffectSetTech>(g_rendBase + kUg_Fn_EffectSetTech);
    auto fnEffBegin   = reinterpret_cast<FnEffectBegin>(g_rendBase + kUg_Fn_EffectBegin);
    auto fnEffPass    = reinterpret_cast<FnEffectBeginPass>(g_rendBase + kUg_Fn_EffectBeginPass);
    auto fnEffEnd     = reinterpret_cast<FnEffectEnd>(g_rendBase + kUg_Fn_EffectEnd);
    auto fnVbApply    = reinterpret_cast<FnVbApply>(g_rendBase + kUg_Fn_VbApply);
    auto fnIbApply    = reinterpret_cast<FnIbApply>(g_rendBase + kUg_Fn_IbApply);
    auto fnDrawIdx    = reinterpret_cast<FnDrawIndexed>(g_rendBase + kUg_Fn_DrawIndexed);
    auto fnIsNvidia   = reinterpret_cast<FnGpuIsNvidia>(g_rendBase + kUg_Fn_GpuIsNvidia);
    auto fnStrCtor    = *reinterpret_cast<FnVc71StrCtorCStr*>(g_rendBase + proffsets::renddx9::kIat_Vc71Str_CtorCStr);
    auto fnStrDtor    = *reinterpret_cast<FnVc71StrDtor*>(g_rendBase + proffsets::renddx9::kIat_Vc71Str_Dtor);

    fnSmPush(sm);

    if (visCount == 0u) {
        fnSmPop(sm);
        return 1u;
    }

    // 1. Build flat reusable draw item list (replaces std::multimap + 3x vector copies per cell)
    g_ugItems.clear();
    if (g_ugItems.capacity() < visCount) {
        g_ugItems.reserve(visCount);
    }

    const uint32_t zPrepassCount = *reinterpret_cast<const uint32_t*>(ug + 0x584);
    const uint8_t shadowsEnabled = ug[0x580];
    const uint32_t isSimple      = (ug[0x581] != 0u) ? 1u : 0u;
    const auto* techTable = reinterpret_cast<const char* const*>(g_rendBase + kUg_Global_TechTable);

    void** lmVtbl = *reinterpret_cast<void***>(lightMgr);
    auto fnGatherSphere = reinterpret_cast<FnGatherLightsForSphere>(
        lmVtbl[proffsets::renddx9::kSlot_LightMgr_GatherForSphere]);

    const uint8_t* shFirst = nullptr;
    const uint8_t* shLast  = nullptr;
    if (shadowsEnabled != 0u) {
        const void* shVec = fnShadowList(lightMgr);
        if (shVec) {
            shFirst = *reinterpret_cast<const uint8_t* const*>(static_cast<const uint8_t*>(shVec) + 0x04);
            shLast  = *reinterpret_cast<const uint8_t* const*>(static_cast<const uint8_t*>(shVec) + 0x08);
        }
    }

    for (size_t i = 0u; i < visCount; ++i) {
        void* cell = visFirst[i].cell;
        alignas(4) uint8_t aabb[0x40] = {};
        aabb[0x20] = 1u; // dirty flag
        fnCalcAabb(self, cell, aabb, 0u);
        if (aabb[0x20] != 0u) {
            fnAabbRecalc(aabb);
        }
        const float* center = reinterpret_cast<const float*>(aabb + 0x30);
        // Center-based radius at aabb+0x1C (matching kPatch_Undergrowth_LightRadius bugfix!)
        const float radius = *reinterpret_cast<const float*>(aabb + 0x1C);

        VC71Vector<void*> lightsVec{};
        fnGatherSphere(lightMgr, center, radius, &lightsVec, 4u, 0xB09u, 0u, 1);

        UgDrawItem item{};
        item.cell = cell;
        item.center[0] = center[0];
        item.center[1] = center[1];
        item.center[2] = center[2];
        item.wasZPrepassed = (i < zPrepassCount) ? 1u : 0u;
        item.origOrder = static_cast<uint32_t>(i);

        if (lightsVec.first && lightsVec.last > lightsVec.first) {
            size_t cnt = static_cast<size_t>(lightsVec.last - lightsVec.first);
            if (cnt > 4u) cnt = 4u;
            item.lightCount = static_cast<uint32_t>(cnt);
            for (size_t li = 0u; li < cnt; ++li) {
                item.lights[li] = lightsVec.first[li];
            }
        }
        if (lightsVec.first) {
            fnOpDelete(lightsVec.first);
        }

        uint32_t hasShadow = 0u;
        if (shFirst && shLast > shFirst) {
            for (const uint8_t* cur = shFirst; cur + 0x498u <= shLast; cur += 0x498u) {
                if (fnFrustAabb(cur + 0x10, aabb) != 0u) {
                    hasShadow = 1u;
                    break;
                }
            }
        }

        const uint32_t techIdx = item.lightCount + 5u * (hasShadow + 2u * isSimple);
        item.techIdx = techIdx;
        item.techName = techTable[techIdx];
        g_ugItems.push_back(item);
    }

    // Match retail std::multimap<const char*, ...> grouping (ascending pointer order, stable)
    std::sort(g_ugItems.begin(), g_ugItems.end(),
              [](const UgDrawItem& a, const UgDrawItem& b) noexcept {
                  const uintptr_t pa = reinterpret_cast<uintptr_t>(a.techName);
                  const uintptr_t pb = reinterpret_cast<uintptr_t>(b.techName);
                  return (pa != pb) ? (pa < pb) : (a.origOrder < b.origOrder);
              });

    // 2. Draw loop with Direct-D3D bypass for lightCount == 0 cells after group's first cell
    void** rbVtbl = *reinterpret_cast<void***>(rendBaseObj);
    const uint32_t curFrame = reinterpret_cast<FnGetFrameCount>(rbVtbl[0x54 / 4])(rendBaseObj);
    uint8_t* statsPtr = reinterpret_cast<FnGetStats>(rbVtbl[0x6C / 4])(rendBaseObj);
    void* gpuInfo = *reinterpret_cast<void**>(g_rendBase + kUg_Global_GpuInfo);
    const bool isNvidia = gpuInfo ? (fnIsNvidia(gpuInfo) != 0u) : false;

    void* paramTex1    = *reinterpret_cast<void**>(ug + 0x70);
    void* paramTex2    = *reinterpret_cast<void**>(ug + 0x74);
    void* paramPosOff  = *reinterpret_cast<void**>(ug + 0x84);
    void* paramTerrUv  = *reinterpret_cast<void**>(ug + 0x88);
    void* paramPtPos   = *reinterpret_cast<void**>(ug + 0xB8);
    void* paramPtCol   = *reinterpret_cast<void**>(ug + 0xBC);

    auto* smBytes = static_cast<uint8_t*>(sm);
    auto* smVsConst = reinterpret_cast<float*>(smBytes + kUgSm_VsConstOff);

    const char* prevTech = nullptr;
    int prevZPrepassed = -1;
    bool inDirectGroup = false;
    UgTechPlan* curPlan = nullptr;

    // Track direct-mode state so we deduplicate per-cell bindings and restore StateManager mirrors cleanly
    bool tex1Touched = false, tex2Touched = false, vbTouched = false, ibTouched = false;
    IDirect3DBaseTexture9* smSavedTex1 = nullptr;
    IDirect3DBaseTexture9* smSavedTex2 = nullptr;
    IDirect3DBaseTexture9* curTex1 = nullptr;
    IDirect3DBaseTexture9* curTex2 = nullptr;
    IDirect3DVertexBuffer9* curVb = nullptr;
    uint32_t curVbStride = 0u;
    IDirect3DIndexBuffer9* curIb = nullptr;
    float lastTerrUv[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool hasLastTerrUv = false;

    auto endDirectGroup = [&]() {
        if (!inDirectGroup) return;
        if (curPlan) {
            if (tex1Touched && curPlan->psTex1Stage >= 0) {
                dev->SetTexture(static_cast<DWORD>(curPlan->psTex1Stage), smSavedTex1);
            }
            if (tex2Touched && curPlan->psTex2Stage >= 0) {
                dev->SetTexture(static_cast<DWORD>(curPlan->psTex2Stage), smSavedTex2);
            }
        }
        if (vbTouched) {
            auto* smVb = *reinterpret_cast<IDirect3DVertexBuffer9**>(smBytes + kUgSm_StreamVB0Off);
            const uint32_t smOff = *reinterpret_cast<const uint32_t*>(smBytes + kUgSm_StreamOffset0Off);
            const uint32_t smStr = *reinterpret_cast<const uint32_t*>(smBytes + kUgSm_StreamStride0Off);
            dev->SetStreamSource(0u, smVb, smOff, smStr);
        }
        if (ibTouched) {
            auto* smIb = *reinterpret_cast<IDirect3DIndexBuffer9**>(smBytes + kUgSm_CurIBOff);
            dev->SetIndices(smIb);
        }
        inDirectGroup = false;
        tex1Touched = tex2Touched = vbTouched = ibTouched = false;
        curPlan = nullptr;
    };

    uint64_t directCells = 0u;
    uint64_t effectCells = 0u;

    for (const UgDrawItem& item : g_ugItems) {
        auto* cell = static_cast<uint8_t*>(item.cell);
        auto* mesh = *reinterpret_cast<uint8_t**>(cell + 0x00);
        if (!mesh) continue;
        *reinterpret_cast<uint32_t*>(mesh + 0x0C) = curFrame;

        const float posOff[4] = {item.center[0], item.center[1], item.center[2], 250.0f};
        const auto* terrUv = reinterpret_cast<const float*>(cell + 0x0C);
        void* engTex1 = *reinterpret_cast<void**>(cell + 0x04);
        void* engTex2 = *reinterpret_cast<void**>(cell + 0x08);
        IDirect3DBaseTexture9* d3dTex1 = unwrapEngineTex(engTex1);
        IDirect3DBaseTexture9* d3dTex2 = unwrapEngineTex(engTex2);
        void* vbWrap = *reinterpret_cast<void**>(mesh + 0x10);
        void* ibWrap = *reinterpret_cast<void**>(mesh + 0x14);
        const uint32_t primCount = *reinterpret_cast<const uint32_t*>(mesh + 0x08);
        const uint32_t numVerts  = *reinterpret_cast<const uint32_t*>(mesh + 0x28);

        const bool techChanged = (item.techName != prevTech);
        if (techChanged) {
            endDirectGroup();
            if (prevTech != nullptr) {
                fnEffEnd(effect);
            }
            alignas(4) uint8_t strBuf[0x1C] = {};
            fnStrCtor(strBuf, item.techName);
            fnEffSetTech(effect, reinterpret_cast<const VC71String*>(strBuf));
            fnStrDtor(strBuf);
            fnEffBegin(effect);
            fnEffPass(effect, 0u);
            prevTech = item.techName;
            prevZPrepassed = -1;
        }

        // Fast Direct-D3D path: active for cells 2..N of any lightCount == 0 technique group
        // once cell 1 has flushed frame uniforms & verified CTAB registers.
        if (inDirectGroup && item.lightCount == 0u && curPlan && curPlan->valid && vbWrap && ibWrap) {
            if (isNvidia && static_cast<int>(item.wasZPrepassed) != prevZPrepassed) {
                // Rare: transition from Z-prepassed cells to non-Z-prepassed cells mid-group
                endDirectGroup();
                applyUgNvidiaStencil(sm, item.wasZPrepassed != 0u);
                fnSmPreDraw(sm);
                prevZPrepassed = static_cast<int>(item.wasZPrepassed);
                // Re-enter direct group cleanly with updated StateManager mirrors
                inDirectGroup = true;
                curPlan = &g_ugTechPlans[item.techIdx];
                smSavedTex1 = (curPlan->psTex1Stage >= 0)
                    ? *reinterpret_cast<IDirect3DBaseTexture9**>(
                          smBytes + kUgSm_TexCellsOff + static_cast<size_t>(curPlan->psTex1Stage) * 16u)
                    : nullptr;
                smSavedTex2 = (curPlan->psTex2Stage >= 0)
                    ? *reinterpret_cast<IDirect3DBaseTexture9**>(
                          smBytes + kUgSm_TexCellsOff + static_cast<size_t>(curPlan->psTex2Stage) * 16u)
                    : nullptr;
                curTex1 = smSavedTex1;
                curTex2 = smSavedTex2;
                curVb = *reinterpret_cast<IDirect3DVertexBuffer9**>(smBytes + kUgSm_StreamVB0Off);
                curVbStride = *reinterpret_cast<const uint32_t*>(smBytes + kUgSm_StreamStride0Off);
                curIb = *reinterpret_cast<IDirect3DIndexBuffer9**>(smBytes + kUgSm_CurIBOff);
                hasLastTerrUv = false;
            }

            // 1. Upload _PosOffsetAndScale directly & keep StateManager::vsConst mirrored
            const uint32_t posReg = static_cast<uint32_t>(curPlan->vsPosOffsetReg);
            dev->SetVertexShaderConstantF(posReg, posOff, 1u);
            std::memcpy(smVsConst + posReg * 4u, posOff, 16u);

            // 2. Upload _TerrainTexCoordScaleAndOffset only when changed
            if (curPlan->vsTerrainUvReg >= 0) {
                if (!hasLastTerrUv || std::memcmp(lastTerrUv, terrUv, 16u) != 0) {
                    const uint32_t uvReg = static_cast<uint32_t>(curPlan->vsTerrainUvReg);
                    dev->SetVertexShaderConstantF(uvReg, terrUv, 1u);
                    std::memcpy(smVsConst + uvReg * 4u, terrUv, 16u);
                    std::memcpy(lastTerrUv, terrUv, 16u);
                    hasLastTerrUv = true;
                }
            }

            // 3. Bind terrain color/light maps only when changed
            if (curPlan->psTex1Stage >= 0 && d3dTex1 != curTex1) {
                dev->SetTexture(static_cast<DWORD>(curPlan->psTex1Stage), d3dTex1);
                curTex1 = d3dTex1;
                tex1Touched = true;
            }
            if (curPlan->psTex2Stage >= 0 && d3dTex2 != curTex2) {
                dev->SetTexture(static_cast<DWORD>(curPlan->psTex2Stage), d3dTex2);
                curTex2 = d3dTex2;
                tex2Touched = true;
            }

            // 4. Bind VB/IB & draw directly (ZERO CommitChanges, ZERO StateManager::preDraw!)
            auto* d3dVb = *reinterpret_cast<IDirect3DVertexBuffer9**>(static_cast<uint8_t*>(vbWrap) + 0x08);
            const uint32_t vbStride = *reinterpret_cast<const uint32_t*>(static_cast<uint8_t*>(vbWrap) + 0x28);
            auto* d3dIb = *reinterpret_cast<IDirect3DIndexBuffer9**>(static_cast<uint8_t*>(ibWrap) + 0x08);
            if (d3dVb != curVb || vbStride != curVbStride) {
                dev->SetStreamSource(0u, d3dVb, 0u, vbStride);
                curVb = d3dVb;
                curVbStride = vbStride;
                vbTouched = true;
            }
            if (d3dIb != curIb) {
                dev->SetIndices(d3dIb);
                curIb = d3dIb;
                ibTouched = true;
            }

            if (primCount > 0u) {
                dev->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0u, numVerts, 0u, primCount);
            }
            *reinterpret_cast<uint32_t*>(statsPtr + 0x27C) += 1u;
            *reinterpret_cast<uint32_t*>(statsPtr + 0x280) += primCount;
            prevZPrepassed = static_cast<int>(item.wasZPrepassed);
            ++directCells;
            continue;
        }

        // Retail ID3DXEffect path (first cell of each technique group, or lightCount > 0 cells)
        endDirectGroup();
        float ptPosAtten[4][4] = {};
        float ptColor[4][4] = {};
        if (item.lightCount > 0u) {
            using FnGetFloat    = float (__attribute__((thiscall)) *)(void*);
            using FnGetBool     = uint8_t (__attribute__((thiscall)) *)(void*);
            using FnGetMat      = const float* (__attribute__((thiscall)) *)(void*);
            using FnGetColor    = const float* (__attribute__((thiscall)) *)(void*);
            for (uint32_t li = 0u; li < item.lightCount; ++li) {
                void* lgt = item.lights[li];
                if (!lgt) continue;
                void** lvt = *reinterpret_cast<void***>(lgt);
                float attenDist = reinterpret_cast<FnGetFloat>(lvt[0x190 / 4])(lgt);
                void* tpl = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(lgt) + 0x144);
                if (tpl) {
                    void** tvt = *reinterpret_cast<void***>(tpl);
                    if (reinterpret_cast<FnGetBool>(tvt[0xF0 / 4])(tpl) != 0u) {
                        attenDist *= reinterpret_cast<FnGetFloat>(lmVtbl[0x2E0 / 4])(lightMgr);
                    }
                }
                const float* mat = reinterpret_cast<FnGetMat>(lvt[0x80 / 4])(lgt);
                ptPosAtten[li][0] = mat[12];
                ptPosAtten[li][1] = mat[13];
                ptPosAtten[li][2] = mat[14];
                ptPosAtten[li][3] = 1.0f / (attenDist * attenDist);

                const float* col = reinterpret_cast<FnGetColor>(lvt[0x198 / 4])(lgt);
                ptColor[li][0] = col[0];
                ptColor[li][1] = col[1];
                ptColor[li][2] = col[2];
                ptColor[li][3] = 1.0f;
            }
            if (paramPtPos) {
                void** pvt = *reinterpret_cast<void***>(paramPtPos);
                reinterpret_cast<FnParamSetVal>(pvt[0x18 / 4])(paramPtPos, ptPosAtten, item.lightCount);
            }
            if (paramPtCol) {
                void** pvt = *reinterpret_cast<void***>(paramPtCol);
                reinterpret_cast<FnParamSetVal>(pvt[0x18 / 4])(paramPtCol, ptColor, item.lightCount);
            }
        }

        if (paramTex1) {
            void** pvt = *reinterpret_cast<void***>(paramTex1);
            reinterpret_cast<FnParamSetVal>(pvt[0x18 / 4])(paramTex1, engTex1, 0u);
        }
        if (paramTex2) {
            void** pvt = *reinterpret_cast<void***>(paramTex2);
            reinterpret_cast<FnParamSetVal>(pvt[0x18 / 4])(paramTex2, engTex2, 0u);
        }
        if (paramTerrUv) {
            void** pvt = *reinterpret_cast<void***>(paramTerrUv);
            reinterpret_cast<FnParamSetVal>(pvt[0x18 / 4])(paramTerrUv, terrUv, 0u);
        }
        if (paramPosOff) {
            void** pvt = *reinterpret_cast<void***>(paramPosOff);
            reinterpret_cast<FnParamSetVal>(pvt[0x18 / 4])(paramPosOff, posOff, 0u);
        }

        if (isNvidia && static_cast<int>(item.wasZPrepassed) != prevZPrepassed) {
            applyUgNvidiaStencil(sm, item.wasZPrepassed != 0u);
        }

        fnVbApply(vbWrap, 0u);
        fnIbApply(ibWrap);
        fnDrawIdx(rendBaseObj, primCount, numVerts, D3DPT_TRIANGLELIST, 0, 0u, 0u);

        *reinterpret_cast<uint32_t*>(statsPtr + 0x27C) += 1u;
        *reinterpret_cast<uint32_t*>(statsPtr + 0x280) += primCount;
        prevZPrepassed = static_cast<int>(item.wasZPrepassed);
        ++effectCells;

        // After the first cell of a lightCount == 0 technique group has flushed via StateManager::preDraw,
        // capture/verify CTAB (once per session) and switch remaining cells in this group to Direct-D3D!
        if (item.lightCount == 0u && item.techIdx < 20u) {
            UgTechPlan& plan = g_ugTechPlans[item.techIdx];
            if (!plan.attempted) {
                captureUgTechPlan(plan, dev, smBytes, posOff, terrUv, d3dTex1, d3dTex2);
            }
            if (plan.valid) {
                inDirectGroup = true;
                curPlan = &plan;
                smSavedTex1 = (plan.psTex1Stage >= 0)
                    ? *reinterpret_cast<IDirect3DBaseTexture9**>(
                          smBytes + kUgSm_TexCellsOff + static_cast<size_t>(plan.psTex1Stage) * 16u)
                    : nullptr;
                smSavedTex2 = (plan.psTex2Stage >= 0)
                    ? *reinterpret_cast<IDirect3DBaseTexture9**>(
                          smBytes + kUgSm_TexCellsOff + static_cast<size_t>(plan.psTex2Stage) * 16u)
                    : nullptr;
                curTex1 = smSavedTex1;
                curTex2 = smSavedTex2;
                curVb = *reinterpret_cast<IDirect3DVertexBuffer9**>(smBytes + kUgSm_StreamVB0Off);
                curVbStride = *reinterpret_cast<const uint32_t*>(smBytes + kUgSm_StreamStride0Off);
                curIb = *reinterpret_cast<IDirect3DIndexBuffer9**>(smBytes + kUgSm_CurIBOff);
                std::memcpy(lastTerrUv, terrUv, 16u);
                hasLastTerrUv = true;
                tex1Touched = tex2Touched = vbTouched = ibTouched = false;
            }
        }
    }

    endDirectGroup();
    if (prevTech != nullptr) {
        fnEffEnd(effect);
    }
    fnSmPop(sm);

    g_statUgDirectCells += directCells;
    g_statUgEffectCells += effectCells;
    ++g_statUgFrames;
    return 1u;
}

bool installUndergrowthColorPassPatch(uint8_t* rendBase, LogFn logFn) {
    uint8_t* site = rendBase + kUg_PatchColorPassSite;
    if (!isReadable(site, 11u)) return false;

    // Verify exact retail bytes at RendDX9+0x14A50C:
    //   8B 0D [rendBase+0x23B984]   mov ecx, [g_StateManager]
    //   E8 rel32                    call StateManager::push (rendBase+0x0265D0)
    const uint32_t expectedSmAddr = static_cast<uint32_t>(
        reinterpret_cast<uintptr_t>(rendBase + proffsets::renddx9::kGlobal_StateManager));
    uint32_t actualSmAddr = 0u;
    std::memcpy(&actualSmAddr, site + 2u, 4u);
    if (site[0] != 0x8Bu || site[1] != 0x0Du || actualSmAddr != expectedSmAddr ||
        !validateRel32Call(site + 6u, reinterpret_cast<uintptr_t>(rendBase + kUg_Fn_StateMgrPush))) {
        if (logFn) {
            logFn("LightManager: Undergrowth color pass site @ %p byte mismatch; skipping", site);
        }
        return false;
    }

    constexpr size_t kStubSize = 43u;
    uint8_t* stub = allocExecStub(g_ugStubPage, g_ugStubUsed, kStubSize);
    if (!stub) return false;

    //  +0: 89 F1                   mov ecx, esi
    stub[0] = 0x89u;
    stub[1] = 0xF1u;
    //  +2: E8 rel32                call fastUndergrowthColorPass
    writeRel32Instr(stub + 2u, 0xE8u, 5u, reinterpret_cast<const void*>(&fastUndergrowthColorPass));
    //  +7: 84 C0                   test al, al
    stub[7] = 0x84u;
    stub[8] = 0xC0u;
    //  +9: 74 10                   jz +16 (to +27)
    stub[9] = 0x74u;
    stub[10] = 0x10u;
    // +11: 8D 8E 00 03 00 00       lea ecx, [esi + 0x300]
    stub[11] = 0x8Du;
    stub[12] = 0x8Eu;
    stub[13] = 0x00u;
    stub[14] = 0x03u;
    stub[15] = 0x00u;
    stub[16] = 0x00u;
    // +17: E8 rel32                call Profiler::stop
    writeRel32Instr(stub + 17u, 0xE8u, 5u, rendBase + kUg_Fn_ProfilerStop);
    // +22: E9 rel32                jmp epilogue (0x14B04D)
    writeRel32Instr(stub + 22u, 0xE9u, 5u, rendBase + kUg_EpilogueRva);
    // +27: 8B 0D [g_StateManager]  mov ecx, [g_StateManager]
    stub[27] = 0x8Bu;
    stub[28] = 0x0Du;
    std::memcpy(stub + 29u, &expectedSmAddr, 4u);
    // +33: E8 rel32                call StateManager::push
    writeRel32Instr(stub + 33u, 0xE8u, 5u, rendBase + kUg_Fn_StateMgrPush);
    // +38: E9 rel32                jmp resume (0x14A517)
    writeRel32Instr(stub + 38u, 0xE9u, 5u, rendBase + kUg_ResumeFallbackRva);

    FlushInstructionCache(GetCurrentProcess(), stub, kStubSize);
    if (!patchRel32Jump(site, nullptr, 11u, stub, logFn, "Undergrowth::colorPass")) {
        return false;
    }
    protectExecStubReadOnly(g_ugStubPage);
    return true;
}

} // namespace

void initLightManagerOpt(HMODULE rendMod, const Config& cfg, LogFn logFn) {
    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_enabled = cfg.optLightFast && (rendMod != nullptr);
    g_logEnabled = cfg.logEnabled;
    g_profileEnabled = cfg.profileEnabled;
    g_lightMgrAttached = !g_enabled;
    g_vtblMismatchLogged = false;
    g_updateAttached = false;
    g_sphereAttached = false;
    g_gatherAttached = false;
    g_shadowAttached = false;
    g_shadowIOAttached = false;
    g_ugRadFixed = false;
    g_ugColorPassPatched = false;
    clearVisLightCache();
    clearUndergrowthPlans();
    g_logFn = logFn;
    if (g_enabled) {
        // Fix retail DICE bug in UndergrowthSystem::render (RendDX9+0x14A65B):
        // BoundingBox::recalculate stores origin-based radius (250-1500m) at [aabb+0x18] ([ebp-0xD8])
        // and center-based radius (~10m) at [aabb+0x1C] ([ebp-0xD4]). Passing origin radius forces
        // every visible grass cell to overlap every point light and run ObjectManager::testRay.
        static const uint8_t kUgRadExpected[6]    = {0x8B, 0x8D, 0x28, 0xFF, 0xFF, 0xFF};
        static const uint8_t kUgRadReplacement[6] = {0x8B, 0x8D, 0x2C, 0xFF, 0xFF, 0xFF};
        g_ugRadFixed = patchBytes(g_rendBase + proffsets::renddx9::kPatch_Undergrowth_LightRadius,
                                  kUgRadExpected, kUgRadReplacement, sizeof(kUgRadExpected),
                                  logFn, "Undergrowth::lightSphereRadius");
        g_ugColorPassPatched = installUndergrowthColorPassPatch(g_rendBase, logFn);
        if (logFn && (g_ugRadFixed || g_ugColorPassPatched)) {
            logFn("LightManager: Undergrowth patches installed (radFix=%d colorDirect=%d)",
                  g_ugRadFixed ? 1 : 0, g_ugColorPassPatched ? 1 : 0);
        }
    }
}

void tryAttachLightManagerHook() {
    if (!g_enabled || !g_rendBase) {
        g_lightMgrAttached = true;
        return;
    }
    if (g_lightMgrAttached) {
        return;
    }

    void* mgr = *reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_LightManager);
    if (!mgr) return;

    void** vtbl = *reinterpret_cast<void***>(mgr);
    if (!vtbl) return;

    void** expectedVtbl = reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kVtable_LightManager);
    if (vtbl != expectedVtbl) {
        if (!g_vtblMismatchLogged && g_logFn) {
            g_vtblMismatchLogged = true;
            g_logFn("LightManager hooks skipped: vtable mismatch (actual=%p expected=%p)",
                    vtbl, expectedVtbl);
        }
        g_lightMgrAttached = true;
        return;
    }

    using namespace proffsets::renddx9;
    patchVtblSlotExpected(vtbl, kSlot_LightMgr_Update,
                          g_rendBase + kFn_LightMgr_Update,
                          reinterpret_cast<void*>(&hookLightMgrUpdate),
                          reinterpret_cast<void**>(&g_origUpdate), "LightMgr::update", g_updateAttached);
    patchVtblSlotExpected(vtbl, kSlot_LightMgr_GatherForSphere,
                          g_rendBase + kFn_LightMgr_GatherForSphere,
                          reinterpret_cast<void*>(&hookGatherLightsForSphere),
                          reinterpret_cast<void**>(&g_origGatherSphere), "gatherLightsForSphere", g_sphereAttached);
    patchVtblSlotExpected(vtbl, kSlot_LightMgr_GatherForGeometry,
                          g_rendBase + kFn_LightMgr_GatherForGeometry,
                          reinterpret_cast<void*>(&hookGatherLightsForGeometry),
                          reinterpret_cast<void**>(&g_origGather), "gatherLightsForGeometry", g_gatherAttached);
    patchVtblSlotExpected(vtbl, kSlot_LightMgr_SampleShadow,
                          g_rendBase + kFn_LightMgr_SampleShadow,
                          reinterpret_cast<void*>(&hookSampleSimpleShadowMap),
                          reinterpret_cast<void**>(&g_origSampleShadow), "sampleSimpleShadowMap", g_shadowAttached);
    patchVtblSlotExpected(vtbl, kSlot_LightMgr_SampleShadowIO,
                          g_rendBase + kFn_LightMgr_SampleShadowIO,
                          reinterpret_cast<void*>(&hookSampleSimpleShadowMapIO),
                          reinterpret_cast<void**>(&g_origSampleShadowIO), "sampleSimpleShadowMapIO", g_shadowIOAttached);

    const int shadowHooks = (g_shadowAttached ? 1 : 0) + (g_shadowIOAttached ? 1 : 0);
    const bool anyAttached = g_updateAttached || g_sphereAttached || g_gatherAttached || g_shadowAttached || g_shadowIOAttached;
    g_lightMgrAttached = true;

    if (anyAttached && g_logFn) {
        g_logFn("LightManager Phase 1B/4C/T2 hooks installed (mgr=%p update=%d sphere=%d gather=%d origGather=%p shadowHooks=%d/2)",
                mgr, g_updateAttached ? 1 : 0, g_sphereAttached ? 1 : 0, g_gatherAttached ? 1 : 0,
                reinterpret_cast<void*>(g_origGather), shadowHooks);
    }
}

void resetLightManagerCaches() {
    clearVisLightCache();
    clearUndergrowthPlans();
}

void logLightManagerStats(LogFn logFn) {
    if (!logFn) return;
    const uint32_t sampleShadow = g_statSampleShadowCalls.load(std::memory_order_relaxed);
    const uint32_t sampleShadowIO = g_statSampleShadowIOCalls.load(std::memory_order_relaxed);
    if (g_statSphereFastSkips == 0 && g_statSpherePrefilterSkips == 0 && g_statSphereFullCalls == 0 &&
        g_statFastSkips == 0 && g_statGeomPrefilterSkips == 0 && g_statFullCalls == 0 &&
        g_statUgDirectCells == 0 && g_statUgEffectCells == 0 &&
        sampleShadow == 0u && sampleShadowIO == 0u) {
        return;
    }
    logFn("LightManager stats: fastSkips=%llu geomPrefSkips=%llu fullCalls=%llu sphereSkips=%llu spherePrefSkips=%llu sphereFull=%llu sampleShadow=%u sampleShadowIO=%u ug(frames=%llu direct=%llu effect=%llu)",
          static_cast<unsigned long long>(g_statFastSkips),
          static_cast<unsigned long long>(g_statGeomPrefilterSkips),
          static_cast<unsigned long long>(g_statFullCalls),
          static_cast<unsigned long long>(g_statSphereFastSkips),
          static_cast<unsigned long long>(g_statSpherePrefilterSkips),
          static_cast<unsigned long long>(g_statSphereFullCalls),
          sampleShadow,
          sampleShadowIO,
          static_cast<unsigned long long>(g_statUgFrames),
          static_cast<unsigned long long>(g_statUgDirectCells),
          static_cast<unsigned long long>(g_statUgEffectCells));
}

} // namespace propti
