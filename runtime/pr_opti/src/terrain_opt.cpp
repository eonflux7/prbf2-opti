#include "terrain_opt.h"

#include <d3d9.h>

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "hud_opt.h"
#include "light_mgr_opt.h"
#include "lod_fade_opt.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"

namespace propti {

namespace {

using FnTerrainVoid = void(__attribute__((thiscall))*)(void* self);
using FnEffectSetTechnique = uint8_t(__attribute__((thiscall))*)(void* self, const VC71String* name);
using FnEffectSetTechniqueRecord = uint8_t(__attribute__((thiscall))*)(void* self, const void* techPtr);
using FnParamSetPtr = void(__attribute__((thiscall))*)(void* param, const void* val, uint32_t unused0);
using FnParamSetFloat = void(__attribute__((thiscall))*)(void* param, float val);
using FnD3dxGetCurrentTechnique = const void*(__stdcall*)(const void* d3dx);
using FnD3dxSetTechnique = HRESULT(__stdcall*)(const void* d3dx, const void* techHandle);
using FnQuadPatchDraw = void(__attribute__((thiscall))*)(void* patch, void*** itPtr);
using FnQuadTreeGetVis = const VC71Vector<void*>*(__attribute__((thiscall))*)(void* quadTree);
using FnEffectBeginPass = void(__attribute__((thiscall))*)(void* effect, uint32_t pass);
using FnStateMgrPreDraw = void(__attribute__((thiscall))*)(void* sm);
using FnVbApply = void(__attribute__((thiscall))*)(void* vb, uint32_t stream);
using FnIbApply = void(__attribute__((thiscall))*)(void* ib);
using FnShaderMgrReloadAll = void(__attribute__((thiscall))*)(void* self);
using FnDrawIndexed = void(__attribute__((thiscall))*)(
    void* rendBase, uint32_t primCount, uint32_t numVerts,
    uint32_t primType, int baseVert, uint32_t minVert, uint32_t startIdx);
using FnGetFrameCount = uint32_t(__attribute__((thiscall))*)(void* rendBase);
using FnGetStats = uint8_t*(__attribute__((thiscall))*)(void* rendBase);
using FnVc71StrCtorCStr = void*(__attribute__((thiscall))*)(void* str, const char* cstr);
using FnVc71StrDtor = void(__attribute__((thiscall))*)(void* str);
using FnClassMgrGetSingleton = void*(__attribute__((thiscall))*)(void* classMgr, const VC71String* name);

// ---------------------------------------------------------------------------
// Verified retail RendDX9.dll RVAs for Wave D1 (TerrainShader.fx Direct-D3D
// CTAB Bypass & HeightmapCluster singleton cache)
// ---------------------------------------------------------------------------
constexpr uintptr_t kCallSite_DrawMain_QuadPatchDraw       = 0x0E13AB; // call 0x1018C000
constexpr uintptr_t kFn_QuadPatch_Draw                     = 0x18C000;
constexpr uintptr_t kCallSite_DrawFinal_QuadPatchDrawFinal = 0x0DBE4C; // call 0x1018CAF0
constexpr uintptr_t kFn_QuadPatch_DrawFinal                = 0x18CAF0;
constexpr uintptr_t kFn_QuadTree_GetVisibleNodes           = 0x0E35A0;
constexpr uintptr_t kFn_Effect_BeginPass                   = 0x01DD60;
constexpr uintptr_t kFn_ShaderManager_ReloadAllEffects     = 0x023730;
constexpr uintptr_t kFn_Vb_Apply                           = 0x014890;
constexpr uintptr_t kFn_Ib_Apply                           = 0x014670;
constexpr uintptr_t kFn_DrawIndexed                        = 0x005790;
constexpr uintptr_t kGlobal_UnderWaterFlag                 = 0x262644;
constexpr uintptr_t kGlobal_ClassManager                   = 0x244A94;
constexpr uintptr_t kStr_HeightmapCluster                  = 0x20CB28;
constexpr uintptr_t kPatch_Terrain_HmcSite1                = 0x0E1556; // 40B in Terrain::worldBegin
constexpr uintptr_t kPatch_Terrain_HmcSite2                = 0x0DC2F3; // 46B in Terrain::updateWaterConstants
constexpr uintptr_t kPatch_Terrain_HmcSite3                = 0x0DCCED; // 41B in Terrain::drawWater

// Verified retail StateManager mirror offsets (StateManager::preDraw @ 0x10026CB0, OpenBF2 StateManager.cpp)
constexpr uintptr_t kSm_TexCellsOff        = 0x1208; // StateCell[16], stride 16, +0 = f0Device
constexpr uintptr_t kSm_StreamVBBaseOff    = 0x1D70; // IDirect3DVertexBuffer9*[16]
constexpr uintptr_t kSm_StreamOffBaseOff   = 0x1DB0; // uint32_t[16]
constexpr uintptr_t kSm_StreamStrBaseOff   = 0x1DF0; // uint32_t[16]
constexpr uintptr_t kSm_StreamDirtyBaseOff = 0x1E30; // uint32_t[16]
constexpr uintptr_t kSm_CurIBOff           = 0x1E70; // IDirect3DIndexBuffer9*
constexpr uintptr_t kSm_CurIBDirtyOff      = 0x1E74; // uint32_t
constexpr uintptr_t kSm_CurVsOff           = 0x1E80; // IDirect3DVertexShader9*
constexpr uintptr_t kSm_CurPsOff           = 0x1E88; // IDirect3DPixelShader9*
constexpr uintptr_t kSm_VsConstOff         = 0x1EA8; // float[256][4]
constexpr uintptr_t kSm_PsConstOff         = 0x2FB4; // float[224][4]

uint8_t* g_rendBase = nullptr;
uint8_t* g_stubPage = nullptr;
size_t g_stubOffset = 0;

FnTerrainVoid g_origDrawMain = nullptr;
FnTerrainVoid g_origDrawFinal = nullptr;
FnEffectSetTechnique g_origSetTechnique = nullptr;
FnEffectSetTechniqueRecord g_fnSetTechniqueRecord = nullptr;
FnQuadPatchDraw g_origQuadPatchDraw = nullptr;
FnQuadPatchDraw g_origQuadPatchDrawFinal = nullptr;
FnQuadTreeGetVis g_fnGetVisibleNodes = nullptr;
FnEffectBeginPass g_fnEffectBeginPass = nullptr;
FnShaderMgrReloadAll g_origReloadAllEffects = nullptr;
FnStateMgrPreDraw g_fnStateMgrPreDraw = nullptr;
FnVbApply g_fnVbApply = nullptr;
FnIbApply g_fnIbApply = nullptr;
FnDrawIndexed g_fnDrawIndexed = nullptr;

// HeightmapCluster singleton cache (keyed on live Terrain*, cleared on resetTerrainCaches)
void* g_cachedHeightmapCluster = nullptr;
void* g_cachedHeightmapTerrain = nullptr;

struct TechCacheEntry {
    const void* self;
    const void* d3dx;
    const void* techMapHead;
    const void* techMapRoot;
    const void* techPtr;
    uint32_t techMapSize;
    uint64_t nameHash;
};
constexpr size_t kTechCacheSets = 64u;
constexpr size_t kTechCacheWays = 2u;
TechCacheEntry g_techCache[kTechCacheSets * kTechCacheWays] = {};
uint8_t g_techCacheMru[kTechCacheSets] = {};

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

// ---------------------------------------------------------------------------
// Wave D1: Per-(tech, pass) CTAB plan & Direct-D3D state
// ---------------------------------------------------------------------------
struct TerrainPassPlan {
    bool attempted = false;
    bool valid = false;
    bool presUsesScaleOrColor = false;

    int16_t vsScaleTransXZ = -1;
    int16_t vsScaleBaseUV = -1;
    int16_t vsColorLightTex = -1;
    int16_t vsMorphSelector = -1;
    int16_t vsMorphLimits = -1;
    int16_t vsMorphAdder = -1;      // 3 float4 registers
    int16_t vsNearTexTiling = -1;
    int16_t psComponentSelector = -1;

    int8_t psTex0Stage = -1;
    int8_t psTex2Stage = -1;
    int8_t psTex3Stage = -1;
    int8_t psTex5Stage = -1;
    int8_t psTex6Stage = -1;

    float capturedScaleUV = 0.0f;
    float capturedColorLight[2] = {0.0f, 0.0f};
    void* expectedVs = nullptr;
    void* expectedPs = nullptr;
};

constexpr size_t kMaxTerrainPlans = 32u; // [0..15] Hi_Terrain, [16..31] Low_Terrain
IDirect3DDevice9* g_terrDev = nullptr;
void* g_terrEffect = nullptr;
void* g_terrD3dx = nullptr;
TerrainPassPlan g_passPlans[kMaxTerrainPlans]{};

enum class TerrainDrawMode : uint8_t {
    None = 0,
    Main = 1,
    Final = 2,
};

struct TerrainDirectState {
    bool active = false;
    TerrainDrawMode mode = TerrainDrawMode::None;
    uint8_t* terrain = nullptr;
    void* sm = nullptr;
    uint8_t* smBytes = nullptr;
    void* rendBaseObj = nullptr;
    void* effect = nullptr;
    void* d3dx = nullptr;
    IDirect3DDevice9* dev = nullptr;
    const VC71Vector<void*>* visVec = nullptr;
    bool isLowTech = false;
    uint32_t vbStreamIdx = 0u;
    uint32_t primType = D3DPT_TRIANGLELIST;
    uint32_t numVerts = 0u;
    float scaleX = 0.0f;
    float scaleY = 0.0f;
    float scaleZ = 0.0f;
    float scaleBaseUV = 0.0f;

    bool inDirect = false;
    int32_t curPass = -1;
    const TerrainPassPlan* curPlan = nullptr;
    bool forceUpload = false;

    // Direct-mode device state mirrors (restored to StateManager mirrors on endDirectMode)
    IDirect3DBaseTexture9* smSavedTex[16] = {};
    IDirect3DBaseTexture9* curTex[16] = {};
    bool texTouched[16] = {};

    IDirect3DVertexBuffer9* curVb = nullptr;
    uint32_t curVbStride = 0u;
    bool vbTouched = false;

    IDirect3DIndexBuffer9* curIb = nullptr;
    bool ibTouched = false;

