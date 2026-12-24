#include "terrain_opt.h"

#include <cstdint>
#include <cstring>

#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"

namespace propti {

namespace {

using FnTerrainVoid = void(__attribute__((thiscall))*)(void* self);
using FnEffectSetTechnique = uint8_t(__attribute__((thiscall))*)(void* self, const VC71String* name);
using FnParamSetPtr = void(__attribute__((thiscall))*)(void* param, const void* val, uint32_t unused0);
using FnParamSetFloat = void(__attribute__((thiscall))*)(void* param, float val);
using FnD3dxGetCurrentTechnique = const void*(__stdcall*)(const void* d3dx);
using FnD3dxSetTechnique = HRESULT(__stdcall*)(const void* d3dx, const void* techHandle);

uint8_t* g_stubPage = nullptr;
size_t g_stubOffset = 0;

FnTerrainVoid g_origDrawMain = nullptr;
FnTerrainVoid g_origDrawFinal = nullptr;
FnEffectSetTechnique g_origSetTechnique = nullptr;

struct TechCacheEntry {
    const void* self;
    const void* d3dx;
    const void* techPtr;
};
constexpr size_t kTechCacheSize = 64u;
TechCacheEntry g_techCache[kTechCacheSize] = {};

struct TexParamSlot {
    bool valid = false;
    const void* param = nullptr;
    const void* val = nullptr;
};

struct TerrainParamCache {
    bool active = false;
    TexParamSlot tex0;
    TexParamSlot tex5;
    bool scaleValid = false;
    bool colorValid = false;
    const void* scaleParam = nullptr;
    uint32_t scaleBits = 0;
    const void* colorParam = nullptr;
    uint32_t colorBits0 = 0;
    uint32_t colorBits1 = 0;
};
TerrainParamCache g_paramCache{};

uint64_t g_techSkip = 0;
uint64_t g_techFastSet = 0;
uint64_t g_techMiss = 0;
uint64_t g_paramSkip = 0;
uint64_t g_paramCall = 0;

inline bool vc71StringEquals(const VC71String* a, const VC71String* b) {
    if (!a || !b) return false;
    if (a->size != b->size) return false;
    if (a->size == 0) return true;
    const char* pa = a->c_str();
    const char* pb = b->c_str();
    if (!pa || !pb) return false;
    return std::memcmp(pa, pb, a->size) == 0;
}

inline void resetParamCache() {
    g_paramCache.tex0.valid = false;
    g_paramCache.tex5.valid = false;
    g_paramCache.scaleValid = false;
    g_paramCache.colorValid = false;
}

struct ParamCacheScope {
    bool prev;
    ParamCacheScope() : prev(g_paramCache.active) {
        resetParamCache();
        g_paramCache.active = true;
    }
    ~ParamCacheScope() {
        resetParamCache();
        g_paramCache.active = prev;
    }
    ParamCacheScope(const ParamCacheScope&) = delete;
    ParamCacheScope& operator=(const ParamCacheScope&) = delete;
};

// ---------------------------------------------------------------------------
// T2: Global Effect::setTechnique 64-entry direct-mapped cache
// ---------------------------------------------------------------------------
uint8_t __attribute__((thiscall)) hookEffectSetTechnique(void* self, const VC71String* name) {
    if (!self || !name) {
        return g_origSetTechnique(self, name);
    }

    const auto* bytes = static_cast<const uint8_t*>(self);
    const void* d3dx = *reinterpret_cast<void* const*>(bytes + 0x08);
    const void* techPtr = *reinterpret_cast<void* const*>(bytes + 0x34);
    const size_t idx = (reinterpret_cast<uintptr_t>(self) >> 5) & (kTechCacheSize - 1u);
    TechCacheEntry& slot = g_techCache[idx];

    if (d3dx && techPtr &&
        slot.self == self && slot.d3dx == d3dx && slot.techPtr == techPtr &&
        vc71StringEquals(reinterpret_cast<const VC71String*>(bytes + 0x38), name)) {
        const void* wantHandle = *reinterpret_cast<void* const*>(
            static_cast<const uint8_t*>(techPtr) + 0x1C);
        void** d3dxVtbl = *reinterpret_cast<void***>(const_cast<void*>(d3dx));
        if (wantHandle && d3dxVtbl) {
            // ID3DXEffect::SetTechnique is at +0xE8, GetCurrentTechnique at +0xEC (d3dx9effect.h).
            auto getCurTech = reinterpret_cast<FnD3dxGetCurrentTechnique>(d3dxVtbl[0xEC / 4]);
            if (getCurTech(d3dx) == wantHandle) {
                ++g_techSkip;
                return 1;
            }
            auto setTech = reinterpret_cast<FnD3dxSetTechnique>(d3dxVtbl[0xE8 / 4]);
            if (SUCCEEDED(setTech(d3dx, wantHandle))) {
                ++g_techFastSet;
                return 1;
            }
        }
    }

    const uint8_t ok = g_origSetTechnique(self, name);
    if (ok) {
        slot.self = self;
        slot.d3dx = *reinterpret_cast<void* const*>(bytes + 0x08);
        slot.techPtr = *reinterpret_cast<void* const*>(bytes + 0x34);
    }
    ++g_techMiss;
    return ok;
}

bool installEffectSetTechniqueDetour(uint8_t* rendBase, TerrainOptLogFn logFn) {
    static const uint8_t kExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00};
    uint8_t* site = rendBase + proffsets::renddx9::kFn_Effect_SetTechnique;
    if (!isReadable(site, sizeof(kExpected)) || std::memcmp(site, kExpected, sizeof(kExpected)) != 0) {
        if (logFn) logFn("terrain_opt skip Effect::setTechnique: prologue mismatch at %p", site);
        return false;
    }

