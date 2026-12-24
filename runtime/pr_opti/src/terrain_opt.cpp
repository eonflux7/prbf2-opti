#include "terrain_opt.h"

#include <cstdint>
#include <cstring>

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

struct Vc71String {
    uint32_t allocPad;
    union {
        char buf[16];
        char* ptr;
    } bx;
    uint32_t size;
    uint32_t capacity;

    const char* c_str() const {
        return (capacity >= 16u) ? bx.ptr : bx.buf;
    }
};

static_assert(sizeof(Vc71String) == 0x1C, "VC7.1 std::string must be 28 bytes");

using FnTerrainVoid = void(__attribute__((thiscall))*)(void* self);
using FnEffectSetTechnique = uint8_t(__attribute__((thiscall))*)(void* self, const Vc71String* name);
using FnXpGetObj = void*(__attribute__((thiscall))*)(void* xp);
using FnXpGetVec = const VC71Vector<void*>*(__attribute__((thiscall))*)(void* obj);
using FnSetRenderState = void(__stdcall*)(void* sm, uint32_t rs, uint32_t val);
using FnParamSetPtr = void(__attribute__((thiscall))*)(void* param, const void* val, uint32_t unused0);
using FnParamSetFloat = void(__attribute__((thiscall))*)(void* param, float val);
using FnD3dxGetCurrentTechnique = const void*(__stdcall*)(const void* d3dx);
using FnD3dxSetTechnique = HRESULT(__stdcall*)(const void* d3dx, const void* techHandle);

uint8_t* g_rendBase = nullptr;
uint8_t* g_stubPage = nullptr;
size_t g_stubOffset = 0;

FnTerrainVoid g_origDrawDetailPass = nullptr;
FnTerrainVoid g_origDrawMain = nullptr;
FnTerrainVoid g_origDrawFinal = nullptr;
FnEffectSetTechnique g_origSetTechnique = nullptr;

FnXpGetObj g_fnXpGetDynObj = nullptr;
FnXpGetVec g_fnXpGetDynVec = nullptr;
FnXpGetObj g_fnXpGetStaticObj = nullptr;
FnXpGetVec g_fnXpGetStaticVec = nullptr;

struct TechCacheEntry {
    const void* self;
    const void* d3dx;
    const void* techPtr;
};
constexpr size_t kTechCacheSize = 64u;
TechCacheEntry g_techCache[kTechCacheSize] = {};

struct TerrainParamCache {
    bool active = false;
    bool tex0Valid = false;
    bool tex5Valid = false;
    bool scaleValid = false;
    bool colorValid = false;
    const void* tex0Param = nullptr;
    const void* tex0Val = nullptr;
    const void* tex5Param = nullptr;
    const void* tex5Val = nullptr;
    const void* scaleParam = nullptr;
    uint32_t scaleBits = 0;
    const void* colorParam = nullptr;
    uint32_t colorBits0 = 0;
    uint32_t colorBits1 = 0;
};
TerrainParamCache g_paramCache{};

uint64_t g_detailSkip = 0;
uint64_t g_detailFb = 0;
uint64_t g_techSkip = 0;
uint64_t g_techFastSet = 0;
uint64_t g_techMiss = 0;
uint64_t g_paramSkip = 0;
uint64_t g_paramCall = 0;

inline bool vc71StringEquals(const Vc71String* a, const Vc71String* b) {
    if (!a || !b) return false;
    if (a->size != b->size) return false;
    if (a->size == 0) return true;
    const char* pa = a->c_str();
    const char* pb = b->c_str();
    if (!pa || !pb) return false;
    return std::memcmp(pa, pb, a->size) == 0;
}

inline void resetParamCache() {
    g_paramCache.tex0Valid = false;
    g_paramCache.tex5Valid = false;
    g_paramCache.scaleValid = false;
    g_paramCache.colorValid = false;
}