    // Deduplicated per-patch/per-layer constant cache in direct mode
    bool hasScaleUV = false;
    float lastScaleUV = 0.0f;
    bool hasColorLight = false;
    float lastColorLight[2] = {0.0f, 0.0f};
    bool hasMorph = false;
    int32_t lastMorphLod = -1;
    bool hasNearTiling = false;
    float lastNearTiling[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool hasCompSel = false;
    float lastCompSel[3] = {0.0f, 0.0f, 0.0f};

    // Deferred Tex0 / Tex5 EffectParameter::setValue calls skipped while in direct mode
    bool tex0Deferred = false;
    void* pendingTex0Param = nullptr;
    void** pendingTex0Vptr = nullptr;
    const void* pendingTex0Val = nullptr;

    bool tex5Deferred = false;
    void* pendingTex5Param = nullptr;
    void** pendingTex5Vptr = nullptr;
    const void* pendingTex5Val = nullptr;
};
TerrainDirectState g_direct{};

uint64_t g_techSkip = 0;
uint64_t g_techFastSet = 0;
uint64_t g_techMiss = 0;
uint64_t g_paramSkip = 0;
uint64_t g_paramCall = 0;
uint64_t g_terrDirect = 0;
uint64_t g_statTerrEffect = 0;

inline bool vc71StringEquals(const VC71String* a, const VC71String* b) {
    if (!a || !b) return false;
    if (a->size != b->size) return false;
    if (a->size == 0) return true;
    const char* pa = a->c_str();
    const char* pb = b->c_str();
    if (!pa || !pb) return false;
    return std::memcmp(pa, pb, a->size) == 0;
}

inline bool ieqAscii(const char* a, size_t aLen, const char* b, size_t bLen) noexcept {
    if (aLen != bLen) return false;
    for (size_t i = 0u; i < aLen; ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return true;
}

inline IDirect3DBaseTexture9* unwrapEngineTex(const void* engTex) noexcept {
    if (!engTex) return nullptr;
    return *reinterpret_cast<IDirect3DBaseTexture9* const*>(
        static_cast<const uint8_t*>(engTex) + proffsets::renddx9::kEngineTex_BaseTexOff);
}

inline bool floatApproxEq(float a, float b, float eps = 1e-3f) noexcept {
    return std::fabs(a - b) <= eps;
}

inline bool vec2ApproxEq(const float a[2], const float b[2], float eps = 1e-3f) noexcept {
    return std::fabs(a[0] - b[0]) <= eps && std::fabs(a[1] - b[1]) <= eps;
}

inline bool vec3ApproxEq(const float a[3], const float b[3], float eps = 1e-3f) noexcept {
    return std::fabs(a[0] - b[0]) <= eps && std::fabs(a[1] - b[1]) <= eps &&
           std::fabs(a[2] - b[2]) <= eps;
}

inline bool vec4ApproxEq(const float a[4], const float b[4], float eps = 1e-3f) noexcept {
    return std::fabs(a[0] - b[0]) <= eps && std::fabs(a[1] - b[1]) <= eps &&
           std::fabs(a[2] - b[2]) <= eps && std::fabs(a[3] - b[3]) <= eps;
}

inline void resetParamCache() {
    g_paramCache.tex0.valid = false;
    g_paramCache.tex5.valid = false;
    g_paramCache.scaleValid = false;
    g_paramCache.colorValid = false;
}

inline void clearTerrainDirectPlans() noexcept {
    g_terrDev = nullptr;
    g_terrEffect = nullptr;
    g_terrD3dx = nullptr;
    for (auto& p : g_passPlans) {
        p = TerrainPassPlan{};
    }
}

inline bool planMatchesSmShaders(const TerrainPassPlan& plan, const uint8_t* smBytes) noexcept {
    if (!plan.valid || !smBytes || !plan.expectedVs || !plan.expectedPs) return false;
    const void* curVs = *reinterpret_cast<void* const*>(smBytes + kSm_CurVsOff);
    const void* curPs = *reinterpret_cast<void* const*>(smBytes + kSm_CurPsOff);
    return curVs == plan.expectedVs && curPs == plan.expectedPs;
}

inline bool checkAndSyncTerrainEffect() noexcept {
    if (!g_direct.effect) return false;
    void* curD3dx = *reinterpret_cast<void* const*>(
        static_cast<const uint8_t*>(g_direct.effect) + 0x08);
    if (g_direct.dev != g_terrDev || g_direct.effect != g_terrEffect || curD3dx != g_terrD3dx) {
        clearTerrainDirectPlans();
        g_terrDev = g_direct.dev;
        g_terrEffect = g_direct.effect;
        g_terrD3dx = curD3dx;
        g_direct.d3dx = curD3dx;
        return true;
    }
    g_direct.d3dx = curD3dx;
    return false;
}

inline void callEffectParamPtr(void* param, const void* val) noexcept {
    if (!param) return;
    void** vt = *reinterpret_cast<void***>(param);
    if (!vt) return;
    reinterpret_cast<FnParamSetPtr>(vt[0x18 / 4])(param, val, 0u);
}

inline void callEffectParamFloat(void* param, float val) noexcept {
    if (!param) return;
    void** vt = *reinterpret_cast<void***>(param);
    if (!vt) return;
    reinterpret_cast<FnParamSetFloat>(vt[0x24 / 4])(param, val);
}

inline void flushDeferredTexParams() noexcept {
    if (g_direct.tex0Deferred) {
        g_direct.tex0Deferred = false;
        if (g_direct.pendingTex0Param && g_direct.pendingTex0Vptr) {
            if (!g_paramCache.tex0.valid ||
                g_paramCache.tex0.param != g_direct.pendingTex0Param ||
                g_paramCache.tex0.val != g_direct.pendingTex0Val) {
                g_paramCache.tex0.valid = true;
                g_paramCache.tex0.param = g_direct.pendingTex0Param;
                g_paramCache.tex0.val = g_direct.pendingTex0Val;
                ++g_paramCall;
                auto fn = reinterpret_cast<FnParamSetPtr>(g_direct.pendingTex0Vptr[0x18 / 4]);
                fn(g_direct.pendingTex0Param, g_direct.pendingTex0Val, 0u);
            }
        }
    }
    if (g_direct.tex5Deferred) {
        g_direct.tex5Deferred = false;
        if (g_direct.pendingTex5Param && g_direct.pendingTex5Vptr) {
            if (!g_paramCache.tex5.valid ||
                g_paramCache.tex5.param != g_direct.pendingTex5Param ||
                g_paramCache.tex5.val != g_direct.pendingTex5Val) {
                g_paramCache.tex5.valid = true;
                g_paramCache.tex5.param = g_direct.pendingTex5Param;
                g_paramCache.tex5.val = g_direct.pendingTex5Val;
                ++g_paramCall;
                auto fn = reinterpret_cast<FnParamSetPtr>(g_direct.pendingTex5Vptr[0x18 / 4]);
                fn(g_direct.pendingTex5Param, g_direct.pendingTex5Val, 0u);
            }
        }
    }
}

inline void endDirectMode() noexcept {
    if (!g_direct.inDirect) return;
    IDirect3DDevice9* dev = g_direct.dev;
    uint8_t* smBytes = g_direct.smBytes;
    if (dev && smBytes) {
        for (DWORD s = 0u; s < 16u; ++s) {
            if (g_direct.texTouched[s]) {
                dev->SetTexture(s, g_direct.smSavedTex[s]);
                g_direct.texTouched[s] = false;
            }
        }
        if (g_direct.vbTouched) {
            const uint32_t st = g_direct.vbStreamIdx;
            dev->SetStreamSource(st, nullptr, 0u, 0u);
            if (st < 16u) {
                *reinterpret_cast<IDirect3DVertexBuffer9**>(smBytes + kSm_StreamVBBaseOff + st * 4u) = nullptr;
                *reinterpret_cast<uint32_t*>(smBytes + kSm_StreamOffBaseOff + st * 4u) = ~0u;
                *reinterpret_cast<uint32_t*>(smBytes + kSm_StreamStrBaseOff + st * 4u) = ~0u;
                *reinterpret_cast<uint32_t*>(smBytes + kSm_StreamDirtyBaseOff + st * 4u) = 0u;
            }
            g_direct.vbTouched = false;
        }
        if (g_direct.ibTouched) {
            dev->SetIndices(nullptr);
            *reinterpret_cast<IDirect3DIndexBuffer9**>(smBytes + kSm_CurIBOff) = nullptr;
            *reinterpret_cast<uint32_t*>(smBytes + kSm_CurIBDirtyOff) = 0u;
            g_direct.ibTouched = false;
        }
    }
    if (g_direct.terrain) {
        *reinterpret_cast<int32_t*>(g_direct.terrain + 0x420) = -1;
        *reinterpret_cast<int32_t*>(g_direct.terrain + 0x424) = -1;
    }
    g_direct.inDirect = false;
    g_direct.curPass = -1;
    g_direct.curPlan = nullptr;
    g_direct.forceUpload = false;
}

inline void beginDirectMode(const TerrainPassPlan* plan, int32_t passIdx, bool forceUpload) noexcept {
    if (!plan || !plan->valid || !g_direct.dev || !g_direct.smBytes) return;
    const uint8_t* smBytes = g_direct.smBytes;
    for (size_t s = 0u; s < 16u; ++s) {
        g_direct.smSavedTex[s] = *reinterpret_cast<IDirect3DBaseTexture9* const*>(
            smBytes + kSm_TexCellsOff + s * 16u);
        g_direct.curTex[s] = g_direct.smSavedTex[s];
        g_direct.texTouched[s] = false;
    }
    const uint32_t st = g_direct.vbStreamIdx;
    g_direct.curVb = *reinterpret_cast<IDirect3DVertexBuffer9* const*>(
        smBytes + kSm_StreamVBBaseOff + st * 4u);
    g_direct.curVbStride = *reinterpret_cast<const uint32_t*>(
        smBytes + kSm_StreamStrBaseOff + st * 4u);
    g_direct.vbTouched = false;

    g_direct.curIb = *reinterpret_cast<IDirect3DIndexBuffer9* const*>(smBytes + kSm_CurIBOff);
    g_direct.ibTouched = false;

    g_direct.inDirect = true;
    g_direct.curPass = passIdx;
    g_direct.curPlan = plan;
    g_direct.forceUpload = forceUpload;
    if (forceUpload) {
        g_direct.hasScaleUV = false;
        g_direct.hasColorLight = false;
        g_direct.hasMorph = false;
        g_direct.hasNearTiling = false;
        g_direct.hasCompSel = false;
    }
}

struct TerrainDirectScope {
    bool prevParamActive;
    TerrainDirectState prevDirect;

    TerrainDirectScope(void* terrainPtr, TerrainDrawMode mode)
        : prevParamActive(g_paramCache.active), prevDirect(g_direct) {
        if (g_direct.inDirect) {
            endDirectMode();
        }
        resetParamCache();
        g_paramCache.active = true;

        g_direct = TerrainDirectState{};
        if (!terrainPtr || !g_rendBase || !g_fnGetVisibleNodes) return;

        auto* terr = static_cast<uint8_t*>(terrainPtr);
        void* sm = *reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_StateManager);
        void* rendBaseObj = *reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_RendererBase);
        void* effect = *reinterpret_cast<void**>(terr + 0x1B0);
        void* quadTree = *reinterpret_cast<void**>(terr + 0x3BC);
        if (!sm || !rendBaseObj || !effect || !quadTree) return;

        auto* dev = *reinterpret_cast<IDirect3DDevice9**>(static_cast<uint8_t*>(rendBaseObj) + 0x0C);
        if (!dev) return;

        void* curD3dx = *reinterpret_cast<void* const*>(
            static_cast<const uint8_t*>(effect) + 0x08);
        if (dev != g_terrDev || effect != g_terrEffect || curD3dx != g_terrD3dx) {
            clearTerrainDirectPlans();
            g_terrDev = dev;
            g_terrEffect = effect;
            g_terrD3dx = curD3dx;
        }

        const int32_t patchSize = *reinterpret_cast<const int32_t*>(terr + 0x38);
        if (patchSize <= 0) return;

        g_direct.active = true;
        g_direct.mode = mode;
        g_direct.terrain = terr;
        g_direct.sm = sm;
        g_direct.smBytes = static_cast<uint8_t*>(sm);
        g_direct.rendBaseObj = rendBaseObj;
        g_direct.effect = effect;
        g_direct.d3dx = curD3dx;
        g_direct.dev = dev;
        g_direct.visVec = nullptr; // lazily refreshed in hookQuadPatchDraw* after drawMain/drawFinal updates visVec
        g_direct.isLowTech = (terr[0x35F] != 0u);
        g_direct.vbStreamIdx = (terr[0x48A] != 0u) ? 1u : 0u;
        g_direct.primType = *reinterpret_cast<const uint32_t*>(terr + 0x1A8);
        const uint32_t side = static_cast<uint32_t>(patchSize + 1);
        g_direct.numVerts = side * side;
        g_direct.scaleX = *reinterpret_cast<const float*>(terr + 0x14);
        g_direct.scaleY = *reinterpret_cast<const float*>(terr + 0x18);
        g_direct.scaleZ = *reinterpret_cast<const float*>(terr + 0x1C);
        g_direct.scaleBaseUV = 255.0f / static_cast<float>(patchSize);
    }

    ~TerrainDirectScope() {
        endDirectMode();
        resetParamCache();
        g_paramCache.active = prevParamActive;
        g_direct = prevDirect;
    }