    uint8_t* tramp = allocExecStub(g_stubPage, g_stubOffset, 14);
    if (!tramp) {
        if (logFn) logFn("terrain_opt skip Effect::setTechnique: stub alloc failed");
        return false;
    }

    std::memcpy(tramp, kExpected, sizeof(kExpected));
    tramp[9] = 0xE9;
    int32_t backRel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(site + 9) - reinterpret_cast<uintptr_t>(tramp + 14));
    std::memcpy(tramp + 10, &backRel, 4);
    FlushInstructionCache(GetCurrentProcess(), tramp, 14);

    DWORD oldProt = 0;
    if (!VirtualProtect(site, 9, PAGE_EXECUTE_READWRITE, &oldProt)) {
        if (logFn) logFn("terrain_opt skip Effect::setTechnique: VirtualProtect failed");
        return false;
    }
    g_origSetTechnique = reinterpret_cast<FnEffectSetTechnique>(tramp);
    site[0] = 0xE9;
    int32_t hookRel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(&hookEffectSetTechnique) - reinterpret_cast<uintptr_t>(site + 5));
    std::memcpy(site + 1, &hookRel, 4);
    site[5] = 0x90;
    site[6] = 0x90;
    site[7] = 0x90;
    site[8] = 0x90;
    VirtualProtect(site, 9, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), site, 9);
    return true;
}

// ---------------------------------------------------------------------------
// T3: Per-patch EffectParameter::setValue deduplication in drawMain/drawFinal
// ---------------------------------------------------------------------------
void __attribute__((thiscall)) hookTerrainDrawMain(void* self) {
    ParamCacheScope scope;
    g_origDrawMain(self);
}

void __attribute__((thiscall)) hookTerrainDrawFinal(void* self) {
    ParamCacheScope scope;
    g_origDrawFinal(self);
}

inline void terrainSetTexCached(TexParamSlot& slot, void* param, void** vptr, const void* val) {
    if (g_paramCache.active && slot.valid && slot.param == param && slot.val == val) {
        ++g_paramSkip;
        return;
    }
    if (g_paramCache.active) {
        slot.valid = true;
        slot.param = param;
        slot.val = val;
    }
    ++g_paramCall;
    auto fn = reinterpret_cast<FnParamSetPtr>(vptr[0x18 / 4]);
    fn(param, val, 0u);
}

void __attribute__((fastcall)) terrainSetTex0Cached(void* param, void** vptr, const void* val) {
    terrainSetTexCached(g_paramCache.tex0, param, vptr, val);
}

void __attribute__((fastcall)) terrainSetTex5Cached(void* param, void** vptr, const void* val) {
    terrainSetTexCached(g_paramCache.tex5, param, vptr, val);
}

