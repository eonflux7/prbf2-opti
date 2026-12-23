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
LogFn g_logFn = nullptr;
FnGatherLightsForGeometry g_origGather = nullptr;
FnSampleShadowMap g_origSampleShadow = nullptr;
FnSampleShadowMap g_origSampleShadowIO = nullptr;

uint64_t g_statFastSkips = 0;
uint64_t g_statFullCalls = 0;

inline int fastFloorInt(float v) {
    const int i = static_cast<int>(v);
    return i - (v < static_cast<float>(i) ? 1 : 0);
}

// Fast inline bilinear sampler for LightManager::sampleSimpleShadowMap (+0x2C4)
// Eliminates 8x CRT std::floor() + 4x virtual texel calls per query.
float __attribute__((thiscall)) hookSampleSimpleShadowMap(void* self, float x, float z) {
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
    const auto* lm = static_cast<const uint8_t*>(self);
    const uint32_t* words = *reinterpret_cast<const uint32_t* const*>(lm + 0x184);
    if (!words) return g_origSampleShadowIO ? g_origSampleShadowIO(self, x, z) : 1.0f;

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

    const uint32_t stride = *reinterpret_cast<const uint32_t*>(lm + 0x198);
    const uint32_t colOrg = *reinterpret_cast<const uint32_t*>(lm + 0x19C);
    const uint32_t rowOrg = *reinterpret_cast<const uint32_t*>(lm + 0x1A4);

    const uint32_t row0 = (static_cast<uint32_t>(iz0) + rowOrg) * stride + colOrg;
    const uint32_t row1 = (static_cast<uint32_t>(iz1) + rowOrg) * stride + colOrg;

    const uint32_t bitA = row0 + static_cast<uint32_t>(ix0);
    const uint32_t bitB = row0 + static_cast<uint32_t>(ix1);
    const uint32_t bitC = row1 + static_cast<uint32_t>(ix0);
    const uint32_t bitD = row1 + static_cast<uint32_t>(ix1);

    const float a = ((words[bitA >> 5] >> (bitA & 31u)) & 1u) ? 1.0f : 0.0f;
    const float b = ((words[bitB >> 5] >> (bitB & 31u)) & 1u) ? 1.0f : 0.0f;
    const float c = ((words[bitC >> 5] >> (bitC & 31u)) & 1u) ? 1.0f : 0.0f;
    const float d = ((words[bitD >> 5] >> (bitD & 31u)) & 1u) ? 1.0f : 0.0f;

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

} // namespace

void initLightManagerOpt(HMODULE rendMod, const Config& cfg, LogFn logFn) {
    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_enabled = cfg.optLightFast && (rendMod != nullptr);
    g_attached = false;
    g_logFn = logFn;
}

void tryAttachLightManagerHook() {
    if (!g_enabled || g_attached || !g_rendBase) return;

    void* mgr = *reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_LightManager);
    if (!mgr) return;

    void** vtbl = *reinterpret_cast<void***>(mgr);
    if (!vtbl) return;

    constexpr int slot = proffsets::renddx9::kSlot_LightMgr_GatherForGeometry;
    void* cur = vtbl[slot];
    if (!cur || cur == reinterpret_cast<void*>(&hookGatherLightsForGeometry)) {
        g_attached = true;
        return;
    }

    DWORD oldProt = 0;
    if (!VirtualProtect(&vtbl[slot], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        g_attached = true;
        if (g_logFn) g_logFn("LightManager Phase 1B hook: VirtualProtect failed");
        return;
    }

    g_origGather = reinterpret_cast<FnGatherLightsForGeometry>(cur);
    vtbl[slot] = reinterpret_cast<void*>(&hookGatherLightsForGeometry);
    VirtualProtect(&vtbl[slot], sizeof(void*), oldProt, &oldProt);

    // Also install fast inline bilinear SimpleShadowMap samplers (+0x2C4, +0x2C8)
    int shadowHooks = 0;
    constexpr int sSlot = proffsets::renddx9::kSlot_LightMgr_SampleShadow;
    constexpr int ioSlot = proffsets::renddx9::kSlot_LightMgr_SampleShadowIO;
    DWORD oldProt2 = 0;
    if (VirtualProtect(&vtbl[sSlot], 2 * sizeof(void*), PAGE_READWRITE, &oldProt2)) {
        if (vtbl[sSlot] && vtbl[sSlot] != reinterpret_cast<void*>(&hookSampleSimpleShadowMap)) {
            g_origSampleShadow = reinterpret_cast<FnSampleShadowMap>(vtbl[sSlot]);
            vtbl[sSlot] = reinterpret_cast<void*>(&hookSampleSimpleShadowMap);
            ++shadowHooks;
        }
        if (vtbl[ioSlot] && vtbl[ioSlot] != reinterpret_cast<void*>(&hookSampleSimpleShadowMapIO)) {
            g_origSampleShadowIO = reinterpret_cast<FnSampleShadowMap>(vtbl[ioSlot]);
            vtbl[ioSlot] = reinterpret_cast<void*>(&hookSampleSimpleShadowMapIO);
            ++shadowHooks;
        }
        VirtualProtect(&vtbl[sSlot], 2 * sizeof(void*), oldProt2, &oldProt2);
    }
    g_attached = true;

    if (g_logFn) {
        g_logFn("LightManager Phase 1B/4C hooks installed (mgr=%p origGather=%p shadowHooks=%d/2)", mgr, cur, shadowHooks);
    }
}

void logLightManagerStats(LogFn logFn) {
    if (!logFn || (g_statFastSkips == 0 && g_statFullCalls == 0)) return;
    logFn("LightManager stats: fastSkips=%llu fullCalls=%llu",
          static_cast<unsigned long long>(g_statFastSkips),
          static_cast<unsigned long long>(g_statFullCalls));
}

} // namespace propti