    TerrainDirectScope(const TerrainDirectScope&) = delete;
    TerrainDirectScope& operator=(const TerrainDirectScope&) = delete;
};

// ---------------------------------------------------------------------------
// CTAB + PRES parser (zero heap allocations on hot path; runs once per pass)
// ---------------------------------------------------------------------------
inline bool isTerrainPerPatchUniformName(const char* name, size_t len, bool& isScaleOrColor) noexcept {
    isScaleOrColor = false;
    if (ieqAscii(name, len, "_scalebaseuv", 12u) || ieqAscii(name, len, "_colorlighttex", 14u)) {
        isScaleOrColor = true;
        return true;
    }
    return ieqAscii(name, len, "_scaletransxz", 13u) ||
           ieqAscii(name, len, "_morphdeltaselector", 19u) ||
           ieqAscii(name, len, "_nearfarmorphlimits", 19u) ||
           ieqAscii(name, len, "_morphdeltaadder", 16u) ||
           ieqAscii(name, len, "_neartextiling", 14u) ||
           ieqAscii(name, len, "_componentselector", 18u);
}

// Inspects a PRES comment payload for any embedded CTAB chunk referencing our per-patch uniforms.
// Returns false if PRES is unparseable or references a genuinely per-patch uniform.
bool checkPresPayloadSafe(const DWORD* presDwords, size_t presCount, bool& outUsesScaleOrColor) noexcept {
    if (!presDwords || presCount < 2u) return false;
    bool foundNestedCtab = false;
    size_t i = 1u; // skip preshader version token (e.g. tx_1_0)
    for (size_t guard = 0u; guard < 1024u && i < presCount; ++guard) {
        const DWORD tok = presDwords[i];
        if (tok == 0x0000FFFFu) break;
        const DWORD op = tok & 0xFFFFu;
        if (op == 0xFFFEu) {
            const DWORD cDwords = (tok >> 16) & 0x7FFFu;
            if (cDwords > presCount || i + 1u > presCount - cDwords) return false;
            if (cDwords >= 8u && presDwords[i + 1u] == 0x42415443u) { // 'CTAB'
                foundNestedCtab = true;
                const auto* ctab = reinterpret_cast<const uint8_t*>(&presDwords[i + 2u]);
                const size_t ctabLen = static_cast<size_t>(cDwords - 1u) * 4u;
                if (ctabLen < 28u) return false;
                uint32_t numConsts = 0u, constInfoOff = 0u;
                std::memcpy(&numConsts, ctab + 12u, 4u);
                std::memcpy(&constInfoOff, ctab + 16u, 4u);
                if (numConsts > 256u || constInfoOff >= ctabLen ||
                    constInfoOff + static_cast<size_t>(numConsts) * 20u > ctabLen) {
                    return false;
                }
                for (uint32_t ci = 0u; ci < numConsts; ++ci) {
                    const uint8_t* e = ctab + constInfoOff + ci * 20u;
                    uint32_t nameOff = 0u;
                    std::memcpy(&nameOff, e, 4u);
                    if (nameOff >= ctabLen) continue;
                    const char* nm = reinterpret_cast<const char*>(ctab + nameOff);
                    const size_t maxLen = ctabLen - nameOff;
                    size_t len = 0u;
                    while (len < maxLen && nm[len] != '\0') ++len;
                    if (len == 0u || len == maxLen) continue;
                    bool isScaleOrCol = false;
                    if (isTerrainPerPatchUniformName(nm, len, isScaleOrCol)) {
                        if (isScaleOrCol) {
                            outUsesScaleOrColor = true;
                        } else {
                            return false;
                        }
                    }
                }
            }
            i += 1u + cDwords;
        } else {
            const DWORD instLen = (tok >> 24) & 0xFu;
            i += 1u + instLen;
        }
    }
    return foundNestedCtab;
}

bool parseTerrainVsBytecode(const DWORD* bc, size_t n, TerrainPassPlan& plan) noexcept {
    if (!bc || n < 2u) return false;
    bool foundCtab = false;
    size_t i = 1u;
    for (size_t guard = 0u; guard < 8192u && i < n; ++guard) {
        const DWORD tok = bc[i];
        if (tok == 0x0000FFFFu) break;
        const DWORD op = tok & 0xFFFFu;
        if (op == 0xFFFEu) {
            const DWORD cDwords = (tok >> 16) & 0x7FFFu;
            if (cDwords > n || i + 1u > n - cDwords) break;
            if (cDwords >= 1u && bc[i + 1u] == 0x53455250u) { // 'PRES'
                if (!checkPresPayloadSafe(&bc[i + 2u], cDwords - 1u, plan.presUsesScaleOrColor)) {
                    return false;
                }
            } else if (cDwords >= 8u && bc[i + 1u] == 0x42415443u) { // 'CTAB'
                foundCtab = true;
                const auto* ctab = reinterpret_cast<const uint8_t*>(&bc[i + 2u]);
                const size_t ctabLen = static_cast<size_t>(cDwords - 1u) * 4u;
                if (ctabLen < 28u) return false;
                uint32_t numConsts = 0u, constInfoOff = 0u;
                std::memcpy(&numConsts, ctab + 12u, 4u);
                std::memcpy(&constInfoOff, ctab + 16u, 4u);
                if (numConsts > 256u || constInfoOff >= ctabLen ||
                    constInfoOff + static_cast<size_t>(numConsts) * 20u > ctabLen) {
                    return false;
                }
                for (uint32_t ci = 0u; ci < numConsts; ++ci) {
                    const uint8_t* e = ctab + constInfoOff + ci * 20u;
                    uint32_t nameOff = 0u;
                    uint16_t regSet = 0u, regIdx = 0u, regCnt = 0u;
                    std::memcpy(&nameOff, e + 0u, 4u);
                    std::memcpy(&regSet,  e + 4u, 2u);
                    std::memcpy(&regIdx,  e + 6u, 2u);
                    std::memcpy(&regCnt,  e + 8u, 2u);
                    if (regSet != 2u || nameOff >= ctabLen) continue; // FLOAT4 only
                    const char* nm = reinterpret_cast<const char*>(ctab + nameOff);
                    const size_t maxLen = ctabLen - nameOff;
                    size_t len = 0u;
                    while (len < maxLen && nm[len] != '\0') ++len;
                    if (len == 0u || len == maxLen) continue;

                    if (regCnt == 1u && regIdx < 256u) {
                        if (ieqAscii(nm, len, "_scaletransxz", 13u)) plan.vsScaleTransXZ = static_cast<int16_t>(regIdx);
                        else if (ieqAscii(nm, len, "_scalebaseuv", 12u)) plan.vsScaleBaseUV = static_cast<int16_t>(regIdx);
                        else if (ieqAscii(nm, len, "_colorlighttex", 14u)) plan.vsColorLightTex = static_cast<int16_t>(regIdx);
                        else if (ieqAscii(nm, len, "_morphdeltaselector", 19u)) plan.vsMorphSelector = static_cast<int16_t>(regIdx);
                        else if (ieqAscii(nm, len, "_nearfarmorphlimits", 19u)) plan.vsMorphLimits = static_cast<int16_t>(regIdx);
                        else if (ieqAscii(nm, len, "_neartextiling", 14u)) plan.vsNearTexTiling = static_cast<int16_t>(regIdx);
                    } else if (regCnt == 3u && static_cast<uint32_t>(regIdx) + 3u <= 256u) {
                        if (ieqAscii(nm, len, "_morphdeltaadder", 16u)) plan.vsMorphAdder = static_cast<int16_t>(regIdx);
                    }
                }
            }
            i += 1u + cDwords;
        } else {
            const DWORD instLen = (tok >> 24) & 0xFu;
            i += 1u + instLen;
        }
    }
    return foundCtab && plan.vsScaleTransXZ >= 0;
}

bool parseTerrainPsBytecode(const DWORD* bc, size_t n, TerrainPassPlan& plan) noexcept {
    if (!bc || n < 2u) return false;
    size_t i = 1u;
    for (size_t guard = 0u; guard < 8192u && i < n; ++guard) {
        const DWORD tok = bc[i];
        if (tok == 0x0000FFFFu) break;
        const DWORD op = tok & 0xFFFFu;
        if (op == 0xFFFEu) {
            const DWORD cDwords = (tok >> 16) & 0x7FFFu;
            if (cDwords > n || i + 1u > n - cDwords) break;
            if (cDwords >= 1u && bc[i + 1u] == 0x53455250u) { // 'PRES'
                if (!checkPresPayloadSafe(&bc[i + 2u], cDwords - 1u, plan.presUsesScaleOrColor)) {
                    return false;
                }
            } else if (cDwords >= 8u && bc[i + 1u] == 0x42415443u) { // 'CTAB'
                const auto* ctab = reinterpret_cast<const uint8_t*>(&bc[i + 2u]);
                const size_t ctabLen = static_cast<size_t>(cDwords - 1u) * 4u;
                if (ctabLen < 28u) return false;
                uint32_t numConsts = 0u, constInfoOff = 0u;
                std::memcpy(&numConsts, ctab + 12u, 4u);
                std::memcpy(&constInfoOff, ctab + 16u, 4u);
                if (numConsts > 256u || constInfoOff >= ctabLen ||
                    constInfoOff + static_cast<size_t>(numConsts) * 20u > ctabLen) {
                    return false;
                }
                for (uint32_t ci = 0u; ci < numConsts; ++ci) {
                    const uint8_t* e = ctab + constInfoOff + ci * 20u;
                    uint32_t nameOff = 0u;
                    uint16_t regSet = 0u, regIdx = 0u, regCnt = 0u;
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

                    if (regSet == 2u && regCnt == 1u && regIdx < 224u) {
                        if (ieqAscii(nm, len, "_componentselector", 18u)) {
                            plan.psComponentSelector = static_cast<int16_t>(regIdx);
                        }
                    } else if (regSet == 3u && regIdx < 16u) {
                        if (ieqAscii(nm, len, "sampletex0_clamp", 16u)) plan.psTex0Stage = static_cast<int8_t>(regIdx);
                        else if (ieqAscii(nm, len, "sampletex2_clamp", 16u)) plan.psTex2Stage = static_cast<int8_t>(regIdx);
                        else if (ieqAscii(nm, len, "sampletex3_wrap", 15u)) plan.psTex3Stage = static_cast<int8_t>(regIdx);
                        else if (ieqAscii(nm, len, "sampletex5_clamp", 16u)) plan.psTex5Stage = static_cast<int8_t>(regIdx);
                        else if (ieqAscii(nm, len, "sampletex6_wrap", 15u) ||
                                 ieqAscii(nm, len, "samplertex6_cube", 16u)) {
                            plan.psTex6Stage = static_cast<int8_t>(regIdx);
                        }
                    }
                }
            }
            i += 1u + cDwords;
        } else {
            const DWORD instLen = (tok >> 24) & 0xFu;
            i += 1u + instLen;
        }
    }
    return true;
}

inline void computeColorLightTex(const uint8_t* patch, float out[2]) noexcept {
    const uint8_t* lm = *reinterpret_cast<const uint8_t* const*>(patch + 0x50);
    if (!lm) {
        out[0] = 0.0f;
        out[1] = 0.0f;
        return;
    }
    const uint32_t wU = *reinterpret_cast<const uint32_t*>(lm + 0x28);
    const float w = static_cast<float>(wU);
    out[0] = (w - 1.0f) / w;
    out[1] = 1.0f / (w + w);
}

inline void computeMorphParams(const uint8_t* terrain, int32_t lod, float scaleY,
                               float outSel[4], float outLim[4], float outAdder[12]) noexcept {
    outSel[0] = (lod == 0) ? scaleY : 0.0f;
    outSel[1] = (lod == 1) ? scaleY : 0.0f;
    outSel[2] = (lod == 2) ? scaleY : 0.0f;
    outSel[3] = (lod == 3) ? scaleY : 0.0f;

    const auto* limSrc = reinterpret_cast<const float*>(terrain + 0x428 + static_cast<size_t>(lod) * 8u);
    outLim[0] = limSrc[0];
    outLim[1] = limSrc[1];
    outLim[2] = 0.0f;
    outLim[3] = 0.0f;

    std::memset(outAdder, 0, sizeof(float) * 12u);
    const uint16_t verHi = *reinterpret_cast<const uint16_t*>(terrain + 0x3AE);
    const uint16_t verLo = *reinterpret_cast<const uint16_t*>(terrain + 0x3AC);
    if (verHi >= 1u && verLo >= 26u) {
        // Verified exact match to QuadPatch::draw (0x1018C2C1..0x1018C43B) & QuadPatch::drawFinal
        outAdder[2] = scaleY;
        if (lod == 0) {
            outAdder[6] = scaleY;
            outAdder[10] = scaleY;
        } else if (lod == 1) {
            outAdder[4] = scaleY;
            outAdder[10] = scaleY;
        } else {
            outAdder[6] = scaleY;
            outAdder[9] = scaleY;
        }
    }
}

struct TerrainVerifyExpect {
    const float* scaleTransXZ = nullptr;
    float scaleBaseUV = 0.0f;
    const float* colorLightTex = nullptr;
    bool hasMorph = false;
    const float* morphSel = nullptr;
    const float* morphLim = nullptr;
    const float* morphAdder = nullptr;
    const float* nearTexTiling = nullptr;
    const float* compSelector = nullptr;
    bool checkTex0 = false;
    IDirect3DBaseTexture9* tex0 = nullptr;
    bool checkTex2 = false;
    IDirect3DBaseTexture9* tex2 = nullptr;
    bool checkTex3 = false;
    IDirect3DBaseTexture9* tex3 = nullptr;
    bool checkTex5 = false;
    IDirect3DBaseTexture9* tex5 = nullptr;
    bool checkTex6 = false;
    IDirect3DBaseTexture9* tex6 = nullptr;
};

void captureAndVerifyPassPlan(TerrainPassPlan& plan, IDirect3DDevice9* dev,
                              const uint8_t* smBytes, const TerrainVerifyExpect& exp) {
    plan = TerrainPassPlan{};
    plan.attempted = true;
    if (!dev || !smBytes || !exp.scaleTransXZ) return;

    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    if (FAILED(dev->GetVertexShader(&vs)) || !vs ||
        FAILED(dev->GetPixelShader(&ps)) || !ps) {
        if (vs) vs->Release();
        if (ps) ps->Release();
        return;
    }

    UINT vsBytes = 0u, psBytes = 0u;
    bool ok = SUCCEEDED(vs->GetFunction(nullptr, &vsBytes)) && vsBytes >= 8u && vsBytes <= 131072u && (vsBytes & 3u) == 0u &&
              SUCCEEDED(ps->GetFunction(nullptr, &psBytes)) && psBytes >= 8u && psBytes <= 131072u && (psBytes & 3u) == 0u;
    if (ok) {
        std::vector<DWORD> vsCode(vsBytes / 4u), psCode(psBytes / 4u);
        if (SUCCEEDED(vs->GetFunction(vsCode.data(), &vsBytes)) &&
            SUCCEEDED(ps->GetFunction(psCode.data(), &psBytes))) {
            ok = parseTerrainVsBytecode(vsCode.data(), vsCode.size(), plan) &&
                 parseTerrainPsBytecode(psCode.data(), psCode.size(), plan);
        } else {
            ok = false;
        }
    }
    // Release temporary COM refs immediately — Effect owns shader lifetimes!
    vs->Release();
    ps->Release();
    if (!ok) return;

    // Self-verify every discovered register & texture stage against StateManager mirrors!
    const auto* smVs = reinterpret_cast<const float*>(smBytes + kSm_VsConstOff);
    const auto* smPs = reinterpret_cast<const float*>(smBytes + kSm_PsConstOff);

    if (!vec4ApproxEq(smVs + static_cast<size_t>(plan.vsScaleTransXZ) * 4u, exp.scaleTransXZ)) return;
    if (plan.vsScaleBaseUV >= 0 && !floatApproxEq(smVs[static_cast<size_t>(plan.vsScaleBaseUV) * 4u], exp.scaleBaseUV)) return;
    if (plan.vsColorLightTex >= 0 && exp.colorLightTex &&
        !vec2ApproxEq(smVs + static_cast<size_t>(plan.vsColorLightTex) * 4u, exp.colorLightTex)) return;

    if (exp.hasMorph) {
        if (plan.vsMorphSelector >= 0 && exp.morphSel &&
            !vec4ApproxEq(smVs + static_cast<size_t>(plan.vsMorphSelector) * 4u, exp.morphSel)) return;
        if (plan.vsMorphLimits >= 0 && exp.morphLim &&
            !vec2ApproxEq(smVs + static_cast<size_t>(plan.vsMorphLimits) * 4u, exp.morphLim)) return;
        if (plan.vsMorphAdder >= 0 && exp.morphAdder) {
            for (size_t r = 0u; r < 3u; ++r) {
                if (!vec3ApproxEq(smVs + (static_cast<size_t>(plan.vsMorphAdder) + r) * 4u,
                                  exp.morphAdder + r * 4u)) {
                    return;
                }
            }
        }
    } else if (plan.vsMorphSelector >= 0 || plan.vsMorphLimits >= 0 || plan.vsMorphAdder >= 0) {
        // Require morph verification if the shader uses morph constants
        return;
    }

    if (plan.vsNearTexTiling >= 0) {
        if (!exp.nearTexTiling ||
            !vec4ApproxEq(smVs + static_cast<size_t>(plan.vsNearTexTiling) * 4u, exp.nearTexTiling)) return;
    }
    if (plan.psComponentSelector >= 0) {
        if (!exp.compSelector ||
            !vec3ApproxEq(smPs + static_cast<size_t>(plan.psComponentSelector) * 4u, exp.compSelector)) return;
    }

    auto verifyTex = [&](int8_t stage, bool shouldCheck, IDirect3DBaseTexture9* expected) -> bool {
        if (stage < 0) return true;
        if (!shouldCheck) return false;
        auto* actual = *reinterpret_cast<IDirect3DBaseTexture9* const*>(
            smBytes + kSm_TexCellsOff + static_cast<size_t>(stage) * 16u);
        return actual == expected;
    };
    if (!verifyTex(plan.psTex0Stage, exp.checkTex0, exp.tex0)) return;
    if (!verifyTex(plan.psTex2Stage, exp.checkTex2, exp.tex2)) return;
    if (!verifyTex(plan.psTex3Stage, exp.checkTex3, exp.tex3)) return;
    if (!verifyTex(plan.psTex5Stage, exp.checkTex5, exp.tex5)) return;
    if (!verifyTex(plan.psTex6Stage, exp.checkTex6, exp.tex6)) return;

    void* smVsObj = *reinterpret_cast<void* const*>(smBytes + kSm_CurVsOff);
    void* smPsObj = *reinterpret_cast<void* const*>(smBytes + kSm_CurPsOff);
    if (!smVsObj || !smPsObj) return;

    plan.capturedScaleUV = exp.scaleBaseUV;
    if (exp.colorLightTex) {
        plan.capturedColorLight[0] = exp.colorLightTex[0];
        plan.capturedColorLight[1] = exp.colorLightTex[1];
    }
    plan.expectedVs = smVsObj;
    plan.expectedPs = smPsObj;
    plan.valid = true;
}

inline void directSetVsConst(int16_t reg, const float* data, uint32_t count) noexcept {
    if (reg < 0) return;
    const uint32_t r = static_cast<uint32_t>(reg);
    g_direct.dev->SetVertexShaderConstantF(r, data, count);
    std::memcpy(g_direct.smBytes + kSm_VsConstOff + r * 16u, data, count * 16u);
}

inline void directSetPsConst(int16_t reg, const float* data, uint32_t count) noexcept {
    if (reg < 0) return;
    const uint32_t r = static_cast<uint32_t>(reg);
    g_direct.dev->SetPixelShaderConstantF(r, data, count);
    std::memcpy(g_direct.smBytes + kSm_PsConstOff + r * 16u, data, count * 16u);
}

inline void directBindTex(int8_t stage, IDirect3DBaseTexture9* tex) noexcept {
    if (stage < 0) return;
    const DWORD s = static_cast<DWORD>(stage);
    if (g_direct.curTex[s] != tex) {
        g_direct.dev->SetTexture(s, tex);
        g_direct.curTex[s] = tex;
        g_direct.texTouched[s] = true;
    }
}

inline bool directBindVb(const void* vbWrap) noexcept {
    if (!vbWrap) return false;
    const auto* vb = static_cast<const uint8_t*>(vbWrap);
    auto* d3dVb = *reinterpret_cast<IDirect3DVertexBuffer9* const*>(vb + 0x08);
    const uint32_t stride = *reinterpret_cast<const uint32_t*>(vb + 0x28);
    if (d3dVb != g_direct.curVb || stride != g_direct.curVbStride) {
        g_direct.dev->SetStreamSource(g_direct.vbStreamIdx, d3dVb, 0u, stride);
        g_direct.curVb = d3dVb;
        g_direct.curVbStride = stride;
        g_direct.vbTouched = true;
    }
    return true;
}

inline bool directBindIb(const void* ibWrap) noexcept {
    if (!ibWrap) return false;
    const auto* ib = static_cast<const uint8_t*>(ibWrap);
    auto* d3dIb = *reinterpret_cast<IDirect3DIndexBuffer9* const*>(ib + 0x08);
    if (d3dIb != g_direct.curIb) {
        g_direct.dev->SetIndices(d3dIb);
        g_direct.curIb = d3dIb;
        g_direct.ibTouched = true;
    }
    return true;
}

inline void directUploadMorphIfChanged(const TerrainPassPlan& plan, int32_t lod) noexcept {
    auto* lastLodPtr = reinterpret_cast<int32_t*>(g_direct.terrain + 0x424);
    const bool needUpdate = g_direct.forceUpload || !g_direct.hasMorph ||
                            g_direct.lastMorphLod != lod || *lastLodPtr != lod;
    *lastLodPtr = lod;
    if (!needUpdate) return;
    float sel[4], lim[4], adder[12];
    computeMorphParams(g_direct.terrain, lod, g_direct.scaleY, sel, lim, adder);
    directSetVsConst(plan.vsMorphSelector, sel, 1u);
    directSetVsConst(plan.vsMorphLimits, lim, 1u);
    directSetVsConst(plan.vsMorphAdder, adder, 3u);
    g_direct.hasMorph = true;
    g_direct.lastMorphLod = lod;
}

inline bool directUploadPatchCommon(const TerrainPassPlan& plan, const uint8_t* patch,
                                    const float scaleTransXZ[4], const float colorLight[2]) noexcept {
    if (plan.presUsesScaleOrColor) {
        if (!floatApproxEq(g_direct.scaleBaseUV, plan.capturedScaleUV, 1e-6f) ||
            !vec2ApproxEq(colorLight, plan.capturedColorLight, 1e-6f)) {
            return false;
        }
    }
    directSetVsConst(plan.vsScaleTransXZ, scaleTransXZ, 1u);
    if (plan.vsScaleBaseUV >= 0 &&
        (g_direct.forceUpload || !g_direct.hasScaleUV || g_direct.lastScaleUV != g_direct.scaleBaseUV)) {
        const float v[4] = {g_direct.scaleBaseUV, 0.0f, 0.0f, 0.0f};
        directSetVsConst(plan.vsScaleBaseUV, v, 1u);
        g_direct.lastScaleUV = g_direct.scaleBaseUV;
        g_direct.hasScaleUV = true;
    }
    if (plan.vsColorLightTex >= 0 &&
        (g_direct.forceUpload || !g_direct.hasColorLight ||
         g_direct.lastColorLight[0] != colorLight[0] || g_direct.lastColorLight[1] != colorLight[1])) {
        const float v[4] = {colorLight[0], colorLight[1], 0.0f, 0.0f};
        directSetVsConst(plan.vsColorLightTex, v, 1u);
        g_direct.lastColorLight[0] = colorLight[0];
        g_direct.lastColorLight[1] = colorLight[1];
        g_direct.hasColorLight = true;
    }
    return directBindVb(*reinterpret_cast<void* const*>(patch + 0x60));
}

inline TerrainPassPlan& getPassPlan(bool isLowTech, int32_t passIdx) noexcept {
    const size_t idx = (isLowTech ? 16u : 0u) + (static_cast<size_t>(passIdx) & 15u);
    return g_passPlans[idx];
}

// ---------------------------------------------------------------------------
// Wave D1: Direct-D3D QuadPatch::draw (Terrain::drawMain pass 0 ZFillLightMap)
// ---------------------------------------------------------------------------
bool drawPatchMainDirect(uint8_t* patch, void*** itPtr) {
    const TerrainPassPlan& plan = *g_direct.curPlan;
    const float scaleTransXZ[4] = {
        g_direct.scaleX * 255.0f,
        g_direct.scaleZ * 255.0f,
        *reinterpret_cast<const float*>(patch + 0x88),
        *reinterpret_cast<const float*>(patch + 0x90)
    };
    float colorLight[2];
    computeColorLightTex(patch, colorLight);

    if (!directUploadPatchCommon(plan, patch, scaleTransXZ, colorLight)) {
        return false;
    }
    directBindTex(plan.psTex0Stage, unwrapEngineTex(*reinterpret_cast<void* const*>(patch + 0x50)));

    void** const visEnd = g_direct.visVec->last;
    const bool mergeDrawCalls = (g_direct.terrain[0x3C4] != 0u);

    if (mergeDrawCalls) {
        while (*itPtr != visEnd) {
            auto* node = static_cast<uint8_t*>(**itPtr);
            if (*reinterpret_cast<void**>(node) != patch) break;

            const int32_t lod = *reinterpret_cast<const int32_t*>(node + 0xF8);
            const int32_t edgeMask = *reinterpret_cast<const int32_t*>(node + 0x100);
            const auto* idxTable = *reinterpret_cast<const int32_t* const*>(node + 0x04);
            int32_t startIdx = idxTable[(lod << 4) + edgeMask];
            int32_t numIdx = idxTable[((lod + 3) << 4) + edgeMask];

            directUploadMorphIfChanged(plan, lod);
            g_direct.forceUpload = false;

            void** it = *itPtr + 1;
            *itPtr = it;
            while (it != visEnd) {
                auto* nextNode = static_cast<uint8_t*>(*it);
                if (*reinterpret_cast<void**>(nextNode) != patch) break;
                const int32_t nextLod = *reinterpret_cast<const int32_t*>(nextNode + 0xF8);
                if (nextLod != lod) break;
                const int32_t nextEdge = *reinterpret_cast<const int32_t*>(nextNode + 0x100);
                const auto* nextTbl = *reinterpret_cast<const int32_t* const*>(nextNode + 0x04);
                const int32_t nextStart = nextTbl[(nextLod << 4) + nextEdge];
                const int32_t nextCount = nextTbl[((nextLod + 3) << 4) + nextEdge];
                if (nextStart == startIdx + numIdx) {
                    numIdx += nextCount;
                } else if (nextStart + nextCount == startIdx) {
                    startIdx -= nextCount;
                    numIdx += nextCount;
                } else {
                    break;
                }
                ++it;
                *itPtr = it;
            }

            if (numIdx >= 3) {
                const uint32_t primCount = static_cast<uint32_t>(numIdx / 3);
                g_direct.dev->DrawIndexedPrimitive(
                    static_cast<D3DPRIMITIVETYPE>(g_direct.primType),
                    0, 0u, g_direct.numVerts, static_cast<UINT>(startIdx), primCount);
                ++g_terrDirect;
            }
        }
    } else {
        void** rbVtbl = *reinterpret_cast<void***>(g_direct.rendBaseObj);
        auto fnGetStats = reinterpret_cast<FnGetStats>(rbVtbl[0x6C / 4]);
        while (*itPtr != visEnd) {
            auto* node = static_cast<uint8_t*>(**itPtr);
            if (*reinterpret_cast<void**>(node) != patch) break;

            const int32_t lod = *reinterpret_cast<const int32_t*>(node + 0xF8);
            const int32_t edgeMask = *reinterpret_cast<const int32_t*>(node + 0x100);
            const auto* idxTable = *reinterpret_cast<const int32_t* const*>(node + 0x04);
            const int32_t startIdx = idxTable[(lod << 4) + edgeMask];
            const int32_t numIdx = idxTable[((lod + 3) << 4) + edgeMask];

            directUploadMorphIfChanged(plan, lod);
            g_direct.forceUpload = false;

            if (numIdx >= 3) {
                const uint32_t primCount = static_cast<uint32_t>(numIdx / 3);
                g_direct.dev->DrawIndexedPrimitive(
                    static_cast<D3DPRIMITIVETYPE>(g_direct.primType),
                    0, 0u, g_direct.numVerts, static_cast<UINT>(startIdx), primCount);
                ++g_terrDirect;

                uint8_t* stats = fnGetStats(g_direct.rendBaseObj);
                if (stats) {
                    *reinterpret_cast<uint32_t*>(stats + 0x268) += 1u;
                    *reinterpret_cast<uint32_t*>(stats + 0x26C) += primCount;
                }
            }
            *itPtr += 1;
        }
    }
    return true;
}

inline bool rangeHasEmittedDraw(const uint8_t* patch, void** beginIt, void** endIt, bool mergeDrawCalls) noexcept {
    if (!patch || !beginIt || !endIt || beginIt == endIt) return false;
    if (!mergeDrawCalls) {
        for (void** it = beginIt; it != endIt; ++it) {
            const auto* node = static_cast<const uint8_t*>(*it);
            if (*reinterpret_cast<void* const*>(node) != patch) break;
            const int32_t lod = *reinterpret_cast<const int32_t*>(node + 0xF8);
            const int32_t edgeMask = *reinterpret_cast<const int32_t*>(node + 0x100);
            const auto* idxTable = *reinterpret_cast<const int32_t* const*>(node + 0x04);
            if (idxTable[((lod + 3) << 4) + edgeMask] >= 3) return true;
        }
        return false;
    }
    void** it = beginIt;
    while (it != endIt) {
        const auto* node = static_cast<const uint8_t*>(*it);
        if (*reinterpret_cast<void* const*>(node) != patch) break;
        const int32_t lod = *reinterpret_cast<const int32_t*>(node + 0xF8);
        const int32_t edgeMask = *reinterpret_cast<const int32_t*>(node + 0x100);
        const auto* idxTable = *reinterpret_cast<const int32_t* const*>(node + 0x04);
        int32_t startIdx = idxTable[(lod << 4) + edgeMask];
        int32_t numIdx = idxTable[((lod + 3) << 4) + edgeMask];
        ++it;
        while (it != endIt) {
            const auto* nextNode = static_cast<const uint8_t*>(*it);
            if (*reinterpret_cast<void* const*>(nextNode) != patch) break;
            const int32_t nextLod = *reinterpret_cast<const int32_t*>(nextNode + 0xF8);
            if (nextLod != lod) break;
            const int32_t nextEdge = *reinterpret_cast<const int32_t*>(nextNode + 0x100);
            const auto* nextTbl = *reinterpret_cast<const int32_t* const*>(nextNode + 0x04);
            const int32_t nextStart = nextTbl[(nextLod << 4) + nextEdge];
            const int32_t nextCount = nextTbl[((nextLod + 3) << 4) + nextEdge];
            if (nextStart == startIdx + numIdx) {
                numIdx += nextCount;
            } else if (nextStart + nextCount == startIdx) {
                startIdx -= nextCount;
                numIdx += nextCount;
            } else {
                break;
            }
            ++it;
        }
        if (numIdx >= 3) return true;
    }
    return false;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookQuadPatchDraw(void* patchPtr, void*** itPtr) {
    if (!g_direct.active || g_direct.mode != TerrainDrawMode::Main || !patchPtr || !itPtr) {
        g_origQuadPatchDraw(patchPtr, itPtr);
        return;
    }

    if (checkAndSyncTerrainEffect()) {
        if (g_direct.inDirect) {
            endDirectMode();
        }
        resetParamCache();
        g_paramCache.active = true;
        g_direct.tex0Deferred = false;
        g_direct.tex5Deferred = false;
    }

    auto* patch = static_cast<uint8_t*>(patchPtr);
    if (!g_direct.visVec) {
        g_direct.isLowTech = (g_direct.terrain[0x35F] != 0u);
        void* quadTree = *reinterpret_cast<void**>(g_direct.terrain + 0x3BC);
        g_direct.visVec = g_fnGetVisibleNodes(quadTree);
        if (!g_direct.visVec) {
            endDirectMode();
            flushDeferredTexParams();
            g_origQuadPatchDraw(patchPtr, itPtr);
            return;
        }
    }

    if (g_direct.inDirect && g_direct.curPlan && g_direct.curPlan->valid) {
        if (!planMatchesSmShaders(*g_direct.curPlan, g_direct.smBytes)) {
            getPassPlan(g_direct.isLowTech, g_direct.curPass) = TerrainPassPlan{};
            endDirectMode();
            flushDeferredTexParams();
        } else {
            void** savedIt = *itPtr;
            if (drawPatchMainDirect(patch, itPtr)) {
                g_direct.tex0Deferred = false;
                if (*itPtr == g_direct.visVec->last) {
                    endDirectMode();
                }
                return;
            }
            // Fallback to retail if preshader constraint prevented direct upload
            *itPtr = savedIt;
            endDirectMode();
            flushDeferredTexParams();
        }
    }

    // Retail path (Patch 1 of pass 0, or fallback)
    void** const savedIt = *itPtr;
    g_origQuadPatchDraw(patchPtr, itPtr);
    ++g_statTerrEffect;

    // Immediately after Patch 1 finishes via retail StateManager::preDraw + DIP,
    // capture/verify pass 0 CTAB plan and switch Patches 2..N to Direct-D3D!
    if (*itPtr != g_direct.visVec->last) {
        const bool mergeDrawCalls = (g_direct.terrain[0x3C4] != 0u);
        const bool emittedDraw = rangeHasEmittedDraw(patch, savedIt, *itPtr, mergeDrawCalls);
        TerrainPassPlan& plan = getPassPlan(g_direct.isLowTech, 0);
        if (!emittedDraw) {
            // Patch 1 emitted 0 prims, so StateManager::preDraw never ran yet.
            // Defer unattempted plan capture until a patch actually flushes pass 0 state;
            // if a valid plan already exists, flush StateManager::preDraw before direct mode.
            if (plan.valid) {
                g_fnStateMgrPreDraw(g_direct.sm);
                if (planMatchesSmShaders(plan, g_direct.smBytes)) {
                    beginDirectMode(&plan, 0, true);
                } else {
                    plan = TerrainPassPlan{};
                }
            }
            return;
        }
        if (!plan.attempted) {
            const float scaleTransXZ[4] = {
                g_direct.scaleX * 255.0f,
                g_direct.scaleZ * 255.0f,
                *reinterpret_cast<const float*>(patch + 0x88),
                *reinterpret_cast<const float*>(patch + 0x90)
            };
            float colorLight[2];
            computeColorLightTex(patch, colorLight);

            const int32_t lastLod = *reinterpret_cast<const int32_t*>(g_direct.terrain + 0x424);
            float morphSel[4], morphLim[4], morphAdder[12];
            TerrainVerifyExpect exp{};
            exp.scaleTransXZ = scaleTransXZ;
            exp.scaleBaseUV = g_direct.scaleBaseUV;
            exp.colorLightTex = colorLight;
            if (lastLod >= 0 && lastLod <= 3) {
                computeMorphParams(g_direct.terrain, lastLod, g_direct.scaleY, morphSel, morphLim, morphAdder);
                exp.hasMorph = true;
                exp.morphSel = morphSel;
                exp.morphLim = morphLim;
                exp.morphAdder = morphAdder;
            }
            exp.checkTex0 = true;
            exp.tex0 = unwrapEngineTex(*reinterpret_cast<void* const*>(patch + 0x50));
            captureAndVerifyPassPlan(plan, g_direct.dev, g_direct.smBytes, exp);
        }
        if (plan.valid) {
            if (!planMatchesSmShaders(plan, g_direct.smBytes)) {
                plan = TerrainPassPlan{};
                return;
            }
            beginDirectMode(&plan, 0, false);
            g_direct.hasScaleUV = true;
            g_direct.lastScaleUV = g_direct.scaleBaseUV;
            computeColorLightTex(patch, g_direct.lastColorLight);
            g_direct.hasColorLight = true;
            g_direct.lastMorphLod = *reinterpret_cast<const int32_t*>(g_direct.terrain + 0x424);
            g_direct.hasMorph = (g_direct.lastMorphLod >= 0 && g_direct.lastMorphLod <= 3);
        }
    }
}

// ---------------------------------------------------------------------------
// Wave D1: Direct-D3D QuadPatch::drawFinal (Terrain::drawFinal passes 3/4/5/11/14)
// ---------------------------------------------------------------------------
inline bool patchHasLod0(const uint8_t* patch, void** it, void** visEnd) noexcept {
    while (it != visEnd) {
        const auto* node = static_cast<const uint8_t*>(*it);
        if (*reinterpret_cast<void* const*>(node) != patch) break;
        if (*reinterpret_cast<const int32_t*>(node + 0xF8) == 0) return true;
        ++it;
    }
    return false;
}

inline bool patchHasNonLod0(const uint8_t* patch, void** it, void** visEnd) noexcept {
    while (it != visEnd) {
        const auto* node = static_cast<const uint8_t*>(*it);
        if (*reinterpret_cast<void* const*>(node) != patch) break;
        if (*reinterpret_cast<const int32_t*>(node + 0xF8) != 0) return true;
        ++it;
    }
    return false;
}

inline void advancePastPatch(const uint8_t* patch, void*** itPtr, void** visEnd) noexcept {
    void** it = *itPtr;
    while (it != visEnd) {
        const auto* node = static_cast<const uint8_t*>(*it);
        if (*reinterpret_cast<void* const*>(node) != patch) break;
        ++it;
    }
    *itPtr = it;
}

inline void updatePatchLastFrame(uint8_t* patch) noexcept {
    void** rbVtbl = *reinterpret_cast<void***>(g_direct.rendBaseObj);
    auto fnGetFrame = reinterpret_cast<FnGetFrameCount>(rbVtbl[0x54 / 4]);
    *reinterpret_cast<uint32_t*>(patch + 0x38) = fnGetFrame(g_direct.rendBaseObj);
}

inline int32_t getLowDetailPass(const uint8_t* patch) noexcept {
    const uint32_t uwFlag = *reinterpret_cast<const uint32_t*>(g_rendBase + kGlobal_UnderWaterFlag);
    return (patch[0x10C] != 0u && uwFlag != 0u) ? 14 : 3;
}

bool drawPatchFinalLowDirect(uint8_t* patch, void*** itPtr) {
    const TerrainPassPlan& plan = *g_direct.curPlan;
    const float scaleTransXZ[4] = {
        g_direct.scaleX * 255.0f,
        g_direct.scaleZ * 255.0f,
        *reinterpret_cast<const float*>(patch + 0x88),
        *reinterpret_cast<const float*>(patch + 0x90)
    };
    float colorLight[2];
    computeColorLightTex(patch, colorLight);

    if (!directUploadPatchCommon(plan, patch, scaleTransXZ, colorLight)) {
        return false;
    }
    if (!directBindIb(*reinterpret_cast<void* const*>(g_direct.terrain + 0xD8))) {
        return false;
    }
    directBindTex(plan.psTex0Stage, unwrapEngineTex(*reinterpret_cast<void* const*>(patch + 0x4C)));
    directBindTex(plan.psTex5Stage, unwrapEngineTex(*reinterpret_cast<void* const*>(patch + 0x48)));

    *reinterpret_cast<int32_t*>(patch + 0xC4) = -1;

    void** const visEnd = g_direct.visVec->last;
    const bool lowDetailOnly = (g_direct.terrain[0x35E] != 0u);
    const bool noMerge = ((g_direct.terrain[0x360] & 1u) != 0u);

    while (*itPtr != visEnd) {
        auto* node = static_cast<uint8_t*>(**itPtr);
        if (*reinterpret_cast<void**>(node) != patch) break;

        const int32_t lod = *reinterpret_cast<const int32_t*>(node + 0xF8);
        if (lod == 0 && !lowDetailOnly) {
            *itPtr += 1;
            continue;
        }

        directUploadMorphIfChanged(plan, lod);
        g_direct.forceUpload = false;

        const int32_t edgeMask = *reinterpret_cast<const int32_t*>(node + 0x100);
        const auto* idxTable = *reinterpret_cast<const int32_t* const*>(node + 0x04);
        int32_t startIdx = idxTable[(lod << 4) + edgeMask];
        int32_t numIdx = idxTable[((lod + 3) << 4) + edgeMask];

        if (noMerge) {
            if (numIdx >= 3) {
                const uint32_t primCount = static_cast<uint32_t>(numIdx / 3);
                g_direct.dev->DrawIndexedPrimitive(
                    static_cast<D3DPRIMITIVETYPE>(g_direct.primType),
                    0, 0u, g_direct.numVerts, static_cast<UINT>(startIdx), primCount);
                ++g_terrDirect;
            }
            *itPtr += 1;
        } else {
            void** it = *itPtr + 1;
            *itPtr = it;
            while (it != visEnd) {
                auto* nextNode = static_cast<uint8_t*>(*it);
                if (*reinterpret_cast<void**>(nextNode) != patch) break;
                const int32_t nextLod = *reinterpret_cast<const int32_t*>(nextNode + 0xF8);
                if (nextLod != lod) break;
                const int32_t nextEdge = *reinterpret_cast<const int32_t*>(nextNode + 0x100);
                const auto* nextTbl = *reinterpret_cast<const int32_t* const*>(nextNode + 0x04);
                const int32_t nextStart = nextTbl[(nextLod << 4) + nextEdge];
                const int32_t nextCount = nextTbl[((nextLod + 3) << 4) + nextEdge];
                if (nextStart == startIdx + numIdx) {
                    numIdx += nextCount;
                } else if (nextStart + nextCount == startIdx) {
                    startIdx -= nextCount;
                    numIdx += nextCount;
                } else {
                    break;
                }
                ++it;
                *itPtr = it;
            }
            if (numIdx >= 3) {
                const uint32_t primCount = static_cast<uint32_t>(numIdx / 3);
                g_direct.dev->DrawIndexedPrimitive(
                    static_cast<D3DPRIMITIVETYPE>(g_direct.primType),
                    0, 0u, g_direct.numVerts, static_cast<UINT>(startIdx), primCount);
                ++g_terrDirect;
            }
        }
    }

    updatePatchLastFrame(patch);
    return true;
}

// Handles close patches with lod == 0 (FullDetail / FullDetailMounten / FullDetailWithEnvMap / UnderWater)
// plus any trailing lod > 0 nodes (LowDiffuse / UnderWater) in the same QuadPatch.
void drawPatchFinalFullAndLow(uint8_t* patch, void*** itPtr) {
    uint8_t* const terr = g_direct.terrain;
    void** const visEnd = g_direct.visVec->last;
    void** const startIt = *itPtr;

    const float scaleTransXZ[4] = {
        g_direct.scaleX * 255.0f,
        g_direct.scaleZ * 255.0f,
        *reinterpret_cast<const float*>(patch + 0x88),
        *reinterpret_cast<const float*>(patch + 0x90)
    };
    float colorLight[2];
    computeColorLightTex(patch, colorLight);

    void* const patchColorMap = *reinterpret_cast<void* const*>(patch + 0x4C);
    void* const patchLowDetMap = *reinterpret_cast<void* const*>(patch + 0x48);
    void* const patchVb = *reinterpret_cast<void* const*>(patch + 0x60);

    *reinterpret_cast<int32_t*>(patch + 0xC4) = -1; // m_lastDetailTexIdx

    auto* const curPassPtr = reinterpret_cast<int32_t*>(terr + 0x348);
    auto* const lastLayerPtr = reinterpret_cast<int32_t*>(terr + 0x420);
    auto* const lastLodPtr = reinterpret_cast<int32_t*>(terr + 0x424);
    const int32_t debugLayer = *reinterpret_cast<const int32_t*>(terr + 0x3C0);
    const auto& layersVec = *reinterpret_cast<const VC71Vector<void*>*>(patch + 0x08);
    void* const* layersArr = layersVec.first;
    const uint32_t detailLayersCount = layersVec.size();
    const auto& matsVec = *reinterpret_cast<const VC71Vector<void*>*>(terr + 0x338);
    void* const* matsArr = matsVec.first;
    const uint32_t detailTexCount = matsVec.size();
    void* envOwner = *reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_BmEnvTexOwner);
    void* envTex = envOwner ? *reinterpret_cast<void**>(static_cast<uint8_t*>(envOwner) + 0x64) : nullptr;
    const bool trackFullStats = ((terr[0x360] & 2u) == 0u);
    void** rbVtbl = *reinterpret_cast<void***>(g_direct.rendBaseObj);
    auto fnGetStats = reinterpret_cast<FnGetStats>(rbVtbl[0x6C / 4]);

    // Helper to execute 1 retail draw for a FullDetail layer (used on 1st draw of an uncaptured pass or fallback)
    auto drawFullLayerRetail = [&](int32_t wantPass, void* ibWrap, void* tex2, void* tex3, void* tex6,
                                   const float nearTiling[4], const float compSel[4],
                                   int32_t startIdx, uint32_t primCount, TerrainPassPlan& plan) {
        endDirectMode();
        if (*curPassPtr != wantPass) {
            g_fnEffectBeginPass(g_direct.effect, static_cast<uint32_t>(wantPass));
            *curPassPtr = wantPass;
        }
        // Push all per-patch & per-layer params via retail EffectParameter::setValue
        callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x1D8), patchColorMap);
        callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x1EC), patchLowDetMap);
        callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x1B8), scaleTransXZ);
        callEffectParamFloat(*reinterpret_cast<void**>(terr + 0x1B4), g_direct.scaleBaseUV);
        callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x28C), colorLight);
        float morphSel[4], morphLim[4], morphAdder[12];
        computeMorphParams(terr, 0, g_direct.scaleY, morphSel, morphLim, morphAdder);
        *lastLodPtr = 0;
        callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x23C), morphSel);
        callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x244), morphLim);
        callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x240), morphAdder);
        if (wantPass != 14) {
            callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x1E0), tex2);
            if (wantPass == 5 || wantPass == 11) {
                callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x1F0), tex6);
            }
            callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x250), nearTiling);
            callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x1E4), tex3);
            callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x1FC), compSel);
        }
        g_fnVbApply(patchVb, g_direct.vbStreamIdx);
        g_fnIbApply(ibWrap);
        g_fnDrawIndexed(g_direct.rendBaseObj, primCount, g_direct.numVerts,
                        g_direct.primType, 0, 0u, static_cast<uint32_t>(startIdx));
        ++g_statTerrEffect;

        // Keep T3 cache coherent with what we just pushed
        resetParamCache();
        g_direct.tex0Deferred = false;
        g_direct.tex5Deferred = false;

        if (!plan.attempted) {
            TerrainVerifyExpect exp{};
            exp.scaleTransXZ = scaleTransXZ;
            exp.scaleBaseUV = g_direct.scaleBaseUV;
            exp.colorLightTex = colorLight;
            exp.hasMorph = true;
            exp.morphSel = morphSel;
            exp.morphLim = morphLim;
            exp.morphAdder = morphAdder;
            if (wantPass != 14) {
                exp.nearTexTiling = nearTiling;
                exp.compSelector = compSel;
                exp.checkTex0 = true;
                exp.tex0 = unwrapEngineTex(patchColorMap);
                exp.checkTex2 = true;
                exp.tex2 = unwrapEngineTex(tex2);
                exp.checkTex3 = true;
                exp.tex3 = unwrapEngineTex(tex3);
                exp.checkTex5 = true;
                exp.tex5 = unwrapEngineTex(patchLowDetMap);
                if (wantPass == 5 || wantPass == 11) {
                    exp.checkTex6 = true;
                    exp.tex6 = unwrapEngineTex(tex6);
                }
            }
            captureAndVerifyPassPlan(plan, g_direct.dev, g_direct.smBytes, exp);
        }
        if (plan.valid) {
            beginDirectMode(&plan, wantPass, false);
            g_direct.hasScaleUV = true;
            g_direct.lastScaleUV = g_direct.scaleBaseUV;
            g_direct.hasColorLight = true;
            g_direct.lastColorLight[0] = colorLight[0];
            g_direct.lastColorLight[1] = colorLight[1];
            g_direct.hasMorph = true;
            g_direct.lastMorphLod = 0;
            if (wantPass != 14) {
                g_direct.hasNearTiling = true;
                std::memcpy(g_direct.lastNearTiling, nearTiling, sizeof(float) * 4u);
                g_direct.hasCompSel = true;
                std::memcpy(g_direct.lastCompSel, compSel, sizeof(float) * 3u);
            }
        }
    };

    // 1. Full-detail sub-phase (lod == 0 nodes across layers -1, 0..6)
    if (layersArr) {
        int32_t firstLayer = -2;
        for (int32_t loopIdx = -1; loopIdx < 7; ++loopIdx) {
            int32_t layer = loopIdx;
            if (layer == firstLayer) continue;
            if (layer == -1) {
                layer = *lastLayerPtr;
                if (layer == -1) continue;
                firstLayer = layer;
            }
            if (debugLayer != -1 && debugLayer == layer) continue;
            if (layer < 0 || layer >= 7 || static_cast<uint32_t>(layer) >= detailLayersCount) continue;

            auto* ld = static_cast<uint8_t*>(layersArr[layer]);
            if (!ld) continue;

            *itPtr = startIt;
            bool layerSetupDone = false;
            int32_t wantPass = 4;
            void* ibWrap = *reinterpret_cast<void**>(ld);
            void* tex2 = nullptr;
            void* tex3 = nullptr;
            void* tex6 = nullptr;
            float nearTiling[4] = {};
            float compSel[4] = {};

            while (*itPtr != visEnd) {
                auto* node = static_cast<uint8_t*>(**itPtr);
                if (*reinterpret_cast<void**>(node) != patch) break;
                if (*reinterpret_cast<const int32_t*>(node + 0xF8) != 0) {
                    *itPtr += 1;
                    continue;
                }

                if (!layerSetupDone) {
                    if (layer == 6) {
                        wantPass = 14;
                    } else {
                        const int32_t matId = *reinterpret_cast<const int32_t*>(ld + 0x20);
                        const int32_t detIdx = matId / 3;
                        if (matId < 0 || static_cast<uint32_t>(matId) >= detailTexCount ||
                            static_cast<uint32_t>(detIdx) >= 2u || !matsArr || !matsArr[matId]) {
                            break;
                        }
                        *reinterpret_cast<int32_t*>(patch + 0xC4) = detIdx;
                        tex2 = *reinterpret_cast<void* const*>(patch + 0x40 + static_cast<size_t>(detIdx) * 4u);

                        *lastLayerPtr = layer;
                        const auto* mat = static_cast<const uint8_t*>(matsArr[matId]);
                        if (mat[0x15] != 0u) {
                            wantPass = 5;
                            tex6 = *reinterpret_cast<void* const*>(mat + 0x0C);
                        } else if (envTex && mat[0x28] != 0u) {
                            wantPass = 11;
                            tex6 = envTex;
                        } else {
                            wantPass = 4;
                            tex6 = nullptr;
                        }
                        nearTiling[0] = *reinterpret_cast<const float*>(mat + 0x1C);
                        nearTiling[1] = *reinterpret_cast<const float*>(mat + 0x20);
                        nearTiling[2] = *reinterpret_cast<const float*>(mat + 0x18);
                        nearTiling[3] = *reinterpret_cast<const float*>(mat + 0x24);
                        tex3 = *reinterpret_cast<void* const*>(mat + 0x04);
                        compSel[0] = *reinterpret_cast<const float*>(ld + 0x14);
                        compSel[1] = *reinterpret_cast<const float*>(ld + 0x18);
                        compSel[2] = *reinterpret_cast<const float*>(ld + 0x1C);
                        compSel[3] = 0.0f;
                    }
                    layerSetupDone = true;
                }

                const auto& lsmVec = *reinterpret_cast<const VC71Vector<uint8_t*>*>(node + 0x08);
                uint8_t* const* lsmArr = lsmVec.first;
                const uint32_t lsmCount = lsmVec.size();
                const uint8_t* lsm = (lsmArr && static_cast<uint32_t>(layer) < lsmCount) ? lsmArr[layer] : nullptr;
                const int32_t indexCount = lsm ? *reinterpret_cast<const int32_t*>(lsm + 0xC0) : 0;
                if (indexCount < 3) {
                    *itPtr += 1;
                    continue;
                }
                const int32_t startIdx = *reinterpret_cast<const int32_t*>(lsm + 0x00);
                const uint32_t primCount = static_cast<uint32_t>(indexCount / 3);

                TerrainPassPlan& plan = getPassPlan(g_direct.isLowTech, wantPass);

                // Transition into Direct-D3D for wantPass if its plan is already verified
                if (plan.valid && (!g_direct.inDirect || g_direct.curPass != wantPass)) {
                    const bool wasDirect = g_direct.inDirect;
                    endDirectMode();
                    if (*curPassPtr != wantPass) {
                        g_fnEffectBeginPass(g_direct.effect, static_cast<uint32_t>(wantPass));
                        *curPassPtr = wantPass;
                        g_fnStateMgrPreDraw(g_direct.sm);
                    } else if (!wasDirect) {
                        g_fnStateMgrPreDraw(g_direct.sm);
                    }
                    if (!planMatchesSmShaders(plan, g_direct.smBytes)) {
                        plan = TerrainPassPlan{};
                    } else {
                        beginDirectMode(&plan, wantPass, true);
                    }
                }

                bool drewDirect = false;
                if (g_direct.inDirect && g_direct.curPass == wantPass && g_direct.curPlan == &plan && plan.valid) {
                    if (directUploadPatchCommon(plan, patch, scaleTransXZ, colorLight) &&
                        directBindIb(ibWrap)) {
                        directUploadMorphIfChanged(plan, 0);
                        if (wantPass != 14) {
                            directBindTex(plan.psTex0Stage, unwrapEngineTex(patchColorMap));
                            directBindTex(plan.psTex2Stage, unwrapEngineTex(tex2));
                            directBindTex(plan.psTex3Stage, unwrapEngineTex(tex3));
                            directBindTex(plan.psTex5Stage, unwrapEngineTex(patchLowDetMap));
                            if (wantPass == 5 || wantPass == 11) {
                                directBindTex(plan.psTex6Stage, unwrapEngineTex(tex6));
                            }
                            if (plan.vsNearTexTiling >= 0 &&
                                (g_direct.forceUpload || !g_direct.hasNearTiling ||
                                 std::memcmp(g_direct.lastNearTiling, nearTiling, 16u) != 0)) {
                                directSetVsConst(plan.vsNearTexTiling, nearTiling, 1u);
                                std::memcpy(g_direct.lastNearTiling, nearTiling, 16u);
                                g_direct.hasNearTiling = true;
                            }
                            if (plan.psComponentSelector >= 0 &&
                                (g_direct.forceUpload || !g_direct.hasCompSel ||
                                 std::memcmp(g_direct.lastCompSel, compSel, 12u) != 0)) {
                                directSetPsConst(plan.psComponentSelector, compSel, 1u);
                                std::memcpy(g_direct.lastCompSel, compSel, 12u);
                                g_direct.hasCompSel = true;
                            }
                        }
                        g_direct.forceUpload = false;
                        g_direct.dev->DrawIndexedPrimitive(
                            static_cast<D3DPRIMITIVETYPE>(g_direct.primType),
                            0, 0u, g_direct.numVerts, static_cast<UINT>(startIdx), primCount);
                        ++g_terrDirect;
                        drewDirect = true;
                    }
                }

                if (!drewDirect) {
                    drawFullLayerRetail(wantPass, ibWrap, tex2, tex3, tex6,
                                        nearTiling, compSel, startIdx, primCount, plan);
                }

                if (trackFullStats) {
                    uint8_t* stats = fnGetStats(g_direct.rendBaseObj);
                    if (stats) {
                        *reinterpret_cast<uint32_t*>(stats + 0x274) += 1u;
                        *reinterpret_cast<uint32_t*>(stats + 0x278) += primCount;
                    }
                }
                *itPtr += 1;
            }
        }
    }

    // 2. Low-detail sub-phase (only if this patch actually has lod != 0 nodes)
    *itPtr = startIt;
    if (!patchHasNonLod0(patch, startIt, visEnd)) {
        advancePastPatch(patch, itPtr, visEnd);
        updatePatchLastFrame(patch);
        return;
    }

    const int32_t lowPass = getLowDetailPass(patch);
    TerrainPassPlan& lowPlan = getPassPlan(g_direct.isLowTech, lowPass);
    if (lowPlan.valid) {
        if (!g_direct.inDirect || g_direct.curPass != lowPass) {
            const bool wasDirect = g_direct.inDirect;
            endDirectMode();
            if (*curPassPtr != lowPass) {
                g_fnEffectBeginPass(g_direct.effect, static_cast<uint32_t>(lowPass));
                *curPassPtr = lowPass;
                g_fnStateMgrPreDraw(g_direct.sm);
            } else if (!wasDirect) {
                g_fnStateMgrPreDraw(g_direct.sm);
            }
            if (!planMatchesSmShaders(lowPlan, g_direct.smBytes)) {
                lowPlan = TerrainPassPlan{};
            } else {
                beginDirectMode(&lowPlan, lowPass, true);
            }
        }
        if (g_direct.inDirect && g_direct.curPass == lowPass && g_direct.curPlan == &lowPlan &&
            drawPatchFinalLowDirect(patch, itPtr)) {
            return;
        }
    }

    // Fallback for uncaptured lowPass on a mixed patch: run retail for the whole low-detail sub-phase
    endDirectMode();
    *itPtr = startIt;
    if (*curPassPtr != lowPass) {
        g_fnEffectBeginPass(g_direct.effect, static_cast<uint32_t>(lowPass));
        *curPassPtr = lowPass;
    }
    callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x1D8), patchColorMap);
    callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x1EC), patchLowDetMap);
    callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x1B8), scaleTransXZ);
    callEffectParamFloat(*reinterpret_cast<void**>(terr + 0x1B4), g_direct.scaleBaseUV);
    callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x28C), colorLight);
    g_fnVbApply(patchVb, g_direct.vbStreamIdx);
    g_fnIbApply(*reinterpret_cast<void**>(terr + 0xD8));

    bool anyLowDrawn = false;
    while (*itPtr != visEnd) {
        auto* node = static_cast<uint8_t*>(**itPtr);
        if (*reinterpret_cast<void**>(node) != patch) break;
        const int32_t lod = *reinterpret_cast<const int32_t*>(node + 0xF8);
        if (lod == 0) {
            *itPtr += 1;
            continue;
        }
        float morphSel[4], morphLim[4], morphAdder[12];
        computeMorphParams(terr, lod, g_direct.scaleY, morphSel, morphLim, morphAdder);
        *lastLodPtr = lod;
        callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x23C), morphSel);
        callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x244), morphLim);
        callEffectParamPtr(*reinterpret_cast<void**>(terr + 0x240), morphAdder);
        const int32_t edgeMask = *reinterpret_cast<const int32_t*>(node + 0x100);
        const auto* idxTable = *reinterpret_cast<const int32_t* const*>(node + 0x04);
        const int32_t startIdx = idxTable[(lod << 4) + edgeMask];
        const int32_t numIdx = idxTable[((lod + 3) << 4) + edgeMask];
        if (numIdx >= 3) {
            g_fnDrawIndexed(g_direct.rendBaseObj, static_cast<uint32_t>(numIdx / 3),
                            g_direct.numVerts, g_direct.primType, 0, 0u, static_cast<uint32_t>(startIdx));
            ++g_statTerrEffect;
            anyLowDrawn = true;
        }
        *itPtr += 1;
    }
    resetParamCache();
    g_direct.tex0Deferred = false;
    g_direct.tex5Deferred = false;
    updatePatchLastFrame(patch);

    if (!anyLowDrawn) {
        return;
    }
    if (!lowPlan.attempted) {
        const int32_t lastLod = *lastLodPtr;
        float morphSel[4], morphLim[4], morphAdder[12];
        TerrainVerifyExpect exp{};
        exp.scaleTransXZ = scaleTransXZ;
        exp.scaleBaseUV = g_direct.scaleBaseUV;
        exp.colorLightTex = colorLight;
        if (lastLod >= 0 && lastLod <= 3) {
            computeMorphParams(terr, lastLod, g_direct.scaleY, morphSel, morphLim, morphAdder);
            exp.hasMorph = true;
            exp.morphSel = morphSel;
            exp.morphLim = morphLim;
            exp.morphAdder = morphAdder;
        }
        if (lowPass != 14) {
            exp.checkTex0 = true;
            exp.tex0 = unwrapEngineTex(patchColorMap);
            exp.checkTex5 = true;
            exp.tex5 = unwrapEngineTex(patchLowDetMap);
        }
        captureAndVerifyPassPlan(lowPlan, g_direct.dev, g_direct.smBytes, exp);
    }
    if (lowPlan.valid) {
        if (!planMatchesSmShaders(lowPlan, g_direct.smBytes)) {
            lowPlan = TerrainPassPlan{};
            return;
        }
        beginDirectMode(&lowPlan, lowPass, false);
        g_direct.hasScaleUV = true;
        g_direct.lastScaleUV = g_direct.scaleBaseUV;
        g_direct.hasColorLight = true;
        g_direct.lastColorLight[0] = colorLight[0];
        g_direct.lastColorLight[1] = colorLight[1];
        g_direct.lastMorphLod = *lastLodPtr;
        g_direct.hasMorph = (g_direct.lastMorphLod >= 0 && g_direct.lastMorphLod <= 3);
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookQuadPatchDrawFinal(void* patchPtr, void*** itPtr) {
    if (!g_direct.active || g_direct.mode != TerrainDrawMode::Final || !patchPtr || !itPtr) {
        g_origQuadPatchDrawFinal(patchPtr, itPtr);
        return;
    }

    if (checkAndSyncTerrainEffect()) {
        if (g_direct.inDirect) {
            endDirectMode();
        }
        resetParamCache();
        g_paramCache.active = true;
        g_direct.tex0Deferred = false;
        g_direct.tex5Deferred = false;
    }

    auto* patch = static_cast<uint8_t*>(patchPtr);
    if (!g_direct.visVec) {
        g_direct.isLowTech = (g_direct.terrain[0x35F] != 0u);
        void* quadTree = *reinterpret_cast<void**>(g_direct.terrain + 0x3BC);
        g_direct.visVec = g_fnGetVisibleNodes(quadTree);
        if (!g_direct.visVec) {
            endDirectMode();
            flushDeferredTexParams();
            g_origQuadPatchDrawFinal(patchPtr, itPtr);
            return;
        }
    }

    void** const visEnd = g_direct.visVec->last;
    const bool lowDetailOnly = (g_direct.terrain[0x35E] != 0u);
    const bool hasLod0 = !lowDetailOnly && patchHasLod0(patch, *itPtr, visEnd);

    if (!hasLod0) {
        // Pure Low-Detail patch (~88/104 patches on Omaha!)
        const int32_t wantPass = getLowDetailPass(patch);
        TerrainPassPlan& plan = getPassPlan(g_direct.isLowTech, wantPass);

        if (plan.valid && (!g_direct.inDirect || g_direct.curPass != wantPass)) {
            auto* curPassPtr = reinterpret_cast<int32_t*>(g_direct.terrain + 0x348);
            const bool wasDirect = g_direct.inDirect;
            endDirectMode();
            if (*curPassPtr != wantPass) {
                g_fnEffectBeginPass(g_direct.effect, static_cast<uint32_t>(wantPass));
                *curPassPtr = wantPass;
                g_fnStateMgrPreDraw(g_direct.sm);
            } else if (!wasDirect) {
                g_fnStateMgrPreDraw(g_direct.sm);
            }
            if (!planMatchesSmShaders(plan, g_direct.smBytes)) {
                plan = TerrainPassPlan{};
            } else {
                beginDirectMode(&plan, wantPass, true);
            }
        }

        if (g_direct.inDirect && g_direct.curPass == wantPass && g_direct.curPlan == &plan && plan.valid) {
            void** savedIt = *itPtr;
            if (drawPatchFinalLowDirect(patch, itPtr)) {
                g_direct.tex0Deferred = false;
                g_direct.tex5Deferred = false;
                if (*itPtr == visEnd) {
                    endDirectMode();
                }
                return;
            }
            *itPtr = savedIt;
            endDirectMode();
            flushDeferredTexParams();
        } else {
            endDirectMode();
            flushDeferredTexParams();
        }

        // First patch of wantPass (or fallback): run exact retail QuadPatch::drawFinal
        void** const savedIt = *itPtr;
        g_origQuadPatchDrawFinal(patchPtr, itPtr);
        ++g_statTerrEffect;

        if (*itPtr != visEnd && *reinterpret_cast<const int32_t*>(g_direct.terrain + 0x348) == wantPass) {
            const bool noMerge = ((g_direct.terrain[0x360] & 1u) != 0u);
            const bool emittedDraw = rangeHasEmittedDraw(patch, savedIt, *itPtr, !noMerge);
            if (!emittedDraw) {
                if (plan.valid) {
                    g_fnStateMgrPreDraw(g_direct.sm);
                    if (planMatchesSmShaders(plan, g_direct.smBytes)) {
                        beginDirectMode(&plan, wantPass, true);
                    } else {
                        plan = TerrainPassPlan{};
                    }
                }
                return;
            }
            if (!plan.attempted) {
                const float scaleTransXZ[4] = {
                    g_direct.scaleX * 255.0f,
                    g_direct.scaleZ * 255.0f,
                    *reinterpret_cast<const float*>(patch + 0x88),
                    *reinterpret_cast<const float*>(patch + 0x90)
                };
                float colorLight[2];
                computeColorLightTex(patch, colorLight);
                const int32_t lastLod = *reinterpret_cast<const int32_t*>(g_direct.terrain + 0x424);
                float morphSel[4], morphLim[4], morphAdder[12];
                TerrainVerifyExpect exp{};
                exp.scaleTransXZ = scaleTransXZ;
                exp.scaleBaseUV = g_direct.scaleBaseUV;
                exp.colorLightTex = colorLight;
                if (lastLod >= 0 && lastLod <= 3) {
                    computeMorphParams(g_direct.terrain, lastLod, g_direct.scaleY, morphSel, morphLim, morphAdder);
                    exp.hasMorph = true;
                    exp.morphSel = morphSel;
                    exp.morphLim = morphLim;
                    exp.morphAdder = morphAdder;
                }
                if (wantPass != 14) {
                    exp.checkTex0 = true;
                    exp.tex0 = unwrapEngineTex(*reinterpret_cast<void* const*>(patch + 0x4C));
                    exp.checkTex5 = true;
                    exp.tex5 = unwrapEngineTex(*reinterpret_cast<void* const*>(patch + 0x48));
                }
                captureAndVerifyPassPlan(plan, g_direct.dev, g_direct.smBytes, exp);
            }
            if (plan.valid) {
                if (!planMatchesSmShaders(plan, g_direct.smBytes)) {
                    plan = TerrainPassPlan{};
                    return;
                }
                beginDirectMode(&plan, wantPass, false);
                g_direct.hasScaleUV = true;
                g_direct.lastScaleUV = g_direct.scaleBaseUV;
                computeColorLightTex(patch, g_direct.lastColorLight);
                g_direct.hasColorLight = true;
                g_direct.lastMorphLod = *reinterpret_cast<const int32_t*>(g_direct.terrain + 0x424);
                g_direct.hasMorph = (g_direct.lastMorphLod >= 0 && g_direct.lastMorphLod <= 3);
            }
        }
        return;
    }

    // Close patch with lod == 0 nodes (FullDetail + optional LowDiffuse)
    drawPatchFinalFullAndLow(patch, itPtr);
    g_direct.tex0Deferred = false;
    g_direct.tex5Deferred = false;
    if (*itPtr == visEnd) {
        endDirectMode();
    }
}

// ---------------------------------------------------------------------------
// Bonus: Cached ClassManager::getSingleton("HeightmapCluster") (3x/frame)
// ---------------------------------------------------------------------------
PR_HOOK_ALIGN void* __cdecl getCachedHeightmapCluster() {
    if (!g_rendBase) return nullptr;
    auto* terrain = *reinterpret_cast<uint8_t**>(g_rendBase + proffsets::renddx9::kGlobal_Terrain);
    if (terrain) {
        // Verified Terrain::m_heightmapCluster (+0x2DC) in RendDX9.dll (0x100D9CA6 / 0x100DFA05).
        void* liveHmc = *reinterpret_cast<void* const*>(terrain + 0x2DC);
        if (liveHmc) {
            g_cachedHeightmapTerrain = terrain;
            g_cachedHeightmapCluster = liveHmc;
            return liveHmc;
        }
        if (terrain == g_cachedHeightmapTerrain && g_cachedHeightmapCluster) {
            return g_cachedHeightmapCluster;
        }
    } else {
        g_cachedHeightmapTerrain = nullptr;
        g_cachedHeightmapCluster = nullptr;
    }

    void* classMgr = *reinterpret_cast<void**>(g_rendBase + kGlobal_ClassManager);
    if (!classMgr) return nullptr;
    auto fnStrCtor = *reinterpret_cast<FnVc71StrCtorCStr*>(g_rendBase + proffsets::renddx9::kIat_Vc71Str_CtorCStr);
    auto fnStrDtor = *reinterpret_cast<FnVc71StrDtor*>(g_rendBase + proffsets::renddx9::kIat_Vc71Str_Dtor);
    if (!fnStrCtor || !fnStrDtor) return nullptr;

    alignas(4) uint8_t strBuf[0x1C] = {};
    fnStrCtor(strBuf, reinterpret_cast<const char*>(g_rendBase + kStr_HeightmapCluster));
    void** vt = *reinterpret_cast<void***>(classMgr);
    void* res = reinterpret_cast<FnClassMgrGetSingleton>(vt[0x48 / 4])(
        classMgr, reinterpret_cast<const VC71String*>(strBuf));
    fnStrDtor(strBuf);
    if (res && terrain) {
        g_cachedHeightmapTerrain = terrain;
        g_cachedHeightmapCluster = res;
    }
    return res;
}

bool patchHeightmapClusterSite(uint8_t* site, size_t len, uint32_t expectedStrAddr,
                               uint32_t expectedCtorIat, uint32_t expectedCmAddr,
                               uint32_t expectedDtorIat, uint8_t ebpDisp,
                               bool hasLeadingFstp, uint8_t destMode,
                               TerrainOptLogFn logFn, const char* label) {
    if (!isReadable(site, len)) return false;

    const size_t o = hasLeadingFstp ? 6u : 0u;
    auto rd32 = [&](size_t off) -> uint32_t {
        uint32_t v = 0u;
        std::memcpy(&v, site + off, 4u);
        return v;
    };

    // Validate exact retail instruction pattern (relocation-safe)
    if (site[0] != 0x68u || rd32(1u) != expectedStrAddr) return false;
    if (hasLeadingFstp) {
        static const uint8_t kFstp[6] = {0xD9, 0x99, 0x94, 0x01, 0x00, 0x00};
        if (std::memcmp(site + 5u, kFstp, 6u) != 0) return false;
    }
    if (site[5u + o] != 0x8Du || site[6u + o] != 0x4Du || site[7u + o] != ebpDisp) return false;
    if (site[8u + o] != 0xFFu || site[9u + o] != 0x15u || rd32(10u + o) != expectedCtorIat) return false;
    if (site[14u + o] != 0x8Bu || site[15u + o] != 0x0Du || rd32(16u + o) != expectedCmAddr) return false;
    if (site[26u + o] != 0xFFu || site[27u + o] != 0x52u || site[28u + o] != 0x48u) return false;

    const size_t dtorOff = (destMode == 2u) ? (35u + o) : (34u + o);
    if (dtorOff + 6u != len) return false;
    if (site[dtorOff] != 0xFFu || site[dtorOff + 1u] != 0x15u || rd32(dtorOff + 2u) != expectedDtorIat) {
        return false;
    }

    uint8_t repl[48];
    if (len > sizeof(repl)) return false;
    std::memset(repl, 0x90, len);
    size_t p = 0u;
    if (hasLeadingFstp) {
        static const uint8_t kFstp[6] = {0xD9, 0x99, 0x94, 0x01, 0x00, 0x00};
        std::memcpy(repl + p, kFstp, 6u);
        p += 6u;
    }
    // E8 rel32 -> getCachedHeightmapCluster
    repl[p] = 0xE8u;
    const int32_t rel = static_cast<int32_t>(
        reinterpret_cast<intptr_t>(&getCachedHeightmapCluster) -
        reinterpret_cast<intptr_t>(site + p + 5u));
    std::memcpy(repl + p + 1u, &rel, 4u);
    p += 5u;

    if (destMode == 0u) {        // mov esi, eax
        repl[p++] = 0x8Bu;
        repl[p++] = 0xF0u;
    } else if (destMode == 1u) { // mov edi, eax
        repl[p++] = 0x8Bu;
        repl[p++] = 0xF8u;
    } else {                     // mov [ebp-4], eax
        repl[p++] = 0x89u;
        repl[p++] = 0x45u;
        repl[p++] = 0xFCu;
    }

    ScopedProtect guard(site, len, PAGE_EXECUTE_READWRITE);
    if (!guard.ok()) {
        if (logFn) logFn("terrain_opt skip %s: VirtualProtect failed", label);
        return false;
    }
    std::memcpy(site, repl, len);
    guard.flushCode();
    return true;
}

int installHeightmapClusterCachePatches(uint8_t* rendBase, TerrainOptLogFn logFn) {
    const uint32_t strAddr = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(rendBase + kStr_HeightmapCluster));
    const uint32_t ctorIat = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(rendBase + proffsets::renddx9::kIat_Vc71Str_CtorCStr));
    const uint32_t cmAddr  = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(rendBase + kGlobal_ClassManager));
    const uint32_t dtorIat = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(rendBase + proffsets::renddx9::kIat_Vc71Str_Dtor));

    int ok = 0;
    ok += patchHeightmapClusterSite(rendBase + kPatch_Terrain_HmcSite1, 40u,
                                    strAddr, ctorIat, cmAddr, dtorIat, 0xE0u, false, 0u,
                                    logFn, "Terrain::worldBegin HMC") ? 1 : 0;
    ok += patchHeightmapClusterSite(rendBase + kPatch_Terrain_HmcSite2, 46u,
                                    strAddr, ctorIat, cmAddr, dtorIat, 0xCCu, true, 1u,
                                    logFn, "Terrain::updateWater HMC") ? 1 : 0;
    ok += patchHeightmapClusterSite(rendBase + kPatch_Terrain_HmcSite3, 41u,
                                    strAddr, ctorIat, cmAddr, dtorIat, 0xD8u, false, 2u,
                                    logFn, "Terrain::drawWater HMC") ? 1 : 0;
    return ok;
}