void __attribute__((fastcall)) terrainSetScaleUVCached(void* param, void** vptr, float val) {
    uint32_t bits = 0;
    std::memcpy(&bits, &val, 4);
    if (g_paramCache.active && g_paramCache.scaleValid &&
        g_paramCache.scaleParam == param && g_paramCache.scaleBits == bits) {
        ++g_paramSkip;
        return;
    }
    if (g_paramCache.active) {
        g_paramCache.scaleValid = true;
        g_paramCache.scaleParam = param;
        g_paramCache.scaleBits = bits;
    }
    ++g_paramCall;
    auto fn = reinterpret_cast<FnParamSetFloat>(vptr[0x24 / 4]);
    fn(param, val);
}

void __attribute__((fastcall)) terrainSetColorLightCached(void* param, const float* xy, void** vptr) {
    uint32_t b0 = 0;
    uint32_t b1 = 0;
    std::memcpy(&b0, &xy[0], 4);
    std::memcpy(&b1, &xy[1], 4);
    if (g_paramCache.active && g_paramCache.colorValid &&
        g_paramCache.colorParam == param &&
        g_paramCache.colorBits0 == b0 && g_paramCache.colorBits1 == b1) {
        ++g_paramSkip;
        return;
    }
    if (g_paramCache.active) {
        g_paramCache.colorValid = true;
        g_paramCache.colorParam = param;
        g_paramCache.colorBits0 = b0;
        g_paramCache.colorBits1 = b1;
    }
    ++g_paramCall;
    auto fn = reinterpret_cast<FnParamSetPtr>(vptr[0x18 / 4]);
    fn(param, xy, 0u);
}

// Stub for `6A 00 50 FF 52 18` (ecx=param, edx=vptr, eax=val) -> call __fastcall(param, vptr, val); ret
uint8_t* buildTexStub(void* helper) {
    uint8_t* s = allocExecStub(g_stubPage, g_stubOffset, 7);
    if (!s) return nullptr;
    s[0] = 0x50; // push eax
    s[1] = 0xE8; // call helper
    int32_t rel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(helper) - reinterpret_cast<uintptr_t>(s + 6));
    std::memcpy(s + 2, &rel, 4);
    s[6] = 0xC3; // ret
    FlushInstructionCache(GetCurrentProcess(), s, 7);
    return s;
}

// Stub for `D9 1C 24 FF 52 24` (ecx=param, edx=vptr, ST0=val, [esp+4]=scratch slot) -> fstp [esp+4]; jmp helper
uint8_t* buildScaleStub(void* helper) {
    uint8_t* s = allocExecStub(g_stubPage, g_stubOffset, 9);
    if (!s) return nullptr;
    s[0] = 0xD9; // fstp dword ptr [esp+4]
    s[1] = 0x5C;
    s[2] = 0x24;
    s[3] = 0x04;
    s[4] = 0xE9; // jmp helper (__fastcall ret 4 pops caller's scratch slot)
    int32_t rel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(helper) - reinterpret_cast<uintptr_t>(s + 9));
    std::memcpy(s + 5, &rel, 4);
    FlushInstructionCache(GetCurrentProcess(), s, 9);
    return s;
}

// Stub for `8D 55 disp8 52 FF 50 18` (ecx=param, eax=vptr, [esp+4]=unused 0)
// -> lea edx, [ebp+disp8]; push eax; call helper; ret 4
uint8_t* buildColorStub(uint8_t disp8, void* helper) {
    uint8_t* s = allocExecStub(g_stubPage, g_stubOffset, 12);
    if (!s) return nullptr;
    s[0] = 0x8D; // lea edx, [ebp + disp8]
    s[1] = 0x55;
    s[2] = disp8;
    s[3] = 0x50; // push eax (vptr)
    s[4] = 0xE8; // call helper (__fastcall ret 4 pops vptr)
    int32_t rel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(helper) - reinterpret_cast<uintptr_t>(s + 9));
    std::memcpy(s + 5, &rel, 4);
    s[9] = 0xC2;  // ret 4 (pops caller's push 0)
    s[10] = 0x04;
    s[11] = 0x00;
    FlushInstructionCache(GetCurrentProcess(), s, 12);
    return s;
}

bool validateTerrainCall(uint8_t* base, uintptr_t callSiteRva, uintptr_t expectedTargetRva,
                         const char* label, TerrainOptLogFn logFn) {
    uint8_t* site = base + callSiteRva;
    const uintptr_t expectedTarget = reinterpret_cast<uintptr_t>(base + expectedTargetRva);
    if (!validateRel32Call(site, expectedTarget)) {
        if (logFn) {
            logFn("terrain_opt skip %s @ +0x%X: call validation failed",
                  label, static_cast<unsigned>(callSiteRva));
        }
        return false;
    }
    return true;
}

