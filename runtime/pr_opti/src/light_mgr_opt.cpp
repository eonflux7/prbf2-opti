#include "light_mgr_opt.h"

#include <atomic>
#include <cmath>
#include <cstdint>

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
bool g_updateDone = false;
bool g_sphereDone = false;
bool g_gatherDone = false;
bool g_shadowDone = false;
bool g_shadowIODone = false;
bool g_updateAttached = false;
bool g_sphereAttached = false;
bool g_gatherAttached = false;
bool g_shadowAttached = false;
bool g_shadowIOAttached = false;
bool g_ugRadFixed = false;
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
alignas(64) std::atomic<uint32_t> g_statSampleShadowCalls{0};
alignas(64) std::atomic<uint32_t> g_statSampleShadowIOCalls{0};

// 100% lossless bounding-sphere pre-filter over LightManager::visibleLights, rebuilt directly
// on every LightManager::update (+0x10) call. Avoids allocating temp vectors, sorting, and
// running ObjectManager::testRay when zero visible lights overlap the queried sphere/geometry.
constexpr size_t kMaxCachedVisLights = 64u;
struct CachedVisLight {
    float x;
    float y;
    float z;
    float radius;
};
CachedVisLight g_visLightCache[kMaxCachedVisLights]{};
size_t g_cacheCount = 0u;
bool g_cacheValid = false;
void* g_cacheMgr = nullptr;
void* const* g_cacheFirst = nullptr;
void* const* g_cacheLast = nullptr;
void* g_cacheFirstLight = nullptr;
void* g_cacheLastLight = nullptr;