// ---------------------------------------------------------------------------
// T2: Global Effect::setTechnique 128-entry 2-way set-associative cache
// ---------------------------------------------------------------------------
PR_HOOK_ALIGN uint8_t __attribute__((thiscall)) hookEffectSetTechnique(void* self, const VC71String* name) {
    if (!self || !name) {
        return g_origSetTechnique(self, name);
    }

    const auto* bytes = static_cast<const uint8_t*>(self);
    // Verified retail RendDX9.dll Effect layout: +0x08 ID3DXEffect*, +0x2C m_techniques._Myhead,
    // +0x30 m_techniques._Mysize, +0x34 EffectTechnique*, +0x38 VC71String current technique name.
    const void* d3dx = *reinterpret_cast<void* const*>(bytes + 0x08);
    const void* techMapHead = *reinterpret_cast<void* const*>(bytes + 0x2C);
    const uint32_t techMapSize = *reinterpret_cast<const uint32_t*>(bytes + 0x30);
    const void* techPtr = *reinterpret_cast<void* const*>(bytes + 0x34);

    // Fast-path 1 (already active): check Effect::m_currentTechniqueName (+0x38) AND verify
    // ID3DXEffect::GetCurrentTechnique() actually matches techPtr->handle (+0x1C).
    // Retail calls ID3DXEffect::SetTechnique directly (e.g., state techniques / PostProduction)
    // without updating Effect+0x38; skipping SetTechnique when D3DX diverged causes a black screen!
    if (d3dx && techPtr &&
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

    // Fast-path 2 (cached technique switch): hit (self, d3dx, techMapHead, techMapRoot, techMapSize, nameHash) and call
    // retail Effect::setTechniqueRecord(self, slot.techPtr) directly, skipping std::map::find.
    const void* techMapRoot = (techMapHead && techMapSize > 0u)
        ? static_cast<const Vc71TreeNode*>(techMapHead)->parent
        : nullptr;
    const char* nameStr = name->c_str();
    const uint64_t nameHash = nameStr ? fnv1a64(nameStr, name->size) : 0ull;
    const size_t setIdx = ((reinterpret_cast<uintptr_t>(self) >> 5) ^
                           static_cast<size_t>(nameHash)) & (kTechCacheSets - 1u);
    TechCacheEntry* ways = &g_techCache[setIdx * kTechCacheWays];

    if (d3dx && techMapHead && techMapRoot && g_fnSetTechniqueRecord) {
        for (size_t w = 0; w < kTechCacheWays; ++w) {
            const TechCacheEntry& slot = ways[w];
            if (slot.self == self && slot.d3dx == d3dx &&
                slot.techMapHead == techMapHead &&
                slot.techMapRoot == techMapRoot &&
                slot.techMapSize == techMapSize && slot.nameHash == nameHash &&
                slot.techPtr != nullptr &&
                *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(slot.techPtr) + 0x1C) != nullptr &&
                vc71StringEquals(reinterpret_cast<const VC71String*>(slot.techPtr), name)) {
                g_techCacheMru[setIdx] = static_cast<uint8_t>(w);
                ++g_techFastSet;
                return g_fnSetTechniqueRecord(self, slot.techPtr);
            }
        }
    }

    const uint8_t ok = g_origSetTechnique(self, name);
    if (ok) {
        const void* newD3dx = *reinterpret_cast<void* const*>(bytes + 0x08);
        const void* newMapHead = *reinterpret_cast<void* const*>(bytes + 0x2C);
        const uint32_t newMapSize = *reinterpret_cast<const uint32_t*>(bytes + 0x30);
        const void* newMapRoot = (newMapHead && newMapSize > 0u)
            ? static_cast<const Vc71TreeNode*>(newMapHead)->parent
            : nullptr;
        const void* newTech = *reinterpret_cast<void* const*>(bytes + 0x34);
        if (newD3dx && newMapHead && newMapRoot && newTech &&
            *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(newTech) + 0x1C) != nullptr) {
            size_t victim = (g_techCacheMru[setIdx] ^ 1u) & 1u;
            for (size_t w = 0; w < kTechCacheWays; ++w) {
                if (ways[w].self == self && ways[w].d3dx == newD3dx && ways[w].nameHash == nameHash) {
                    victim = w;
                    break;
                }
                if (!ways[w].self) {
                    victim = w;
                    break;
                }
            }
            ways[victim].self = self;
            ways[victim].d3dx = newD3dx;
            ways[victim].techMapHead = newMapHead;
            ways[victim].techMapRoot = newMapRoot;
            ways[victim].techPtr = newTech;
            ways[victim].techMapSize = newMapSize;
            ways[victim].nameHash = nameHash;
            g_techCacheMru[setIdx] = static_cast<uint8_t>(victim);
        }
    }
    ++g_techMiss;
    return ok;
}