bool validateBytes(uint8_t* site, const uint8_t* expected, size_t len,
                   const char* label, TerrainOptLogFn logFn) {
    if (len < 5 || !isReadable(site, len) || std::memcmp(site, expected, len) != 0) {
        if (logFn) logFn("terrain_opt skip %s: byte mismatch at %p", label, site);
        return false;
    }
    return true;
}

int installParamDedupHooks(uint8_t* rendBase, TerrainOptLogFn logFn) {
    static const uint8_t kTexSite[6] = {0x6A, 0x00, 0x50, 0xFF, 0x52, 0x18};
    static const uint8_t kScaleSite[6] = {0xD9, 0x1C, 0x24, 0xFF, 0x52, 0x24};
    static const uint8_t kColorDrawSite[7] = {0x8D, 0x55, 0xC4, 0x52, 0xFF, 0x50, 0x18};
    static const uint8_t kColorFinalSite[7] = {0x8D, 0x55, 0x98, 0x52, 0xFF, 0x50, 0x18};

    // Phase 1: validate all call sites and byte-patch sites before patching anything.
    const bool mainCallValid = validateTerrainCall(
        rendBase,
        proffsets::renddx9::kCallSite_Terrain_DrawMain,
        proffsets::renddx9::kFn_Terrain_DrawMain,
        "Terrain::drawMain",
        logFn);
    const bool finalCallValid = validateTerrainCall(
        rendBase,
        proffsets::renddx9::kCallSite_Terrain_DrawFinal,
        proffsets::renddx9::kFn_Terrain_DrawFinal,
        "Terrain::drawFinal",
        logFn);

    const bool mainTex0Valid = validateBytes(
        rendBase + proffsets::renddx9::kPatch_Terrain_DrawMainTex0,
        kTexSite, sizeof(kTexSite), "drawMain tex0", logFn);
    const bool mainScaleValid = validateBytes(
        rendBase + proffsets::renddx9::kPatch_QuadPatch_DrawScaleUV,
        kScaleSite, sizeof(kScaleSite), "QP::draw scaleBaseUV", logFn);
    const bool mainColorValid = validateBytes(
        rendBase + proffsets::renddx9::kPatch_QuadPatch_DrawColorLight,
        kColorDrawSite, sizeof(kColorDrawSite), "QP::draw colorLightTex", logFn);

    const bool finalTex0Valid = validateBytes(
        rendBase + proffsets::renddx9::kPatch_Terrain_DrawFinalTex0,
        kTexSite, sizeof(kTexSite), "drawFinal tex0", logFn);
    const bool finalTex5Valid = validateBytes(
        rendBase + proffsets::renddx9::kPatch_Terrain_DrawFinalTex5,
        kTexSite, sizeof(kTexSite), "drawFinal tex5", logFn);
    const bool finalScaleValid = validateBytes(
        rendBase + proffsets::renddx9::kPatch_QuadPatch_DrawFinalScale,
        kScaleSite, sizeof(kScaleSite), "QP::drawFinal scaleBaseUV", logFn);
    const bool finalColorValid = validateBytes(
        rendBase + proffsets::renddx9::kPatch_QuadPatch_DrawFinalColor,
        kColorFinalSite, sizeof(kColorFinalSite), "QP::drawFinal colorLightTex", logFn);

    const bool mainGroupReady = mainCallValid && mainTex0Valid && mainScaleValid && mainColorValid;
    const bool finalGroupReady = finalCallValid && finalTex0Valid && finalTex5Valid && finalScaleValid && finalColorValid;
    if (!mainGroupReady && !finalGroupReady) return 0;

    uint8_t* tex0Stub = buildTexStub(reinterpret_cast<void*>(&terrainSetTex0Cached));
    uint8_t* tex5Stub = finalGroupReady ? buildTexStub(reinterpret_cast<void*>(&terrainSetTex5Cached)) : nullptr;
    uint8_t* scaleStub = buildScaleStub(reinterpret_cast<void*>(&terrainSetScaleUVCached));
    uint8_t* colorDrawStub = mainGroupReady ? buildColorStub(0xC4, reinterpret_cast<void*>(&terrainSetColorLightCached)) : nullptr;
    uint8_t* colorFinalStub = finalGroupReady ? buildColorStub(0x98, reinterpret_cast<void*>(&terrainSetColorLightCached)) : nullptr;

    const bool mainStubsOk = mainGroupReady && tex0Stub && scaleStub && colorDrawStub;
    const bool finalStubsOk = finalGroupReady && tex0Stub && tex5Stub && scaleStub && colorFinalStub;
    if (!mainStubsOk && !finalStubsOk) return 0;

    // Phase 2: apply validated patches.
    int ok = 0;
    if (mainStubsOk) {
        const bool mainOk = patchRel32Call(
            rendBase + proffsets::renddx9::kCallSite_Terrain_DrawMain,
            reinterpret_cast<uintptr_t>(rendBase + proffsets::renddx9::kFn_Terrain_DrawMain),
            reinterpret_cast<const void*>(&hookTerrainDrawMain),
            reinterpret_cast<void**>(&g_origDrawMain),
            logFn,
            "Terrain::drawMain");
        if (mainOk) {
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_Terrain_DrawMainTex0,
                                   kTexSite, sizeof(kTexSite), tex0Stub, logFn, "drawMain tex0") ? 1 : 0;
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_QuadPatch_DrawScaleUV,
                                   kScaleSite, sizeof(kScaleSite), scaleStub, logFn, "QP::draw scaleBaseUV") ? 1 : 0;
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_QuadPatch_DrawColorLight,
                                   kColorDrawSite, sizeof(kColorDrawSite), colorDrawStub, logFn, "QP::draw colorLightTex") ? 1 : 0;
        }
    }
    if (finalStubsOk) {
        const bool finalOk = patchRel32Call(
            rendBase + proffsets::renddx9::kCallSite_Terrain_DrawFinal,
            reinterpret_cast<uintptr_t>(rendBase + proffsets::renddx9::kFn_Terrain_DrawFinal),
            reinterpret_cast<const void*>(&hookTerrainDrawFinal),
            reinterpret_cast<void**>(&g_origDrawFinal),
            logFn,
            "Terrain::drawFinal");
        if (finalOk) {
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_Terrain_DrawFinalTex0,
                                   kTexSite, sizeof(kTexSite), tex0Stub, logFn, "drawFinal tex0") ? 1 : 0;
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_Terrain_DrawFinalTex5,
                                   kTexSite, sizeof(kTexSite), tex5Stub, logFn, "drawFinal tex5") ? 1 : 0;
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_QuadPatch_DrawFinalScale,
                                   kScaleSite, sizeof(kScaleSite), scaleStub, logFn, "QP::drawFinal scaleBaseUV") ? 1 : 0;
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_QuadPatch_DrawFinalColor,
                                   kColorFinalSite, sizeof(kColorFinalSite), colorFinalStub, logFn, "QP::drawFinal colorLightTex") ? 1 : 0;
        }
    }
    return ok;
}

} // namespace

