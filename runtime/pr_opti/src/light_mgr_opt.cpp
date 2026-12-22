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

uint8_t* g_rendBase = nullptr;
bool g_enabled = false;
bool g_attached = false;
LogFn g_logFn = nullptr;
FnGatherLightsForGeometry g_origGather = nullptr;

uint64_t g_statFastSkips = 0;
uint64_t g_statFullCalls = 0;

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
    g_attached = true;

    if (g_logFn) {
        g_logFn("LightManager Phase 1B hook installed (mgr=%p origGather=%p)", mgr, cur);
    }
}

void logLightManagerStats(LogFn logFn) {
    if (!logFn || (g_statFastSkips == 0 && g_statFullCalls == 0)) return;
    logFn("LightManager stats: fastSkips=%llu fullCalls=%llu",
          static_cast<unsigned long long>(g_statFastSkips),
          static_cast<unsigned long long>(g_statFullCalls));
}

} // namespace propti
