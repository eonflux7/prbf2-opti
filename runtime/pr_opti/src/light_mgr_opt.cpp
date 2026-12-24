#include "light_mgr_opt.h"

#include <cstdint>

#include "pr_offsets.h"

namespace propti {

namespace {

template <typename T>
struct VC71Vector {
    uint32_t alval;
    T* first;
    T* last;
    T* end;
};

using FnGatherLightsForGeometry = void (__attribute__((thiscall)) *)(
    void* self,
    void* geometry,
    VC71Vector<void*>* out,
    uint32_t maxLights,
    uint32_t required,
    uint32_t forbidden,
    int occlusionTest);

using FnSampleShadowMap = float (__attribute__((thiscall)) *)(void* self, float x, float z);

uint8_t* g_rendBase = nullptr;
bool g_enabled = false;
bool g_attached = false;
bool g_vtblMismatchLogged = false;
bool g_gatherDone = false;
bool g_shadowDone = false;
bool g_shadowIODone = false;
bool g_gatherAttached = false;
bool g_shadowAttached = false;
bool g_shadowIOAttached = false;
LogFn g_logFn = nullptr;
FnGatherLightsForGeometry g_origGather = nullptr;
FnSampleShadowMap g_origSampleShadow = nullptr;
FnSampleShadowMap g_origSampleShadowIO = nullptr;

uint64_t g_statFastSkips = 0;
uint64_t g_statFullCalls = 0;
uint64_t g_statSampleShadowCalls = 0;
uint64_t g_statSampleShadowIOCalls = 0;

static_assert(
    proffsets::renddx9::kSlot_LightMgr_SampleShadowIO ==
        proffsets::renddx9::kSlot_LightMgr_SampleShadow + 1,
    "kSlot_LightMgr_SampleShadowIO must immediately follow kSlot_LightMgr_SampleShadow");

inline int fastFloorInt(float v) {
    // Reject NaN, Inf, and floats outside signed 32-bit int range.
    if (!(v >= -2147483648.0f && v < 2147483648.0f)) return 0;
    const int i = static_cast<int>(v);
    return i - (v < static_cast<float>(i) ? 1 : 0);
}

// Fast inline bilinear sampler for LightManager::sampleSimpleShadowMap (+0x2C4)
// Eliminates 8x CRT std::floor() + 4x virtual texel calls per query.
float __attribute__((thiscall)) hookSampleSimpleShadowMap(void* self, float x, float z) {
    ++g_statSampleShadowCalls;
    const auto* lm = static_cast<const uint8_t*>(self);
    const uint8_t* map = *reinterpret_cast<const uint8_t* const*>(lm + 0x190);
    if (!map) return g_origSampleShadow ? g_origSampleShadow(self, x, z) : 1.0f;

    const float limit = *reinterpret_cast<const float*>(lm + 0x194);
    if (!(x >= -limit)) x = -limit;
    else if (x > limit) x = limit;
    if (!(z >= -limit)) z = -limit;
    else if (z > limit) z = limit;

    x = x * 0.5f - 0.5f;
    z = z * 0.5f - 0.5f;
    const int ix0 = fastFloorInt(x);
    const int iz0 = fastFloorInt(z);
    const float fx = x - static_cast<float>(ix0);
    const float fz = z - static_cast<float>(iz0);
    const int ix1 = ix0 + 1;
    const int iz1 = iz0 + 1;

    const uint32_t stride = *reinterpret_cast<const uint32_t*>(lm + 0x1A8);
    const uint32_t colOrg = *reinterpret_cast<const uint32_t*>(lm + 0x1AC);
    const uint32_t rowOrg = *reinterpret_cast<const uint32_t*>(lm + 0x1B0);

    const uint32_t row0 = (static_cast<uint32_t>(iz0) + rowOrg) * stride + colOrg;
    const uint32_t row1 = (static_cast<uint32_t>(iz1) + rowOrg) * stride + colOrg;

    const int bx0 = ix0 >> 2;
    const int bx1 = ix1 >> 2;
    const unsigned sh0 = static_cast<unsigned>((ix0 & 3) << 1);
    const unsigned sh1 = static_cast<unsigned>((ix1 & 3) << 1);

    constexpr float kScale = 0.3333333432674408f;
    const float a = static_cast<float>((map[static_cast<int>(row0) + bx0] >> sh0) & 3u) * kScale;
    const float b = static_cast<float>((map[static_cast<int>(row0) + bx1] >> sh1) & 3u) * kScale;
    const float c = static_cast<float>((map[static_cast<int>(row1) + bx0] >> sh0) & 3u) * kScale;
    const float d = static_cast<float>((map[static_cast<int>(row1) + bx1] >> sh1) & 3u) * kScale;

    const float top = a + (b - a) * fx;
    const float bot = c + (d - c) * fx;
    return top + (bot - top) * fz;
}

// Fast inline bilinear sampler for LightManager::sampleSimpleShadowMapIO (+0x2C8)
float __attribute__((thiscall)) hookSampleSimpleShadowMapIO(void* self, float x, float z) {
    ++g_statSampleShadowIOCalls;
    const auto* lm = static_cast<const uint8_t*>(self);
    const uint32_t* words = *reinterpret_cast<const uint32_t* const*>(lm + 0x184);
    if (!words) return g_origSampleShadowIO ? g_origSampleShadowIO(self, x, z) : 1.0f;

    const float limit = *reinterpret_cast<const float*>(lm + 0x194);
    float tx = x;
    float tz = z;
    if (!(tx >= -limit)) tx = -limit;
    else if (tx > limit) tx = limit;
    if (!(tz >= -limit)) tz = -limit;
    else if (tz > limit) tz = limit;

    tx = tx * 0.5f - 0.5f;
    tz = tz * 0.5f - 0.5f;
    const int ix0 = fastFloorInt(tx);
    const int iz0 = fastFloorInt(tz);
    const float fx = tx - static_cast<float>(ix0);
    const float fz = tz - static_cast<float>(iz0);
    const int ix1 = ix0 + 1;
    const int iz1 = iz0 + 1;

    const uint32_t stride = *reinterpret_cast<const uint32_t*>(lm + 0x198);
    const uint32_t colOrg = *reinterpret_cast<const uint32_t*>(lm + 0x19C);
    const uint32_t rowOrg = *reinterpret_cast<const uint32_t*>(lm + 0x1A4);

    const uint32_t row0 = (static_cast<uint32_t>(iz0) + rowOrg) * stride + colOrg;
    const uint32_t row1 = (static_cast<uint32_t>(iz1) + rowOrg) * stride + colOrg;

    // Guard against signed underflow before shifting bit indices into words[].
    const int32_t bitA = static_cast<int32_t>(row0) + ix0;
    const int32_t bitB = static_cast<int32_t>(row0) + ix1;
    const int32_t bitC = static_cast<int32_t>(row1) + ix0;
    const int32_t bitD = static_cast<int32_t>(row1) + ix1;
    if (bitA < 0 || bitB < 0 || bitC < 0 || bitD < 0) {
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

    const float top = a + (b - a) * fx;
    const float bot = c + (d - c) * fx;
    return top + (bot - top) * fz;
}

void __attribute__((thiscall)) hookGatherLightsForGeometry(
    void* self,
    void* geometry,
    VC71Vector<void*>* out,
    uint32_t maxLights,
    uint32_t required,
    uint32_t forbidden,
    int occlusionTest) {
    // LightManager::visibleLights sits at +0x1D0 (VC71Vector<LightSource*>).
    // When empty, no point lights are in the frustum; clear out and skip all geometry/frustum work.
    auto* visLights = reinterpret_cast<const VC71Vector<void*>*>(
        static_cast<const uint8_t*>(self) + 0x1D0);
    if (!visLights->first || visLights->first == visLights->last) {
        if (out) out->last = out->first;
        ++g_statFastSkips;
        return;
    }
    ++g_statFullCalls;
    g_origGather(self, geometry, out, maxLights, required, forbidden, occlusionTest);
}

bool patchVtblSlotExpected(void** vtbl, int slot, void* expected, void* replacement,
                           void** outOrig, const char* label, bool& outAttached) {
    void* cur = vtbl[slot];
    if (cur == replacement) {
        outAttached = true;
        return true;
    }
    if (cur != expected) {
        if (g_logFn) {
            g_logFn("LightManager hook %s[%d]: actual %p != expected %p, skipping",
                    label, slot, cur, expected);
        }
        return false;
    }

    DWORD oldProt = 0;
    if (!VirtualProtect(&vtbl[slot], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        if (g_logFn) g_logFn("LightManager hook %s[%d]: VirtualProtect failed", label, slot);
        return false;
    }
    if (outOrig) *outOrig = cur;
    InterlockedExchangePointer(&vtbl[slot], replacement);
    VirtualProtect(&vtbl[slot], sizeof(void*), oldProt, &oldProt);
    outAttached = true;
    return true;
}

} // namespace

void initLightManagerOpt(HMODULE rendMod, const Config& cfg, LogFn logFn) {
    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_enabled = cfg.optLightFast && (rendMod != nullptr);
    g_attached = false;
    g_vtblMismatchLogged = false;
    g_gatherDone = false;
    g_shadowDone = false;
    g_shadowIODone = false;
    g_gatherAttached = false;
    g_shadowAttached = false;
    g_shadowIOAttached = false;
    g_logFn = logFn;
}

void tryAttachLightManagerHook() {
    if (!g_enabled || !g_rendBase) return;
    if (g_gatherDone && g_shadowDone && g_shadowIODone) return;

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
        return;
    }

    using namespace proffsets::renddx9;
    bool newlyTried = false;
    if (!g_gatherDone) {
        newlyTried = true;
        void* orig = nullptr;
        if (patchVtblSlotExpected(vtbl, kSlot_LightMgr_GatherForGeometry,
                                  g_rendBase + kFn_LightMgr_GatherForGeometry,
                                  reinterpret_cast<void*>(&hookGatherLightsForGeometry),
                                  &orig, "gatherLightsForGeometry", g_gatherAttached)) {
            if (orig) g_origGather = reinterpret_cast<FnGatherLightsForGeometry>(orig);
        }
        g_gatherDone = true;
    }

    if (!g_shadowDone) {
        newlyTried = true;
        void* orig = nullptr;
        if (patchVtblSlotExpected(vtbl, kSlot_LightMgr_SampleShadow,
                                  g_rendBase + kFn_LightMgr_SampleShadow,
                                  reinterpret_cast<void*>(&hookSampleSimpleShadowMap),
                                  &orig, "sampleSimpleShadowMap", g_shadowAttached)) {
            if (orig) g_origSampleShadow = reinterpret_cast<FnSampleShadowMap>(orig);
        }
        g_shadowDone = true;
    }

    if (!g_shadowIODone) {
        newlyTried = true;
        void* orig = nullptr;
        if (patchVtblSlotExpected(vtbl, kSlot_LightMgr_SampleShadowIO,
                                  g_rendBase + kFn_LightMgr_SampleShadowIO,
                                  reinterpret_cast<void*>(&hookSampleSimpleShadowMapIO),
                                  &orig, "sampleSimpleShadowMapIO", g_shadowIOAttached)) {
            if (orig) g_origSampleShadowIO = reinterpret_cast<FnSampleShadowMap>(orig);
        }
        g_shadowIODone = true;
    }

    const int shadowHooks = (g_shadowAttached ? 1 : 0) + (g_shadowIOAttached ? 1 : 0);
    g_attached = g_gatherAttached || g_shadowAttached || g_shadowIOAttached;

    if (newlyTried && g_attached && g_logFn) {
        g_logFn("LightManager Phase 1B/4C hooks installed (mgr=%p gather=%d origGather=%p shadowHooks=%d/2)",
                mgr, g_gatherAttached ? 1 : 0, reinterpret_cast<void*>(g_origGather), shadowHooks);
    }
}

void logLightManagerStats(LogFn logFn) {
    if (!logFn) return;
    if (g_statFastSkips == 0 && g_statFullCalls == 0 &&
        g_statSampleShadowCalls == 0 && g_statSampleShadowIOCalls == 0) {
        return;
    }
    logFn("LightManager stats: fastSkips=%llu fullCalls=%llu sampleShadow=%llu sampleShadowIO=%llu",
          static_cast<unsigned long long>(g_statFastSkips),
          static_cast<unsigned long long>(g_statFullCalls),
          static_cast<unsigned long long>(g_statSampleShadowCalls),
          static_cast<unsigned long long>(g_statSampleShadowIOCalls));
}

} // namespace propti