inline void clearVisLightCache() noexcept {
    g_cacheValid = false;
    g_cacheCount = 0u;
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
    for (size_t i = 0u; i < count; ++i) {
        void* light = visLights->first[i];
        if (!light) return false;
        void** vtbl = *reinterpret_cast<void***>(light);
        if (!vtbl) return false;
        const float r = reinterpret_cast<FnGetFloat>(vtbl[0x90 / 4])(light);
        const Vec3* p = reinterpret_cast<FnGetVec3Ptr>(vtbl[0x68 / 4])(light);
        if (!p || !std::isfinite(r) || r < 0.0f ||
            !std::isfinite(p->x) || !std::isfinite(p->y) || !std::isfinite(p->z)) {
            return false;
        }
        g_visLightCache[i] = CachedVisLight{p->x, p->y, p->z, r};
    }

    g_cacheMgr = mgr;
    g_cacheCount = count;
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

inline bool anyCachedLightOverlapsSphere(float px, float py, float pz, float radius) noexcept {
    if (!(radius >= 0.0f) || !std::isfinite(px) || !std::isfinite(py) || !std::isfinite(pz)) {
        return true; // fall back conservatively on NaN/negative radius
    }
    for (size_t i = 0u; i < g_cacheCount; ++i) {
        const CachedVisLight& L = g_visLightCache[i];
        const float dx = px - L.x;
        const float dy = py - L.y;
        const float dz = pz - L.z;
        const float sumR = L.radius + radius;
        if (dx * dx + dy * dy + dz * dz <= sumR * sumR) {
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

    const int bx0 = g.ix0 >> 2;
    const int bx1 = g.ix1 >> 2;
    // Guard against signed underflow before indexing map[].
    const int32_t idxA = static_cast<int32_t>(g.row0) + bx0;
    const int32_t idxB = static_cast<int32_t>(g.row0) + bx1;
    const int32_t idxC = static_cast<int32_t>(g.row1) + bx0;
    const int32_t idxD = static_cast<int32_t>(g.row1) + bx1;
    if ((idxA | idxB | idxC | idxD) < 0) {
        return g_origSampleShadow ? g_origSampleShadow(self, x, z) : 1.0f;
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

    const float limit = *reinterpret_cast<const float*>(lm + kLightMgr_ShadowLimitOff);
    if (!(limit > 0.0f) || !std::isfinite(x) || !std::isfinite(z)) {
        return g_origSampleShadowIO ? g_origSampleShadowIO(self, x, z) : 1.0f;
    }
    const uint32_t stride = *reinterpret_cast<const uint32_t*>(lm + kLightMgr_ShadowIoStrideOff);
    const uint32_t colOrg = *reinterpret_cast<const uint32_t*>(lm + kLightMgr_ShadowIoColOrgOff);
    const uint32_t rowOrg = *reinterpret_cast<const uint32_t*>(lm + kLightMgr_ShadowIoRowOrgOff);
    const SimpleShadowGridSample g = computeSimpleShadowGrid(x, z, limit, stride, colOrg, rowOrg);

    // Guard against signed underflow before shifting bit indices into words[].
    const int32_t bitA = static_cast<int32_t>(g.row0) + g.ix0;
    const int32_t bitB = static_cast<int32_t>(g.row0) + g.ix1;
    const int32_t bitC = static_cast<int32_t>(g.row1) + g.ix0;
    const int32_t bitD = static_cast<int32_t>(g.row1) + g.ix1;
    if ((bitA | bitB | bitC | bitD) < 0) {
        return g_origSampleShadowIO ? g_origSampleShadowIO(self, x, z) : 1.0f;
    }

    const uint32_t uA = static_cast<uint32_t>(bitA);
    const uint32_t uB = static_cast<uint32_t>(bitB);
    const uint32_t uC = static_cast<uint32_t>(bitC);
    const uint32_t uD = static_cast<uint32_t>(bitD);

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
                    if (mat && std::isfinite(r) && !anyCachedLightOverlapsSphere(mat[12], mat[13], mat[14], r)) {
                        if (g_logEnabled) ++g_statGeomPrefilterSkips;
                        return;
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
                !anyCachedLightOverlapsSphere(pos[0], pos[1], pos[2], radius)) {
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

} // namespace

void initLightManagerOpt(HMODULE rendMod, const Config& cfg, LogFn logFn) {
    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_enabled = cfg.optLightFast && (rendMod != nullptr);
    g_logEnabled = cfg.logEnabled;
    g_profileEnabled = cfg.profileEnabled;
    g_lightMgrAttached = !g_enabled;
    g_vtblMismatchLogged = false;
    g_updateDone = false;
    g_sphereDone = false;
    g_gatherDone = false;
    g_shadowDone = false;
    g_shadowIODone = false;
    g_updateAttached = false;
    g_sphereAttached = false;
    g_gatherAttached = false;
    g_shadowAttached = false;
    g_shadowIOAttached = false;
    g_ugRadFixed = false;
    clearVisLightCache();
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
        if (g_ugRadFixed && logFn) {
            logFn("LightManager: patched Undergrowth light sphere radius [ebp-0xd8]->[ebp-0xd4] at %p",
                  g_rendBase + proffsets::renddx9::kPatch_Undergrowth_LightRadius);
        }
    }
}

void tryAttachLightManagerHook() {
    if (!g_enabled || !g_rendBase) {
        g_lightMgrAttached = true;
        return;
    }
    if (g_updateDone && g_sphereDone && g_gatherDone && g_shadowDone && g_shadowIODone) {
        g_lightMgrAttached = true;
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
    bool newlyTried = false;
    if (!g_updateDone) {
        newlyTried = true;
        patchVtblSlotExpected(vtbl, kSlot_LightMgr_Update,
                              g_rendBase + kFn_LightMgr_Update,
                              reinterpret_cast<void*>(&hookLightMgrUpdate),
                              reinterpret_cast<void**>(&g_origUpdate), "LightMgr::update", g_updateAttached);
        g_updateDone = true;
    }
    if (!g_sphereDone) {
        newlyTried = true;
        patchVtblSlotExpected(vtbl, kSlot_LightMgr_GatherForSphere,
                              g_rendBase + kFn_LightMgr_GatherForSphere,
                              reinterpret_cast<void*>(&hookGatherLightsForSphere),
                              reinterpret_cast<void**>(&g_origGatherSphere), "gatherLightsForSphere", g_sphereAttached);
        g_sphereDone = true;
    }
    if (!g_gatherDone) {
        newlyTried = true;
        patchVtblSlotExpected(vtbl, kSlot_LightMgr_GatherForGeometry,
                              g_rendBase + kFn_LightMgr_GatherForGeometry,
                              reinterpret_cast<void*>(&hookGatherLightsForGeometry),
                              reinterpret_cast<void**>(&g_origGather), "gatherLightsForGeometry", g_gatherAttached);
        g_gatherDone = true;
    }

    if (!g_shadowDone) {
        newlyTried = true;
        patchVtblSlotExpected(vtbl, kSlot_LightMgr_SampleShadow,
                              g_rendBase + kFn_LightMgr_SampleShadow,
                              reinterpret_cast<void*>(&hookSampleSimpleShadowMap),
                              reinterpret_cast<void**>(&g_origSampleShadow), "sampleSimpleShadowMap", g_shadowAttached);
        g_shadowDone = true;
    }

    if (!g_shadowIODone) {
        newlyTried = true;
        patchVtblSlotExpected(vtbl, kSlot_LightMgr_SampleShadowIO,
                              g_rendBase + kFn_LightMgr_SampleShadowIO,
                              reinterpret_cast<void*>(&hookSampleSimpleShadowMapIO),
                              reinterpret_cast<void**>(&g_origSampleShadowIO), "sampleSimpleShadowMapIO", g_shadowIOAttached);
        g_shadowIODone = true;
    }

    const int shadowHooks = (g_shadowAttached ? 1 : 0) + (g_shadowIOAttached ? 1 : 0);
    const bool anyAttached = g_updateAttached || g_sphereAttached || g_gatherAttached || g_shadowAttached || g_shadowIOAttached;
    g_lightMgrAttached = true;

    if (newlyTried && anyAttached && g_logFn) {
        g_logFn("LightManager Phase 1B/4C/T2 hooks installed (mgr=%p update=%d sphere=%d gather=%d origGather=%p shadowHooks=%d/2)",
                mgr, g_updateAttached ? 1 : 0, g_sphereAttached ? 1 : 0, g_gatherAttached ? 1 : 0,
                reinterpret_cast<void*>(g_origGather), shadowHooks);
    }
}

void resetLightManagerCaches() {
    clearVisLightCache();
}

void logLightManagerStats(LogFn logFn) {
    if (!logFn) return;
    const uint32_t sampleShadow = g_statSampleShadowCalls.load(std::memory_order_relaxed);
    const uint32_t sampleShadowIO = g_statSampleShadowIOCalls.load(std::memory_order_relaxed);
    if (g_statSphereFastSkips == 0 && g_statSpherePrefilterSkips == 0 && g_statSphereFullCalls == 0 &&
        g_statFastSkips == 0 && g_statGeomPrefilterSkips == 0 && g_statFullCalls == 0 &&
        sampleShadow == 0u && sampleShadowIO == 0u) {
        return;
    }
    logFn("LightManager stats: fastSkips=%llu geomPrefSkips=%llu fullCalls=%llu sphereSkips=%llu spherePrefSkips=%llu sphereFull=%llu sampleShadow=%u sampleShadowIO=%u",
          static_cast<unsigned long long>(g_statFastSkips),
          static_cast<unsigned long long>(g_statGeomPrefilterSkips),
          static_cast<unsigned long long>(g_statFullCalls),
          static_cast<unsigned long long>(g_statSphereFastSkips),
          static_cast<unsigned long long>(g_statSpherePrefilterSkips),
          static_cast<unsigned long long>(g_statSphereFullCalls),
          sampleShadow,
          sampleShadowIO);
}

} // namespace propti