uint8_t* allocStub(size_t size) {
    if (!g_stubPage) {
        g_stubPage = static_cast<uint8_t*>(
            VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        g_stubOffset = 0;
    }
    if (!g_stubPage) return nullptr;
    const size_t aligned = (g_stubOffset + 15u) & ~size_t(15u);
    if (aligned + size > 4096u) return nullptr;
    uint8_t* out = g_stubPage + aligned;
    g_stubOffset = aligned + size;
    return out;
}

bool patchRel32Call(uint8_t* base, uintptr_t callSiteRva, uintptr_t expectedTargetRva,
                    void* replacement, void** outOrig, const char* label, TerrainOptLogFn logFn) {
    uint8_t* site = base + callSiteRva;
    if (site[0] != 0xE8) {
        if (logFn) {
            logFn("terrain_opt skip %s @ +0x%X: opcode 0x%02X != 0xE8",
                  label, static_cast<unsigned>(callSiteRva), site[0]);
        }
        return false;
    }
    int32_t origRel = 0;
    std::memcpy(&origRel, site + 1, 4);
    uint8_t* actualTarget = site + 5 + origRel;
    uint8_t* expectedTarget = base + expectedTargetRva;
    if (actualTarget != expectedTarget) {
        if (logFn) {
            logFn("terrain_opt skip %s @ +0x%X: target %p != expected %p",
                  label, static_cast<unsigned>(callSiteRva), actualTarget, expectedTarget);
        }
        return false;
    }
    DWORD oldProt = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
        if (logFn) {
            logFn("terrain_opt skip %s @ +0x%X: VirtualProtect failed",
                  label, static_cast<unsigned>(callSiteRva));
        }
        return false;
    }
    if (outOrig) *outOrig = actualTarget;
    int32_t newRel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(replacement) - reinterpret_cast<uintptr_t>(site + 5));
    std::memcpy(site + 1, &newRel, 4);
    VirtualProtect(site, 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return true;
}

bool patchBytesToCall(uint8_t* site, const uint8_t* expected, size_t len, void* target,
                      const char* label, TerrainOptLogFn logFn) {
    if (len < 5 || std::memcmp(site, expected, len) != 0) {
        if (logFn) logFn("terrain_opt skip %s: byte mismatch at %p", label, site);
        return false;
    }
    DWORD oldProt = 0;
    if (!VirtualProtect(site, len, PAGE_EXECUTE_READWRITE, &oldProt)) {
        if (logFn) logFn("terrain_opt skip %s: VirtualProtect failed", label);
        return false;
    }
    site[0] = 0xE8;
    int32_t rel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(target) - reinterpret_cast<uintptr_t>(site + 5));
    std::memcpy(site + 1, &rel, 4);
    for (size_t i = 5; i < len; ++i) site[i] = 0x90;
    VirtualProtect(site, len, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), site, len);
    return true;
}

// ---------------------------------------------------------------------------
// T1: Terrain::drawDetailPass empty-lights fast path
// ---------------------------------------------------------------------------
void __attribute__((thiscall)) hookTerrainDrawDetailPass(void* self) {
    if (g_rendBase && g_fnXpGetDynObj && g_fnXpGetDynVec && g_fnXpGetStaticObj && g_fnXpGetStaticVec) {
        void* xp = g_rendBase + proffsets::renddx9::kGlobal_TerrainLightMgrXp;

        bool dynEmpty = (*reinterpret_cast<const uint32_t*>(
                             g_rendBase + proffsets::renddx9::kGlobal_TerrainDynLightsEnabled) == 0);
        if (!dynEmpty) {
            void* dynObj = g_fnXpGetDynObj(xp);
            const VC71Vector<void*>* dynVec = dynObj ? g_fnXpGetDynVec(dynObj) : nullptr;
            dynEmpty = (!dynVec || dynVec->first == dynVec->last);
        }

        bool staticEmpty = true;
        if (dynEmpty) {
            void* staticObj = g_fnXpGetStaticObj(xp);
            const VC71Vector<void*>* staticVec = staticObj ? g_fnXpGetStaticVec(staticObj) : nullptr;
            staticEmpty = (!staticVec || staticVec->first == staticVec->last);
        }

        if (dynEmpty && staticEmpty) {
            // Exact trailing render-state cleanup from Terrain::drawDetailPass (0x100E06AE..0x100E06D5).
            // QuadPatch::draw does not rebind the index buffer, so m_lodIndexBuffer bound at 0x100E1365
            // remains bound.
            void* sm = *reinterpret_cast<void* const*>(g_rendBase + proffsets::renddx9::kGlobal_StateManager);
            if (sm) {
                void** vtbl = *reinterpret_cast<void***>(sm);
                if (vtbl) {
                    auto setRS = reinterpret_cast<FnSetRenderState>(vtbl[0x1C / 4]);
                    if (*reinterpret_cast<const uint32_t*>(
                            g_rendBase + proffsets::renddx9::kGlobal_TerrainSkipAlphaReset) == 0) {
                        setRS(sm, 27u, 0u);
                    }
                    setRS(sm, 0xA8u, 0x0Fu);
                }
            }
            ++g_detailSkip;
            return;
        }
    }

    ++g_detailFb;
    g_origDrawDetailPass(self);
}