bool installTerrainOptHooks(HMODULE rendMod, const Config& cfg, TerrainOptLogFn logFn) {
    if (!rendMod || !cfg.optTerrain) return false;

    uint8_t* rendBase = reinterpret_cast<uint8_t*>(rendMod);

    std::memset(g_techCache, 0, sizeof(g_techCache));
    resetParamCache();
    g_paramCache.active = false;

    const bool t2Ok = installEffectSetTechniqueDetour(rendBase, logFn);
    const int t3Ok = installParamDedupHooks(rendBase, logFn);

    protectExecStubReadOnly(g_stubPage);

    if (logFn) {
        logFn("terrain_opt hooks installed: t2_tech=%d t3_params=%d/7",
              t2Ok ? 1 : 0, t3Ok);
    }
    return t2Ok || (t3Ok > 0);
}

void resetTerrainCaches() {
    std::memset(g_techCache, 0, sizeof(g_techCache));
    resetParamCache();
    g_paramCache.active = false;
}

void logTerrainOptStats(TerrainOptLogFn logFn) {
    if (!logFn) return;
    if (g_techSkip == 0 && g_techFastSet == 0 && g_techMiss == 0 &&
        g_paramSkip == 0 && g_paramCall == 0) {
        return;
    }
    logFn("terrain_opt: techSkip=%llu techFastSet=%llu techMiss=%llu paramSkip=%llu paramCall=%llu",
          static_cast<unsigned long long>(g_techSkip),
          static_cast<unsigned long long>(g_techFastSet),
          static_cast<unsigned long long>(g_techMiss),
          static_cast<unsigned long long>(g_paramSkip),
          static_cast<unsigned long long>(g_paramCall));
}

} // namespace propti