bool installEffectSetTechniqueDetour(uint8_t* rendBase, TerrainOptLogFn logFn) {
    static const uint8_t kExpectedSetTech[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00};
    static const uint8_t kExpectedSetTechRec[16] = {
        0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x56, 0x8B,
        0xF1, 0x50, 0x8D, 0x4E, 0x38, 0x89, 0x46, 0x34
    };

    uint8_t* recSite = rendBase + proffsets::renddx9::kFn_Effect_SetTechniqueRecord;
    if (isReadable(recSite, sizeof(kExpectedSetTechRec)) &&
        std::memcmp(recSite, kExpectedSetTechRec, sizeof(kExpectedSetTechRec)) == 0) {
        g_fnSetTechniqueRecord = reinterpret_cast<FnEffectSetTechniqueRecord>(recSite);
    } else {
        g_fnSetTechniqueRecord = nullptr;
        if (logFn) {
            logFn("terrain_opt: Effect::setTechniqueRecord @ +0x%X prologue mismatch; Fast-path 2 disabled",
                  static_cast<unsigned>(proffsets::renddx9::kFn_Effect_SetTechniqueRecord));
        }
    }

    uint8_t* site = rendBase + proffsets::renddx9::kFn_Effect_SetTechnique;
    void* orig = nullptr;
    if (!patchDetourWithTrampoline(site, kExpectedSetTech, sizeof(kExpectedSetTech),
                                   reinterpret_cast<const void*>(&hookEffectSetTechnique),
                                   &orig, g_stubPage, g_stubOffset,
                                   logFn, "Effect::setTechnique")) {
        g_fnSetTechniqueRecord = nullptr;
        return false;
    }
    g_origSetTechnique = reinterpret_cast<FnEffectSetTechnique>(orig);
    return true;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookShaderManagerReloadAllEffects(void* self) {
    if (g_direct.inDirect) {
        endDirectMode();
    }
    g_origReloadAllEffects(self);
    resetTerrainCaches();
    lodfade::resetDeviceCaches();
    resetHudOptCaches();
    resetLightManagerCaches();
}

bool installReloadAllEffectsDetour(uint8_t* rendBase, TerrainOptLogFn logFn) {
    // Verified retail RendDX9.dll ShaderManager::reloadAllEffects @ 0x10023730
    static const uint8_t kExpectedReloadAll[10] = {
        0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x38, 0x56, 0x57, 0x8B, 0xF9
    };
    uint8_t* site = rendBase + kFn_ShaderManager_ReloadAllEffects;
    void* orig = nullptr;
    if (!patchDetourWithTrampoline(site, kExpectedReloadAll, sizeof(kExpectedReloadAll),
                                   reinterpret_cast<const void*>(&hookShaderManagerReloadAllEffects),
                                   &orig, g_stubPage, g_stubOffset,
                                   logFn, "ShaderManager::reloadAllEffects")) {
        return false;
    }
    g_origReloadAllEffects = reinterpret_cast<FnShaderMgrReloadAll>(orig);
    return true;
}

// ---------------------------------------------------------------------------
// T3 + Wave D1: Per-patch EffectParameter dedup & Direct-D3D drawMain/drawFinal
// ---------------------------------------------------------------------------
bool g_optTerrainDetailLod = false;

PR_HOOK_ALIGN void __attribute__((thiscall)) hookTerrainDrawMain(void* self) {
    if (g_optTerrainDetailLod && self) {
        // PR's TerrainShader_Hi.fxh hardcodes FullDetail->LowDetail fade Boundary = 300.0m,
        // while retail TerrainCuller::param18 (lodSwitchDistance) is 64/80/100 (48/60/75m at 1x zoom).
        // Raising only param18 (+0x18) to 430 (~322m at 1x zoom) leaves param14 (baseCellSize=64)
        // untouched and skips Low terrain quality (terr+0x35E != 0, which has no FullDetail pass).
        auto* terr = static_cast<uint8_t*>(self);
        if (terr[0x35E] == 0u) {
            auto* culler = *reinterpret_cast<uint8_t**>(terr + 0x3BC);
            if (culler) {
                auto& lodSwitch = *reinterpret_cast<int32_t*>(culler + 0x18);
                if (lodSwitch < 430) lodSwitch = 430;
            }
        }
    }
    TerrainDirectScope scope(self, TerrainDrawMode::Main);
    g_origDrawMain(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookTerrainDrawFinal(void* self) {
    TerrainDirectScope scope(self, TerrainDrawMode::Final);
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

PR_HOOK_ALIGN void __attribute__((fastcall)) terrainSetTex0Cached(void* param, void** vptr, const void* val) {
    if (g_direct.active && g_direct.inDirect && g_direct.curPlan && g_direct.curPlan->valid) {
        g_direct.tex0Deferred = true;
        g_direct.pendingTex0Param = param;
        g_direct.pendingTex0Vptr = vptr;
        g_direct.pendingTex0Val = val;
        ++g_paramSkip;
        return;
    }
    terrainSetTexCached(g_paramCache.tex0, param, vptr, val);
}

PR_HOOK_ALIGN void __attribute__((fastcall)) terrainSetTex5Cached(void* param, void** vptr, const void* val) {
    if (g_direct.active && g_direct.inDirect && g_direct.curPlan && g_direct.curPlan->valid) {
        g_direct.tex5Deferred = true;
        g_direct.pendingTex5Param = param;
        g_direct.pendingTex5Vptr = vptr;
        g_direct.pendingTex5Val = val;
        ++g_paramSkip;
        return;
    }
    terrainSetTexCached(g_paramCache.tex5, param, vptr, val);
}

PR_HOOK_ALIGN void __attribute__((fastcall)) terrainSetScaleUVCached(void* param, void** vptr, float val) {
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

PR_HOOK_ALIGN void __attribute__((fastcall)) terrainSetColorLightCached(void* param, const float* xy, void** vptr) {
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

int installParamDedupHooks(uint8_t* rendBase, TerrainOptLogFn logFn, int& outDirectHooks) {
    outDirectHooks = 0;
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
            if (patchRel32Call(rendBase + kCallSite_DrawMain_QuadPatchDraw,
                               reinterpret_cast<uintptr_t>(rendBase + kFn_QuadPatch_Draw),
                               reinterpret_cast<const void*>(&hookQuadPatchDraw),
                               reinterpret_cast<void**>(&g_origQuadPatchDraw),
                               logFn,
                               "QuadPatch::draw")) {
                ++outDirectHooks;
            }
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
            if (patchRel32Call(rendBase + kCallSite_DrawFinal_QuadPatchDrawFinal,
                               reinterpret_cast<uintptr_t>(rendBase + kFn_QuadPatch_DrawFinal),
                               reinterpret_cast<const void*>(&hookQuadPatchDrawFinal),
                               reinterpret_cast<void**>(&g_origQuadPatchDrawFinal),
                               logFn,
                               "QuadPatch::drawFinal")) {
                ++outDirectHooks;
            }
        }
    }
    return ok;
}

} // namespace

bool installTerrainOptHooks(HMODULE rendMod, const Config& cfg, TerrainOptLogFn logFn) {
    if (!rendMod || !cfg.optTerrain) return false;

    g_optTerrainDetailLod = cfg.optTerrainDetailLod;
    uint8_t* rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_rendBase = rendBase;
    g_fnGetVisibleNodes = reinterpret_cast<FnQuadTreeGetVis>(rendBase + kFn_QuadTree_GetVisibleNodes);
    g_fnEffectBeginPass = reinterpret_cast<FnEffectBeginPass>(rendBase + kFn_Effect_BeginPass);
    g_fnStateMgrPreDraw = reinterpret_cast<FnStateMgrPreDraw>(rendBase + proffsets::renddx9::kFn_StateManagerPreDraw);
    g_fnVbApply = reinterpret_cast<FnVbApply>(rendBase + kFn_Vb_Apply);
    g_fnIbApply = reinterpret_cast<FnIbApply>(rendBase + kFn_Ib_Apply);
    g_fnDrawIndexed = reinterpret_cast<FnDrawIndexed>(rendBase + kFn_DrawIndexed);

    std::memset(g_techCache, 0, sizeof(g_techCache));
    std::memset(g_techCacheMru, 0, sizeof(g_techCacheMru));
    resetParamCache();
    g_paramCache.active = false;
    clearTerrainDirectPlans();
    g_cachedHeightmapCluster = nullptr;
    g_cachedHeightmapTerrain = nullptr;

    const bool t2Ok = installEffectSetTechniqueDetour(rendBase, logFn);
    const bool reloadOk = installReloadAllEffectsDetour(rendBase, logFn);
    int directHooks = 0;
    const int t3Ok = installParamDedupHooks(rendBase, logFn, directHooks);
    const int hmcOk = installHeightmapClusterCachePatches(rendBase, logFn);

    protectExecStubReadOnly(g_stubPage);

    if (logFn) {
        logFn("terrain_opt hooks installed: t2_tech=%d reload=%d t3_params=%d/7 direct=%d/2 hmc=%d/3 detail_lod=%d",
              t2Ok ? 1 : 0, reloadOk ? 1 : 0, t3Ok, directHooks, hmcOk, g_optTerrainDetailLod ? 1 : 0);
    }
    return t2Ok || reloadOk || (t3Ok > 0) || (hmcOk > 0);
}

void resetTerrainCaches() {
    std::memset(g_techCache, 0, sizeof(g_techCache));
    std::memset(g_techCacheMru, 0, sizeof(g_techCacheMru));
    resetParamCache();
    g_paramCache.active = false;
    clearTerrainDirectPlans();
    g_cachedHeightmapCluster = nullptr;
    g_cachedHeightmapTerrain = nullptr;
}

void logTerrainOptStats(TerrainOptLogFn logFn) {
    if (!logFn) return;
    if (g_techSkip == 0 && g_techFastSet == 0 && g_techMiss == 0 &&
        g_paramSkip == 0 && g_paramCall == 0 &&
        g_terrDirect == 0 && g_statTerrEffect == 0) {
        return;
    }
    logFn("terrain_opt: techSkip=%llu techFastSet=%llu techMiss=%llu paramSkip=%llu paramCall=%llu terrDirect=%llu terrEffect=%llu",
          static_cast<unsigned long long>(g_techSkip),
          static_cast<unsigned long long>(g_techFastSet),
          static_cast<unsigned long long>(g_techMiss),
          static_cast<unsigned long long>(g_paramSkip),
          static_cast<unsigned long long>(g_paramCall),
          static_cast<unsigned long long>(g_terrDirect),
          static_cast<unsigned long long>(g_statTerrEffect));
}

} // namespace propti