// ---------------------------------------------------------------------------
// T2: Global Effect::setTechnique 64-entry direct-mapped cache
// ---------------------------------------------------------------------------
uint8_t __attribute__((thiscall)) hookEffectSetTechnique(void* self, const Vc71String* name) {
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
        vc71StringEquals(reinterpret_cast<const Vc71String*>(bytes + 0x38), name)) {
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
    if (std::memcmp(site, kExpected, sizeof(kExpected)) != 0) {
        if (logFn) logFn("terrain_opt skip Effect::setTechnique: prologue mismatch at %p", site);
        return false;
    }

    uint8_t* tramp = allocStub(14);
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
    const bool prev = g_paramCache.active;
    resetParamCache();
    g_paramCache.active = true;
    g_origDrawMain(self);
    resetParamCache();
    g_paramCache.active = prev;
}

void __attribute__((thiscall)) hookTerrainDrawFinal(void* self) {
    const bool prev = g_paramCache.active;
    resetParamCache();
    g_paramCache.active = true;
    g_origDrawFinal(self);
    resetParamCache();
    g_paramCache.active = prev;
}

void __attribute__((fastcall)) terrainSetTex0Cached(void* param, void** vptr, const void* val) {
    if (g_paramCache.active && g_paramCache.tex0Valid &&
        g_paramCache.tex0Param == param && g_paramCache.tex0Val == val) {
        ++g_paramSkip;
        return;
    }
    if (g_paramCache.active) {
        g_paramCache.tex0Valid = true;
        g_paramCache.tex0Param = param;
        g_paramCache.tex0Val = val;
    }
    ++g_paramCall;
    auto fn = reinterpret_cast<FnParamSetPtr>(vptr[0x18 / 4]);
    fn(param, val, 0u);
}

void __attribute__((fastcall)) terrainSetTex5Cached(void* param, void** vptr, const void* val) {
    if (g_paramCache.active && g_paramCache.tex5Valid &&
        g_paramCache.tex5Param == param && g_paramCache.tex5Val == val) {
        ++g_paramSkip;
        return;
    }
    if (g_paramCache.active) {
        g_paramCache.tex5Valid = true;
        g_paramCache.tex5Param = param;
        g_paramCache.tex5Val = val;
    }
    ++g_paramCall;
    auto fn = reinterpret_cast<FnParamSetPtr>(vptr[0x18 / 4]);
    fn(param, val, 0u);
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
    uint8_t* s = allocStub(7);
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
    uint8_t* s = allocStub(9);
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
    uint8_t* s = allocStub(12);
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

bool validateRel32Call(uint8_t* base, uintptr_t callSiteRva, uintptr_t expectedTargetRva,
                       const char* label, TerrainOptLogFn logFn) {
    uint8_t* site = base + callSiteRva;
    if (site[0] != 0xE8) {
        if (logFn) {
            logFn("terrain_opt skip %s @ +0x%X: opcode 0x%02X != 0xE8",
                  label, static_cast<unsigned>(callSiteRva), site[0]);
        }
        return false;
    }
    int32_t origRel = 0;
    std::memcpy(&origRel, site + 1, 4);
    uint8_t* actualTarget = site + 5 + origRel;
    uint8_t* expectedTarget = base + expectedTargetRva;
    if (actualTarget != expectedTarget) {
        if (logFn) {
            logFn("terrain_opt skip %s @ +0x%X: target %p != expected %p",
                  label, static_cast<unsigned>(callSiteRva), actualTarget, expectedTarget);
        }
        return false;
    }
    return true;
}

bool validateBytes(uint8_t* site, const uint8_t* expected, size_t len,
                   const char* label, TerrainOptLogFn logFn) {
    if (len < 5 || std::memcmp(site, expected, len) != 0) {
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
    const bool mainCallValid = validateRel32Call(
        rendBase,
        proffsets::renddx9::kCallSite_Terrain_DrawMain,
        proffsets::renddx9::kFn_Terrain_DrawMain,
        "Terrain::drawMain",
        logFn);
    const bool finalCallValid = validateRel32Call(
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
            rendBase,
            proffsets::renddx9::kCallSite_Terrain_DrawMain,
            proffsets::renddx9::kFn_Terrain_DrawMain,
            reinterpret_cast<void*>(&hookTerrainDrawMain),
            reinterpret_cast<void**>(&g_origDrawMain),
            "Terrain::drawMain",
            logFn);
        if (mainOk) {
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_Terrain_DrawMainTex0,
                                   kTexSite, sizeof(kTexSite), tex0Stub, "drawMain tex0", logFn) ? 1 : 0;
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_QuadPatch_DrawScaleUV,
                                   kScaleSite, sizeof(kScaleSite), scaleStub, "QP::draw scaleBaseUV", logFn) ? 1 : 0;
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_QuadPatch_DrawColorLight,
                                   kColorDrawSite, sizeof(kColorDrawSite), colorDrawStub, "QP::draw colorLightTex", logFn) ? 1 : 0;
        }
    }
    if (finalStubsOk) {
        const bool finalOk = patchRel32Call(
            rendBase,
            proffsets::renddx9::kCallSite_Terrain_DrawFinal,
            proffsets::renddx9::kFn_Terrain_DrawFinal,
            reinterpret_cast<void*>(&hookTerrainDrawFinal),
            reinterpret_cast<void**>(&g_origDrawFinal),
            "Terrain::drawFinal",
            logFn);
        if (finalOk) {
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_Terrain_DrawFinalTex0,
                                   kTexSite, sizeof(kTexSite), tex0Stub, "drawFinal tex0", logFn) ? 1 : 0;
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_Terrain_DrawFinalTex5,
                                   kTexSite, sizeof(kTexSite), tex5Stub, "drawFinal tex5", logFn) ? 1 : 0;
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_QuadPatch_DrawFinalScale,
                                   kScaleSite, sizeof(kScaleSite), scaleStub, "QP::drawFinal scaleBaseUV", logFn) ? 1 : 0;
            ok += patchBytesToCall(rendBase + proffsets::renddx9::kPatch_QuadPatch_DrawFinalColor,
                                   kColorFinalSite, sizeof(kColorFinalSite), colorFinalStub, "QP::drawFinal colorLightTex", logFn) ? 1 : 0;
        }
    }
    return ok;
}

} // namespace

bool installTerrainOptHooks(HMODULE rendMod, const Config& cfg, TerrainOptLogFn logFn) {
    if (!rendMod || !cfg.optTerrain) return false;

    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_fnXpGetDynObj = reinterpret_cast<FnXpGetObj>(g_rendBase + proffsets::renddx9::kFn_XpGetDynLightsObj);
    g_fnXpGetDynVec = reinterpret_cast<FnXpGetVec>(g_rendBase + proffsets::renddx9::kFn_XpGetDynLightsVec);
    g_fnXpGetStaticObj = reinterpret_cast<FnXpGetObj>(g_rendBase + proffsets::renddx9::kFn_XpGetStaticLightsObj);
    g_fnXpGetStaticVec = reinterpret_cast<FnXpGetVec>(g_rendBase + proffsets::renddx9::kFn_XpGetStaticLightsVec);

    std::memset(g_techCache, 0, sizeof(g_techCache));
    resetParamCache();
    g_paramCache.active = false;

    const bool t1Ok = patchRel32Call(
        g_rendBase,
        proffsets::renddx9::kCallSite_Terrain_DrawDetailPass,
        proffsets::renddx9::kFn_Terrain_DrawDetailPass,
        reinterpret_cast<void*>(&hookTerrainDrawDetailPass),
        reinterpret_cast<void**>(&g_origDrawDetailPass),
        "Terrain::drawDetailPass",
        logFn);

    const bool t2Ok = installEffectSetTechniqueDetour(g_rendBase, logFn);
    const int t3Ok = installParamDedupHooks(g_rendBase, logFn);

    if (g_stubPage) {
        DWORD oldProt = 0;
        VirtualProtect(g_stubPage, 4096, PAGE_EXECUTE_READ, &oldProt);
    }

    if (logFn) {
        logFn("terrain_opt hooks installed: t1_detail=%d t2_tech=%d t3_params=%d/7",
              t1Ok ? 1 : 0, t2Ok ? 1 : 0, t3Ok);
    }
    return t1Ok || t2Ok || (t3Ok > 0);
}

void resetTerrainCaches() {
    std::memset(g_techCache, 0, sizeof(g_techCache));
    resetParamCache();
    g_paramCache.active = false;
}

void logTerrainOptStats(TerrainOptLogFn logFn) {
    if (!logFn) return;
    if (g_detailSkip == 0 && g_detailFb == 0 &&
        g_techSkip == 0 && g_techFastSet == 0 && g_techMiss == 0 &&
        g_paramSkip == 0 && g_paramCall == 0) {
        return;
    }
    logFn("terrain_opt: detailSkip=%llu detailFb=%llu techSkip=%llu techFastSet=%llu techMiss=%llu paramSkip=%llu paramCall=%llu",
          static_cast<unsigned long long>(g_detailSkip),
          static_cast<unsigned long long>(g_detailFb),
          static_cast<unsigned long long>(g_techSkip),
          static_cast<unsigned long long>(g_techFastSet),
          static_cast<unsigned long long>(g_techMiss),
          static_cast<unsigned long long>(g_paramSkip),
          static_cast<unsigned long long>(g_paramCall));
}

} // namespace propti
