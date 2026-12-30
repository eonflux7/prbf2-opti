#include "frame_internal.h"

#include <d3d9.h>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <vector>

#include "pr_offsets.h"
#include "timing.h"

namespace propti::frame {

namespace {

// ---------------------------------------------------------------------------
// 5. Wave 3B: Fast SSE2 SpriteParticleRenderer::prepare + flat LSD radix sort
// ---------------------------------------------------------------------------
// Retail 0x10171AB0 burns ~0.23 ms/f calling view->getViewMatrix() per particle,
// running x87 fmod/floor/_ftol2 on every particle, and sorting via a 4-pass
// intrusive linked-list bucket sort (8 random pointer dereferences per particle).

using FnMat4FullInvertF   = void (__fastcall *)(const Mat4*, Mat4*);
using FnMat4MultF         = void (__attribute__((thiscall)) *)(Mat4*, const Mat4*, const Mat4*);
using FnRendSafeAcos      = float (__stdcall *)(float);
using FnEmitVecInsert     = void (__attribute__((thiscall)) *)(VC71Vector<void*>*, void**, uint32_t, void**);
using FnSpritePrepareEmit = void (__attribute__((thiscall)) *)(void*, void*, void*, void*);
using FnSpritePrep        = void (__attribute__((thiscall)) *)(void*, void*, VC71Vector<void*>*, float, uint32_t);

// Retail RendDX9.dll RVA for SpriteParticleRenderer::prepareAdditiveEmitter (verified at 0x10171000).
constexpr uintptr_t kFn_PSM_SpritePrepareAdditive = 0x171000;

FnSpritePrep g_origSpritePrep = nullptr;
void** g_rendBaseGlobalPtr = nullptr;
const uint32_t* g_spriteScalarPtr = nullptr;
FnMat4FullInvertF g_fnSpriteMat4Invert = nullptr;
FnMat4MultF g_fnSpriteMat4Mult = nullptr;
FnRendSafeAcos g_fnRendSafeAcos = nullptr;
FnEmitVecInsert g_fnSpriteEmitInsert = nullptr;
void* g_fnSpritePrepareEmitAddr = nullptr;
void* g_fnSpritePrepareAddAddr = nullptr;

// ---------------------------------------------------------------------------
// Wave C1: Particles.fx Single-Lock SSE2 VB Pack + Direct-D3D Bypass
// ---------------------------------------------------------------------------
// Verified retail RendDX9.dll RVAs (base 0x10000000):
constexpr uintptr_t kCallSite_PSM_DrawAdd1   = 0x1720D3; // inside psmDrawSpriteRenderer (0x10171FD0)
constexpr uintptr_t kCallSite_PSM_DrawSorted = 0x1720EC; // inside psmDrawSpriteRenderer (0x10171FD0)
constexpr uintptr_t kCallSite_PSM_DrawAdd2   = 0x172123; // inside psmDrawSpriteRenderer (0x10171FD0)
constexpr uintptr_t kFn_PSM_DrawSorted       = 0x170070; // __thiscall uint8_t(self, float minDistSq)
constexpr uintptr_t kFn_PSM_DrawAdditive     = 0x170910; // __thiscall uint8_t(self, float minDistSq, uint32_t count, AddRecord* recs)
constexpr uintptr_t kFn_PSM_GetTemplateById  = 0x0D5260; // __thiscall uint8_t*(psm, uint16_t id)
constexpr uintptr_t kFn_DynVB_Lock           = 0x014800; // __thiscall uint8_t*(vb, uint32_t startVert, uint32_t numVerts, uint32_t flags)
constexpr uintptr_t kFn_DynVB_Unlock         = 0x014860; // __thiscall uint8_t(vb)
constexpr uintptr_t kFn_DiceEffect_Begin     = 0x01D930; // __thiscall uint32_t(eff)
constexpr uintptr_t kFn_DiceEffect_End       = 0x01D990; // __thiscall void(eff)
constexpr uintptr_t kFn_DiceEffect_BeginPass = 0x01DD60; // __thiscall void(eff, uint32_t pass)

// StateManager RenderStateBlock mirror offset:
// Applied D3D9 value for render state `rs` lives at `sm + 0x14 + rs * 16` (verified at 0x10027246..0x10027265).
constexpr uintptr_t kStateMgr_RsAppliedBaseOff = 0x14;
constexpr uintptr_t kStateMgr_RsSlotStride     = 16;

constexpr uint32_t kMaxTemplatesPerGroup = 10u;
constexpr uint32_t kFloatsPerTemplate    = 28u; // 7 float4s = 112 bytes
constexpr uint32_t kRegsPerTemplate      = 7u;
constexpr uint32_t kMaxTemplateIds       = 2048u;
constexpr uint32_t kSpriteVertStride     = 64u;
constexpr uint32_t kVertsPerSprite       = 6u;
constexpr uint32_t kBytesPerSprite       = kSpriteVertStride * kVertsPerSprite; // 384 B

struct AddEmitRecord {
    uint8_t* emit;
    uint32_t lastIdx;
    uint32_t count;
};

using FnDrawSorted       = uint8_t (__attribute__((thiscall)) *)(void*, float);
using FnDrawAdditive     = uint8_t (__attribute__((thiscall)) *)(void*, float, uint32_t, AddEmitRecord*);
using FnPsmGetTemplate   = uint8_t* (__attribute__((thiscall)) *)(void*, uint16_t);
using FnDynVbLock        = uint8_t* (__attribute__((thiscall)) *)(void*, uint32_t, uint32_t, uint32_t);
using FnDynVbUnlock      = uint8_t (__attribute__((thiscall)) *)(void*);
using FnEffectSetTech    = uint8_t (__attribute__((thiscall)) *)(void*, const VC71String*);
using FnEffectBegin      = uint32_t (__attribute__((thiscall)) *)(void*);
using FnEffectBeginPass  = void (__attribute__((thiscall)) *)(void*, uint32_t);
using FnEffectEnd        = void (__attribute__((thiscall)) *)(void*);
using FnStateMgrPreDraw  = void (__attribute__((thiscall)) *)(void*);
using FnStateMgrSetRS    = HRESULT (__stdcall *)(void*, uint32_t, uint32_t);
using FnEffParamSetVal   = void (__attribute__((thiscall)) *)(void*, const void*, uint32_t);
using FnVc71StrCtorCStr  = void (__attribute__((thiscall)) *)(VC71String*, const char*);
using FnVc71StrDtor      = void (__attribute__((thiscall)) *)(VC71String*);

FnDrawSorted      g_origDrawSorted      = nullptr;
FnDrawAdditive    g_origDrawAdditive    = nullptr;
FnPsmGetTemplate  g_fnPsmGetTemplate    = nullptr;
FnDynVbLock       g_fnDynVbLock         = nullptr;
FnDynVbUnlock     g_fnDynVbUnlock       = nullptr;
FnEffectSetTech   g_fnEffSetTechnique   = nullptr;
FnEffectBegin     g_fnEffBegin          = nullptr;
FnEffectBeginPass g_fnEffBeginPass      = nullptr;
FnEffectEnd       g_fnEffEnd            = nullptr;
FnStateMgrPreDraw g_fnStateMgrPreDraw   = nullptr;
void**            g_stateMgrGlobalPtr   = nullptr;
FnVc71StrCtorCStr* g_iatStrCtorCStr     = nullptr;
FnVc71StrDtor*     g_iatStrDtor         = nullptr;

// Generation-stamped O(1)-reset template slot & per-call template pointer tables.
uint16_t g_tmplSlotGen[kMaxTemplateIds] = {};
uint8_t  g_tmplSlotVal[kMaxTemplateIds] = {};
uint16_t g_curSlotGen = 1u;

uint16_t g_tmplPtrGen[kMaxTemplateIds] = {};
const float* g_tmplPtrVal[kMaxTemplateIds] = {};
uint16_t g_curPtrGen = 1u;

struct ParticleTemplateGroup {
    uint32_t tmplCount;
    float regs[kMaxTemplatesPerGroup * kFloatsPerTemplate];
};

struct ParticleDrawBatch {
    uint32_t startParticle; // index into g_packedParticles
    uint32_t count;         // particle count in this batch
    uint32_t groupIdx;      // index into g_templateGroups
    void*    tex;           // EngineTexture*
    uint16_t blend;         // *(uint16_t*)(p + 0x90) (sorted only)
    uint16_t pad;
};

struct PackedParticleRef {
    const uint8_t* ptr;
    uint8_t slot;
};

std::vector<ParticleTemplateGroup> g_templateGroups;
std::vector<ParticleDrawBatch>     g_drawBatches;
std::vector<PackedParticleRef>     g_packedParticles;

// Cached CTAB register plan keyed by (device, d3dxEffect, vs, ps, qualityMode, isAdditive).
struct ParticleShaderPlan {
    IDirect3DDevice9*       dev = nullptr;
    void*                   d3dxEffect = nullptr;
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9*  ps = nullptr;
    uint16_t                templateReg = 0;
    uint8_t                 diffuseStage = 0;
    bool                    valid = false;
};

// Indexed by (isAdditive ? 4 : 0) + (qualityMode & 3)
ParticleShaderPlan g_shaderPlans[8]{};

// Wave C1 telemetry
uint64_t g_statDrawCalls   = 0;
uint64_t g_statBatches     = 0;
uint64_t g_statLocksSaved  = 0;
uint64_t g_statDirectDraws = 0;
uint64_t g_statFallbacks   = 0;

inline void resetSlotGen() noexcept {
    if (++g_curSlotGen == 0u) {
        std::memset(g_tmplSlotGen, 0, sizeof(g_tmplSlotGen));
        g_curSlotGen = 1u;
    }
}

inline void resetPtrGen() noexcept {
    if (++g_curPtrGen == 0u) {
        std::memset(g_tmplPtrGen, 0, sizeof(g_tmplPtrGen));
        g_curPtrGen = 1u;
    }
}

inline bool ieqAscii(const char* a, size_t aLen, const char* b, size_t bLen) noexcept {
    if (aLen != bLen) return false;
    for (size_t i = 0; i < aLen; ++i) {
        unsigned char ca = static_cast<unsigned char>(a[i]);
        unsigned char cb = static_cast<unsigned char>(b[i]);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return true;
}

bool parseParticleVsCtab(IDirect3DVertexShader9* vs, uint16_t& outTemplateReg) {
    UINT sz = 0;
    if (!vs || FAILED(vs->GetFunction(nullptr, &sz)) || sz < 16u || sz > 256u * 1024u) {
        return false;
    }
    std::vector<DWORD> buf((sz + 3u) / 4u);
    if (FAILED(vs->GetFunction(buf.data(), &sz))) return false;

    const DWORD* bc = buf.data();
    const size_t n = buf.size();
    bool hasPreshader = false;
    bool foundTemplate = false;
    uint16_t tmplReg = 0;
    uint16_t tmplCnt = 0;
    uint16_t regUse[256] = {};

    size_t i = 1;
    for (size_t guard = 0; guard < 16384u && i < n; ++guard) {
        const DWORD tok = bc[i];
        if (tok == 0x0000FFFFu) break;
        const DWORD op = tok & 0xFFFFu;
        if (op != 0xFFFEu) break;
        const DWORD commentDwords = (tok >> 16) & 0x7FFFu;
        if (commentDwords > n || i + 1u > n - commentDwords) break;
        if (commentDwords >= 1u && bc[i + 1u] == 0x53455250u) { // 'PRES'
            hasPreshader = true;
        } else if (commentDwords >= 8u && bc[i + 1u] == 0x42415443u) { // 'CTAB'
            const auto* ctab = reinterpret_cast<const uint8_t*>(&bc[i + 2u]);
            const size_t ctabLen = static_cast<size_t>(commentDwords - 1u) * 4u;
            if (ctabLen >= 28u) {
                uint32_t numConsts = 0, constInfoOff = 0;
                std::memcpy(&numConsts, ctab + 12, 4);
                std::memcpy(&constInfoOff, ctab + 16, 4);
                if (numConsts <= 512u && constInfoOff < ctabLen &&
                    constInfoOff + static_cast<size_t>(numConsts) * 20u <= ctabLen) {
                    for (uint32_t ci = 0; ci < numConsts; ++ci) {
                        const uint8_t* entry = ctab + constInfoOff + ci * 20u;
                        uint32_t nameOff = 0;
                        uint16_t regSet = 0, regIdx = 0, regCnt = 0;
                        std::memcpy(&nameOff, entry + 0, 4);
                        std::memcpy(&regSet, entry + 4, 2);
                        std::memcpy(&regIdx, entry + 6, 2);
                        std::memcpy(&regCnt, entry + 8, 2);
                        if (regSet == 2u) {
                            for (uint16_t r = 0; r < regCnt; ++r) {
                                const uint32_t idx = static_cast<uint32_t>(regIdx) + r;
                                if (idx < 256u) ++regUse[idx];
                            }
                        }
                        if (nameOff >= ctabLen) continue;
                        const char* namePtr = reinterpret_cast<const char*>(ctab + nameOff);
                        const size_t maxLen = ctabLen - nameOff;
                        size_t len = 0;
                        while (len < maxLen && namePtr[len] != '\0') ++len;
                        if (len == 0u || len == maxLen) continue;
                        if (regSet == 2u && ieqAscii(namePtr, len, "template", 8u)) {
                            foundTemplate = true;
                            tmplReg = regIdx;
                            tmplCnt = regCnt;
                        }
                    }
                }
            }
        }
        i += 1u + commentDwords;
    }

    if (hasPreshader || !foundTemplate || tmplCnt != kMaxTemplatesPerGroup * kRegsPerTemplate) {
        return false;
    }
    if (static_cast<uint32_t>(tmplReg) + tmplCnt > 256u) return false;
    for (uint16_t r = 0; r < tmplCnt; ++r) {
        if (regUse[tmplReg + r] != 1u) return false;
    }
    outTemplateReg = tmplReg;
    return true;
}

bool parseParticlePsCtab(IDirect3DPixelShader9* ps, uint8_t& outDiffuseStage) {
    UINT sz = 0;
    if (!ps || FAILED(ps->GetFunction(nullptr, &sz)) || sz < 16u || sz > 256u * 1024u) {
        return false;
    }
    std::vector<DWORD> buf((sz + 3u) / 4u);
    if (FAILED(ps->GetFunction(buf.data(), &sz))) return false;

    const DWORD* bc = buf.data();
    const size_t n = buf.size();
    bool hasPreshader = false;
    bool foundSampler = false;
    uint16_t samplerIdx = 0;

    size_t i = 1;
    for (size_t guard = 0; guard < 16384u && i < n; ++guard) {
        const DWORD tok = bc[i];
        if (tok == 0x0000FFFFu) break;
        const DWORD op = tok & 0xFFFFu;
        if (op != 0xFFFEu) break;
        const DWORD commentDwords = (tok >> 16) & 0x7FFFu;
        if (commentDwords > n || i + 1u > n - commentDwords) break;
        if (commentDwords >= 1u && bc[i + 1u] == 0x53455250u) { // 'PRES'
            hasPreshader = true;
        } else if (commentDwords >= 8u && bc[i + 1u] == 0x42415443u) { // 'CTAB'
            const auto* ctab = reinterpret_cast<const uint8_t*>(&bc[i + 2u]);
            const size_t ctabLen = static_cast<size_t>(commentDwords - 1u) * 4u;
            if (ctabLen >= 28u) {
                uint32_t numConsts = 0, constInfoOff = 0;
                std::memcpy(&numConsts, ctab + 12, 4);
                std::memcpy(&constInfoOff, ctab + 16, 4);
                if (numConsts <= 512u && constInfoOff < ctabLen &&
                    constInfoOff + static_cast<size_t>(numConsts) * 20u <= ctabLen) {
                    for (uint32_t ci = 0; ci < numConsts; ++ci) {
                        const uint8_t* entry = ctab + constInfoOff + ci * 20u;
                        uint32_t nameOff = 0;
                        uint16_t regSet = 0, regIdx = 0;
                        std::memcpy(&nameOff, entry + 0, 4);
                        std::memcpy(&regSet, entry + 4, 2);
                        std::memcpy(&regIdx, entry + 6, 2);
                        if (regSet != 3u || nameOff >= ctabLen) continue; // 3 = SAMPLER
                        const char* namePtr = reinterpret_cast<const char*>(ctab + nameOff);
                        const size_t maxLen = ctabLen - nameOff;
                        size_t len = 0;
                        while (len < maxLen && namePtr[len] != '\0') ++len;
                        if (len == 0u || len == maxLen) continue;
                        if (ieqAscii(namePtr, len, "samplediffusemap", 16u)) {
                            foundSampler = true;
                            samplerIdx = regIdx;
                        }
                    }
                }
            }
        }
        i += 1u + commentDwords;
    }

    if (hasPreshader || !foundSampler || samplerIdx >= 16u) return false;
    outDiffuseStage = static_cast<uint8_t>(samplerIdx);
    return true;
}

const ParticleShaderPlan& resolveParticleShaderPlan(IDirect3DDevice9* dev,
                                                    void* d3dxEffect,
                                                    uint8_t* smBase,
                                                    uint32_t qualityMode,
                                                    bool isAdditive) {
    using namespace proffsets::renddx9;
    ParticleShaderPlan& plan = g_shaderPlans[(isAdditive ? 4u : 0u) + (qualityMode & 3u)];
    auto* curVs = *reinterpret_cast<IDirect3DVertexShader9**>(smBase + kStateMgr_CurVsOff);
    auto* curPs = *reinterpret_cast<IDirect3DPixelShader9**>(smBase + kStateMgr_CurPsOff);

    if (curVs && curPs &&
        plan.dev == dev && plan.d3dxEffect == d3dxEffect &&
        plan.vs == curVs && plan.ps == curPs) {
        return plan;
    }

    plan.dev = nullptr;
    plan.d3dxEffect = nullptr;
    plan.vs = nullptr;
    plan.ps = nullptr;
    plan.valid = false;
    plan.templateReg = 0;
    plan.diffuseStage = 0;

    IDirect3DVertexShader9* vs = curVs;
    IDirect3DPixelShader9* ps = curPs;
    bool relVs = false, relPs = false;
    if (!vs && SUCCEEDED(dev->GetVertexShader(&vs)) && vs) relVs = true;
    if (!ps && SUCCEEDED(dev->GetPixelShader(&ps)) && ps) relPs = true;

    uint16_t tmplReg = 0;
    uint8_t diffStage = 0;
    if (vs && ps && parseParticleVsCtab(vs, tmplReg) && parseParticlePsCtab(ps, diffStage)) {
        plan.templateReg = tmplReg;
        plan.diffuseStage = diffStage;
        plan.valid = true;
        if (curVs && curPs) {
            plan.dev = dev;
            plan.d3dxEffect = d3dxEffect;
            plan.vs = curVs;
            plan.ps = curPs;
        }
    }

    if (relVs) vs->Release();
    if (relPs) ps->Release();
    return plan;
}

// Writes 6 consecutive 64-byte vertices (384 bytes) for one sprite quad using SSE2.
// Bit-for-bit identical to retail 0x1017045A..0x10170760 and 0x10170C4B..0x10170F50.
inline void writeSpriteQuadSSE2(uint8_t* dst, const uint8_t* p, uint8_t slot) noexcept {
    const float f08     = *reinterpret_cast<const float*>(p + 0x08);
    const float highInt = *reinterpret_cast<const float*>(p + 0x0C);
    const float lowInt  = (highInt < f08) ? highInt : f08;
    const float randInt = *reinterpret_cast<const float*>(p + 0x10);
    const float offX    = *reinterpret_cast<const float*>(p + 0x34);
    const float offY    = *reinterpret_cast<const float*>(p + 0x38);
    const float dxNeg   = -1.0f - offX;
    const float dxPos   =  1.0f - offX;
    const float dyPos   =  1.0f - offY;
    const float dyNeg   = -1.0f - offY;

    const __m128 q0 = _mm_loadu_ps(reinterpret_cast<const float*>(p + 0x18));
    const __m128 q1 = _mm_set_ps(
        *reinterpret_cast<const float*>(p + 0x30),
        *reinterpret_cast<const float*>(p + 0x2C),
        *reinterpret_cast<const float*>(p + 0x28),
        static_cast<float>(slot));

    const __m128 q2_tl = _mm_set_ps(randInt, highInt, dyPos, dxNeg);
    const __m128 q2_tr = _mm_set_ps(randInt, highInt, dyPos, dxPos);
    const __m128 q2_bl = _mm_set_ps(randInt, lowInt,  dyNeg, dxNeg);
    const __m128 q2_br = _mm_set_ps(randInt, lowInt,  dyNeg, dxPos);

    const int r0 = *reinterpret_cast<const int*>(p + 0x3C);
    const int r1 = *reinterpret_cast<const int*>(p + 0x40);
    const int r2 = *reinterpret_cast<const int*>(p + 0x44);

    const __m128 q3_tl = _mm_castsi128_ps(_mm_set_epi32(static_cast<int>(0x7FFF8000u), r2, r1, r0));
    const __m128 q3_tr = _mm_castsi128_ps(_mm_set_epi32(static_cast<int>(0x7FFF7FFFu), r2, r1, r0));
    const __m128 q3_bl = _mm_castsi128_ps(_mm_set_epi32(static_cast<int>(0x80008000u), r2, r1, r0));
    const __m128 q3_br = _mm_castsi128_ps(_mm_set_epi32(static_cast<int>(0x80007FFFu), r2, r1, r0));

    auto* out = reinterpret_cast<float*>(dst);
    // v0: Top-Left
    _mm_storeu_ps(out +  0, q0);
    _mm_storeu_ps(out +  4, q1);
    _mm_storeu_ps(out +  8, q2_tl);
    _mm_storeu_ps(out + 12, q3_tl);
    // v1: Top-Right
    _mm_storeu_ps(out + 16, q0);
    _mm_storeu_ps(out + 20, q1);
    _mm_storeu_ps(out + 24, q2_tr);
    _mm_storeu_ps(out + 28, q3_tr);
    // v2: Bottom-Left
    _mm_storeu_ps(out + 32, q0);
    _mm_storeu_ps(out + 36, q1);
    _mm_storeu_ps(out + 40, q2_bl);
    _mm_storeu_ps(out + 44, q3_bl);
    // v3: Bottom-Left
    _mm_storeu_ps(out + 48, q0);
    _mm_storeu_ps(out + 52, q1);
    _mm_storeu_ps(out + 56, q2_bl);
    _mm_storeu_ps(out + 60, q3_bl);
    // v4: Top-Right
    _mm_storeu_ps(out + 64, q0);
    _mm_storeu_ps(out + 68, q1);
    _mm_storeu_ps(out + 72, q2_tr);
    _mm_storeu_ps(out + 76, q3_tr);
    // v5: Bottom-Right
    _mm_storeu_ps(out + 80, q0);
    _mm_storeu_ps(out + 84, q1);
    _mm_storeu_ps(out + 88, q2_br);
    _mm_storeu_ps(out + 92, q3_br);
}

inline void setEffectTechniqueByName(void* eff, const char* techName) noexcept {
    if (!g_fnEffSetTechnique || !g_iatStrCtorCStr || !g_iatStrDtor) return;
    VC71String s{};
    (*g_iatStrCtorCStr)(&s, techName);
    g_fnEffSetTechnique(eff, &s);
    (*g_iatStrDtor)(&s);
}

inline void setBlendViaStateMgr(void* sm, bool additive, uint32_t qualityMode) noexcept {
    auto setRS = reinterpret_cast<FnStateMgrSetRS>(vtblOf(sm)[proffsets::renddx9::kSlot_StateMgr_SetRenderState]);
    if (!additive && qualityMode != 0u) {
        setRS(sm, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        setRS(sm, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        setRS(sm, D3DRS_FOGENABLE, 1u);
    } else {
        setRS(sm, D3DRS_SRCBLEND, D3DBLEND_ONE);
        setRS(sm, D3DRS_DESTBLEND, D3DBLEND_ONE);
        setRS(sm, D3DRS_FOGENABLE, 0u);
    }
}

inline void recordRendererPrimStats(uint8_t* rendBase, uint32_t primCount) noexcept {
    // Matches RendererBase::drawPrimitive (+0x108 -> 0x1000D510)
    uint8_t* stats = rendBase + 0x108;
    if (stats[0x284] != 0u) {
        *reinterpret_cast<uint32_t*>(stats + 0x1CC) += 1u;
        *reinterpret_cast<uint32_t*>(stats + 0x1D0) += primCount;
        *reinterpret_cast<uint32_t*>(stats + 0x1C0) += primCount;
    }
}

// Common single-lock SSE2 VB pack + Direct-D3D batch execution for both sorted and additive passes.
bool executeParticleBatches(uint8_t* self,
                            uint8_t* psm,
                            uint8_t* rendBase,
                            uint8_t* smBase,
                            IDirect3DDevice9* dev,
                            void* eff,
                            void* d3dxEff,
                            void* vbObj,
                            uint32_t vbMaxVerts,
                            uint32_t qualityMode,
                            bool isAdditive,
                            bool enableBlendSwitch) {
    using namespace proffsets::renddx9;

    const size_t nBatches = g_drawBatches.size();
    if (nBatches == 0u || g_packedParticles.empty()) return false;

    const uint32_t maxChunkParticles = (vbMaxVerts - 1u) / kVertsPerSprite;
    if (maxChunkParticles == 0u) return false;

    // 1. Exact retail pre-BeginPass state setup for Batch 0.
    const ParticleDrawBatch& b0 = g_drawBatches[0];
    const ParticleTemplateGroup& g0 = g_templateGroups[b0.groupIdx];

    void* paramTex0 = *reinterpret_cast<void**>(self + 0x1DEC);
    void* paramTmpl = *reinterpret_cast<void**>(self + 0x1DE8);
    float* selfTmplBuf = *reinterpret_cast<float**>(self + 0x1DC8);
    if (!paramTex0 || !paramTmpl || !selfTmplBuf) return false;

    auto setTexParam  = reinterpret_cast<FnEffParamSetVal>(vtblOf(paramTex0)[0x18 / 4]);
    auto setTmplParam = reinterpret_cast<FnEffParamSetVal>(vtblOf(paramTmpl)[0x18 / 4]);

    if (isAdditive) {
        setTexParam(paramTex0, b0.tex, 0u);
        setBlendViaStateMgr(smBase, true, qualityMode);
        std::memcpy(selfTmplBuf, g0.regs, g0.tmplCount * kFloatsPerTemplate * sizeof(float));
        *reinterpret_cast<uint32_t*>(self + 0x1DC4) = g0.tmplCount;
        setTmplParam(paramTmpl, selfTmplBuf, g0.tmplCount);
        setEffectTechniqueByName(eff, (qualityMode == 1u) ? "AdditiveLow" : "AdditiveHigh");
    } else {
        setBlendViaStateMgr(smBase, b0.blend != 0u, qualityMode);
        setTexParam(paramTex0, b0.tex, 0u);
        std::memcpy(selfTmplBuf, g0.regs, g0.tmplCount * kFloatsPerTemplate * sizeof(float));
        *reinterpret_cast<uint32_t*>(self + 0x1DC4) = g0.tmplCount;
        setTmplParam(paramTmpl, selfTmplBuf, 0u);
        const char* techName = "ParticleHigh";
        if (qualityMode == 1u) techName = "ParticleLow";
        else if (qualityMode == 2u) techName = "ParticleMedium";
        setEffectTechniqueByName(eff, techName);
    }

    g_fnEffBegin(eff);
    g_fnEffBeginPass(eff, 0u);

    uint32_t& vbCurVert = *reinterpret_cast<uint32_t*>(self + 0x5E14);
    uint32_t* psmDrawStat = reinterpret_cast<uint32_t*>(psm + (isAdditive ? 0x8C4Cu : 0x8C44u));

    bool firstDrawDone = false;
    bool directTexTouched = false;
    bool directRsTouched = false;
    const ParticleShaderPlan* plan = nullptr;

    uint32_t curGroupIdx = b0.groupIdx;
    void*    curTex      = b0.tex;
    uint16_t curBlend    = b0.blend;
    uint32_t locksUsed   = 0u;

    // 2. Process batches in VB-capacity chunks (1 lock per chunk — typically 1 lock for the entire pass!).
    size_t bi = 0;
    while (bi < nBatches) {
        size_t chunkEnd = bi;
        uint32_t chunkParticles = 0u;
        while (chunkEnd < nBatches) {
            const uint32_t bc = g_drawBatches[chunkEnd].count;
            if (chunkParticles > 0u && chunkParticles + bc > maxChunkParticles) break;
            chunkParticles += bc;
            ++chunkEnd;
        }

        const uint32_t chunkVerts = chunkParticles * kVertsPerSprite;
        uint32_t lockFlags = 0x1800u; // D3DLOCK_NOOVERWRITE | D3DLOCK_NOSYSLOCK
        if (vbCurVert + chunkVerts >= vbMaxVerts) {
            vbCurVert = 0u;
            lockFlags = 0x2800u; // D3DLOCK_DISCARD | D3DLOCK_NOSYSLOCK
        } else if (vbCurVert == 0u) {
            lockFlags = 0x2800u;
        }

        uint8_t* vbPtr = g_fnDynVbLock(vbObj, vbCurVert, chunkVerts, lockFlags);
        if (!vbPtr) {
            if (directTexTouched && plan && plan->valid) {
                auto* smTex = *reinterpret_cast<IDirect3DBaseTexture9**>(
                    smBase + kStateMgr_TexSlotsBaseOff + kStateMgr_TexSlotPtrOff +
                    static_cast<uintptr_t>(plan->diffuseStage) * kStateMgr_TexSlotStride);
                dev->SetTexture(plan->diffuseStage, smTex);
            }
            if (directRsTouched) {
                dev->SetRenderState(D3DRS_SRCBLEND,  *reinterpret_cast<const DWORD*>(smBase + kStateMgr_RsAppliedBaseOff + D3DRS_SRCBLEND  * kStateMgr_RsSlotStride));
                dev->SetRenderState(D3DRS_DESTBLEND, *reinterpret_cast<const DWORD*>(smBase + kStateMgr_RsAppliedBaseOff + D3DRS_DESTBLEND * kStateMgr_RsSlotStride));
                dev->SetRenderState(D3DRS_FOGENABLE, *reinterpret_cast<const DWORD*>(smBase + kStateMgr_RsAppliedBaseOff + D3DRS_FOGENABLE * kStateMgr_RsSlotStride));
            }
            g_fnEffEnd(eff);
            return false;
        }
        ++locksUsed;

        // Fill all vertices for all batches in this chunk sequentially with SSE2!
        uint8_t* dst = vbPtr;
        for (size_t k = bi; k < chunkEnd; ++k) {
            const ParticleDrawBatch& b = g_drawBatches[k];
            const PackedParticleRef* pref = g_packedParticles.data() + b.startParticle;
            const uint32_t cnt = b.count;
            for (uint32_t j = 0; j < cnt; ++j) {
                if (j + 4u < cnt) {
                    __builtin_prefetch(pref[j + 4u].ptr, 0, 1);
                }
                writeSpriteQuadSSE2(dst, pref[j].ptr, pref[j].slot);
                dst += kBytesPerSprite;
            }
        }
        g_fnDynVbUnlock(vbObj);

        // Issue DrawPrimitive for each batch in this chunk!
        uint32_t drawStartVert = vbCurVert;
        for (size_t k = bi; k < chunkEnd; ++k) {
            const ParticleDrawBatch& b = g_drawBatches[k];
            const uint32_t primCount = b.count * 2u;
            const uint32_t vertCount = b.count * kVertsPerSprite;

            if (!firstDrawDone) {
                firstDrawDone = true;
                g_fnStateMgrPreDraw(smBase);
                plan = &resolveParticleShaderPlan(dev, d3dxEff, smBase, qualityMode, isAdditive);
                dev->DrawPrimitive(D3DPT_TRIANGLELIST, drawStartVert, primCount);
                recordRendererPrimStats(rendBase, primCount);
            } else if (plan && plan->valid) {
                if (b.groupIdx != curGroupIdx) {
                    const ParticleTemplateGroup& g = g_templateGroups[b.groupIdx];
                    dev->SetVertexShaderConstantF(plan->templateReg, g.regs, g.tmplCount * kRegsPerTemplate);
                    // Mirror into StateManager::vsConst (+0x1EA8) so other direct-D3D passes stay coherent.
                    constexpr uintptr_t kStateMgr_VsConstOff = 0x1EA8;
                    if (plan->templateReg + g.tmplCount * kRegsPerTemplate <= 256u) {
                        std::memcpy(smBase + kStateMgr_VsConstOff + static_cast<size_t>(plan->templateReg) * 16u,
                                    g.regs, static_cast<size_t>(g.tmplCount) * kFloatsPerTemplate * sizeof(float));
                    }
                    curGroupIdx = b.groupIdx;
                }
                if (b.tex != curTex) {
                    auto* d3dTex = b.tex
                        ? *reinterpret_cast<IDirect3DBaseTexture9**>(
                              static_cast<uint8_t*>(b.tex) + kEngineTex_BaseTexOff)
                        : nullptr;
                    dev->SetTexture(plan->diffuseStage, d3dTex);
                    directTexTouched = true;
                    curTex = b.tex;
                }
                if (!isAdditive && enableBlendSwitch && b.blend != curBlend) {
                    const bool wantAdd = (b.blend != 0u);
                    dev->SetRenderState(D3DRS_SRCBLEND,  wantAdd ? D3DBLEND_ONE : D3DBLEND_SRCALPHA);
                    dev->SetRenderState(D3DRS_DESTBLEND, wantAdd ? D3DBLEND_ONE : D3DBLEND_INVSRCALPHA);
                    dev->SetRenderState(D3DRS_FOGENABLE, wantAdd ? 0u : 1u);
                    directRsTouched = true;
                    curBlend = b.blend;
                }
                dev->DrawPrimitive(D3DPT_TRIANGLELIST, drawStartVert, primCount);
                recordRendererPrimStats(rendBase, primCount);
                ++g_statDirectDraws;
            } else {
                // Safe per-batch fallback if CTAB plan was unavailable.
                if (b.groupIdx != curGroupIdx) {
                    const ParticleTemplateGroup& g = g_templateGroups[b.groupIdx];
                    std::memcpy(selfTmplBuf, g.regs, g.tmplCount * kFloatsPerTemplate * sizeof(float));
                    *reinterpret_cast<uint32_t*>(self + 0x1DC4) = g.tmplCount;
                    setTmplParam(paramTmpl, selfTmplBuf, isAdditive ? g.tmplCount : 0u);
                    curGroupIdx = b.groupIdx;
                }
                if (b.tex != curTex) {
                    setTexParam(paramTex0, b.tex, 0u);
                    curTex = b.tex;
                }
                if (!isAdditive && enableBlendSwitch && b.blend != curBlend) {
                    setBlendViaStateMgr(smBase, b.blend != 0u, qualityMode);
                    curBlend = b.blend;
                }
                g_fnStateMgrPreDraw(smBase);
                dev->DrawPrimitive(D3DPT_TRIANGLELIST, drawStartVert, primCount);
                recordRendererPrimStats(rendBase, primCount);
            }

            *psmDrawStat += 1u;
            drawStartVert += vertCount;
        }

        vbCurVert = drawStartVert;
        bi = chunkEnd;
    }

    // 3. Restore any directly-mutated D3D9 states back to StateManager's exact mirror before Effect::end!
    if (directTexTouched && plan && plan->valid) {
        auto* smTex = *reinterpret_cast<IDirect3DBaseTexture9**>(
            smBase + kStateMgr_TexSlotsBaseOff + kStateMgr_TexSlotPtrOff +
            static_cast<uintptr_t>(plan->diffuseStage) * kStateMgr_TexSlotStride);
        dev->SetTexture(plan->diffuseStage, smTex);
    }
    if (directRsTouched) {
        dev->SetRenderState(D3DRS_SRCBLEND,  *reinterpret_cast<const DWORD*>(smBase + kStateMgr_RsAppliedBaseOff + D3DRS_SRCBLEND  * kStateMgr_RsSlotStride));
        dev->SetRenderState(D3DRS_DESTBLEND, *reinterpret_cast<const DWORD*>(smBase + kStateMgr_RsAppliedBaseOff + D3DRS_DESTBLEND * kStateMgr_RsSlotStride));
        dev->SetRenderState(D3DRS_FOGENABLE, *reinterpret_cast<const DWORD*>(smBase + kStateMgr_RsAppliedBaseOff + D3DRS_FOGENABLE * kStateMgr_RsSlotStride));
    }

    g_fnEffEnd(eff);

    ++g_statDrawCalls;
    g_statBatches += nBatches;
    if (nBatches > locksUsed) {
        g_statLocksSaved += (nBatches - locksUsed);
    }
    return true;
}

PR_HOOK_ALIGN uint8_t __attribute__((thiscall)) hookDrawSortedParticles(void* rawSelf, float minDistSq) {
    auto* self = static_cast<uint8_t*>(rawSelf);
    const uint32_t totalCount = *reinterpret_cast<const uint32_t*>(self + 0x1C38);
    if (totalCount == 0u) return 0u;

    auto* psm      = g_psmGlobalPtr ? static_cast<uint8_t*>(*g_psmGlobalPtr) : nullptr;
    auto* rendBase = g_rendBaseGlobalPtr ? static_cast<uint8_t*>(*g_rendBaseGlobalPtr) : nullptr;
    auto* smBase   = g_stateMgrGlobalPtr ? static_cast<uint8_t*>(*g_stateMgrGlobalPtr) : nullptr;
    void* eff      = *reinterpret_cast<void**>(self + 0x1DD0);
    void* vbObj    = *reinterpret_cast<void**>(self + 0x1DCC);
    const uint32_t vbMaxVerts = *reinterpret_cast<const uint32_t*>(self + 0x1DB8);

    if (!psm || !rendBase || !smBase || !eff || !vbObj || vbMaxVerts < kVertsPerSprite + 1u ||
        !g_fnPsmGetTemplate || !g_fnDynVbLock || !g_fnDynVbUnlock ||
        !g_fnEffBegin || !g_fnEffBeginPass || !g_fnEffEnd || !g_fnStateMgrPreDraw) {
        ++g_statFallbacks;
        return g_origDrawSorted(rawSelf, minDistSq);
    }

    const uint32_t qualityMode = *reinterpret_cast<const uint32_t*>(psm + 0x8CAC);
    auto* d3dxEff = *reinterpret_cast<void**>(static_cast<uint8_t*>(eff) + 0x08);
    auto* dev     = *reinterpret_cast<IDirect3DDevice9**>(rendBase + 0x0C);
    if (qualityMode == 0u || qualityMode > 3u || !d3dxEff || !dev ||
        !*reinterpret_cast<void**>(self + 0x1DEC) ||
        !*reinterpret_cast<void**>(self + 0x1DE8) ||
        !*reinterpret_cast<void**>(self + 0x1DC8)) {
        ++g_statFallbacks;
        return g_origDrawSorted(rawSelf, minDistSq);
    }

    const uint32_t maxChunkParticles = (vbMaxVerts - 1u) / kVertsPerSprite;
    const bool enableBlendSwitch = (psm[0x8BA8] != 0u);
    uint8_t** arr = *reinterpret_cast<uint8_t***>(self + 0x18);
    const uint32_t lastIdx = *reinterpret_cast<const uint32_t*>(self + 0x04);

    // Pre-scan & partition sorted particles in exact back-to-front order (arr[lastIdx .. lastIdx-(totalCount-1)]).
    g_templateGroups.clear();
    g_drawBatches.clear();
    g_packedParticles.clear();
    resetSlotGen();
    resetPtrGen();

    uint32_t drawnCount = 0u;
    g_templateGroups.emplace_back();
    g_templateGroups.back().tmplCount = 0u;
    uint32_t curGroupIdx = 0u;

    for (uint32_t i = 0u; i < totalCount; ++i) {
        const uint8_t* p = arr[lastIdx - i];
        if (*reinterpret_cast<const float*>(p + 0x14) < minDistSq) {
            break;
        }
        const uint16_t tid = *reinterpret_cast<const uint16_t*>(p + 0x04);
        if (tid >= kMaxTemplateIds) {
            ++g_statFallbacks;
            return g_origDrawSorted(rawSelf, minDistSq);
        }

        uint8_t slot = 0u;
        if (g_tmplSlotGen[tid] == g_curSlotGen) {
            slot = g_tmplSlotVal[tid];
        } else {
            ParticleTemplateGroup* grp = &g_templateGroups[curGroupIdx];
            if (grp->tmplCount >= kMaxTemplatesPerGroup) {
                resetSlotGen();
                g_templateGroups.emplace_back();
                curGroupIdx = static_cast<uint32_t>(g_templateGroups.size() - 1u);
                grp = &g_templateGroups[curGroupIdx];
                grp->tmplCount = 0u;
            }
            const float* srcTmpl = nullptr;
            if (g_tmplPtrGen[tid] == g_curPtrGen) {
                srcTmpl = g_tmplPtrVal[tid];
            } else {
                uint8_t* tmplObj = g_fnPsmGetTemplate(psm, tid);
                if (!tmplObj) {
                    ++g_statFallbacks;
                    return g_origDrawSorted(rawSelf, minDistSq);
                }
                srcTmpl = reinterpret_cast<const float*>(tmplObj + 0x13C);
                g_tmplPtrGen[tid] = g_curPtrGen;
                g_tmplPtrVal[tid] = srcTmpl;
            }
            slot = static_cast<uint8_t>(grp->tmplCount);
            std::memcpy(grp->regs + static_cast<size_t>(slot) * kFloatsPerTemplate,
                        srcTmpl, kFloatsPerTemplate * sizeof(float));
            grp->tmplCount = static_cast<uint32_t>(slot) + 1u;
            g_tmplSlotGen[tid] = g_curSlotGen;
            g_tmplSlotVal[tid] = slot;
        }

        void* tex = *reinterpret_cast<void* const*>(p + 0x5C);
        const uint16_t blend = *reinterpret_cast<const uint16_t*>(p + 0x90);

        if (g_drawBatches.empty() ||
            g_drawBatches.back().groupIdx != curGroupIdx ||
            g_drawBatches.back().tex != tex ||
            (enableBlendSwitch && g_drawBatches.back().blend != blend) ||
            g_drawBatches.back().count >= maxChunkParticles) {
            g_drawBatches.push_back(ParticleDrawBatch{drawnCount, 0u, curGroupIdx, tex, blend, 0u});
        }

        g_packedParticles.push_back(PackedParticleRef{p, slot});
        g_drawBatches.back().count += 1u;
        ++drawnCount;
    }

    if (drawnCount == 0u) {
        // Matches retail: even if 0 particles passed minDistSq, retail still clears m_sortedCount if > 0.
        *reinterpret_cast<uint32_t*>(self + 0x1C38) = 0u;
        return 1u;
    }

    if (!executeParticleBatches(self, psm, rendBase, smBase, dev, eff, d3dxEff, vbObj,
                                vbMaxVerts, qualityMode, false, enableBlendSwitch)) {
        return 0u;
    }

    *reinterpret_cast<uint32_t*>(self + 0x1C2C) += drawnCount;
    *reinterpret_cast<uint32_t*>(self + 0x04)    = lastIdx - drawnCount;
    *reinterpret_cast<uint32_t*>(self + 0x1C38)  = 0u; // retail zeroes any remainder at 0x10170850
    return 1u;
}

PR_HOOK_ALIGN uint8_t __attribute__((thiscall)) hookDrawAdditiveParticles(
    void* rawSelf, float minDistSq, uint32_t emitCount, AddEmitRecord* records) {
    if (emitCount == 0u || !records) return 0u;

    auto* self     = static_cast<uint8_t*>(rawSelf);
    auto* psm      = g_psmGlobalPtr ? static_cast<uint8_t*>(*g_psmGlobalPtr) : nullptr;
    auto* rendBase = g_rendBaseGlobalPtr ? static_cast<uint8_t*>(*g_rendBaseGlobalPtr) : nullptr;
    auto* smBase   = g_stateMgrGlobalPtr ? static_cast<uint8_t*>(*g_stateMgrGlobalPtr) : nullptr;
    void* eff      = *reinterpret_cast<void**>(self + 0x1DD0);
    void* vbObj    = *reinterpret_cast<void**>(self + 0x1DCC);
    const uint32_t vbMaxVerts = *reinterpret_cast<const uint32_t*>(self + 0x1DB8);

    if (!psm || !rendBase || !smBase || !eff || !vbObj || vbMaxVerts < kVertsPerSprite + 1u ||
        !g_fnDynVbLock || !g_fnDynVbUnlock ||
        !g_fnEffBegin || !g_fnEffBeginPass || !g_fnEffEnd || !g_fnStateMgrPreDraw) {
        ++g_statFallbacks;
        return g_origDrawAdditive(rawSelf, minDistSq, emitCount, records);
    }

    const uint32_t qualityMode = *reinterpret_cast<const uint32_t*>(psm + 0x8CAC);
    auto* d3dxEff = *reinterpret_cast<void**>(static_cast<uint8_t*>(eff) + 0x08);
    auto* dev     = *reinterpret_cast<IDirect3DDevice9**>(rendBase + 0x0C);
    if (qualityMode == 0u || qualityMode > 3u || !d3dxEff || !dev ||
        !*reinterpret_cast<void**>(self + 0x1DEC) ||
        !*reinterpret_cast<void**>(self + 0x1DE8) ||
        !*reinterpret_cast<void**>(self + 0x1DC8)) {
        ++g_statFallbacks;
        return g_origDrawAdditive(rawSelf, minDistSq, emitCount, records);
    }

    uint32_t minDistSqBits = 0u;
    std::memcpy(&minDistSqBits, &minDistSq, 4);

    const uint32_t maxChunkParticles = (vbMaxVerts - 1u) / kVertsPerSprite;
    uint8_t** addArr = *reinterpret_cast<uint8_t***>(self + 0x1C);

    // Pre-scan & partition additive emitter records in exact retail order.
    g_templateGroups.clear();
    g_drawBatches.clear();
    g_packedParticles.clear();
    resetSlotGen();

    uint32_t totalDrawn = 0u;
    g_templateGroups.emplace_back();
    g_templateGroups.back().tmplCount = 0u;
    uint32_t curGroupIdx = 0u;

    // Track per-record drawn counts so we only mutate records after validating all templates.
    uint32_t recDrawn[256];
    if (emitCount > 256u) {
        ++g_statFallbacks;
        return g_origDrawAdditive(rawSelf, minDistSq, emitCount, records);
    }

    for (uint32_t ei = 0u; ei < emitCount; ++ei) {
        const AddEmitRecord& rec = records[ei];
        recDrawn[ei] = 0u;
        if (rec.count == 0u) continue;

        const uint8_t* tmpl = *reinterpret_cast<uint8_t* const*>(rec.emit + 0x2C);
        if (!tmpl) {
            ++g_statFallbacks;
            return g_origDrawAdditive(rawSelf, minDistSq, emitCount, records);
        }
        const uint16_t tid = *reinterpret_cast<const uint16_t*>(tmpl + 0x04);
        if (tid >= kMaxTemplateIds) {
            ++g_statFallbacks;
            return g_origDrawAdditive(rawSelf, minDistSq, emitCount, records);
        }

        void* texObj = *reinterpret_cast<void* const*>(tmpl + 0x260);
        void* tex = texObj
            ? *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(texObj) + 0x10)
            : *reinterpret_cast<void* const*>(tmpl + 0x25C);

        uint8_t slot = 0u;
        if (g_tmplSlotGen[tid] == g_curSlotGen) {
            slot = g_tmplSlotVal[tid];
        } else {
            ParticleTemplateGroup* grp = &g_templateGroups[curGroupIdx];
            if (grp->tmplCount >= kMaxTemplatesPerGroup) {
                resetSlotGen();
                g_templateGroups.emplace_back();
                curGroupIdx = static_cast<uint32_t>(g_templateGroups.size() - 1u);
                grp = &g_templateGroups[curGroupIdx];
                grp->tmplCount = 0u;
            }
            slot = static_cast<uint8_t>(grp->tmplCount);
            std::memcpy(grp->regs + static_cast<size_t>(slot) * kFloatsPerTemplate,
                        tmpl + 0x13C, kFloatsPerTemplate * sizeof(float));
            grp->tmplCount = static_cast<uint32_t>(slot) + 1u;
            g_tmplSlotGen[tid] = g_curSlotGen;
            g_tmplSlotVal[tid] = slot;
        }

        uint32_t drawn = 0u;
        for (uint32_t j = 0u; j < rec.count; ++j) {
            const uint8_t* p = addArr[rec.lastIdx - j];
            if (*reinterpret_cast<const uint32_t*>(p + 0x14) < minDistSqBits) {
                break;
            }
            if (g_drawBatches.empty() ||
                g_drawBatches.back().groupIdx != curGroupIdx ||
                g_drawBatches.back().tex != tex ||
                g_drawBatches.back().count >= maxChunkParticles) {
                g_drawBatches.push_back(ParticleDrawBatch{totalDrawn, 0u, curGroupIdx, tex, 0u, 0u});
            }
            g_packedParticles.push_back(PackedParticleRef{p, slot});
            g_drawBatches.back().count += 1u;
            ++totalDrawn;
            ++drawn;
        }
        recDrawn[ei] = drawn;
    }

    if (totalDrawn == 0u) return 0u;

    if (!executeParticleBatches(self, psm, rendBase, smBase, dev, eff, d3dxEff, vbObj,
                                vbMaxVerts, qualityMode, true, false)) {
        return 0u;
    }

    for (uint32_t ei = 0u; ei < emitCount; ++ei) {
        const uint32_t d = recDrawn[ei];
        if (d != 0u) {
            records[ei].lastIdx -= d;
            records[ei].count   -= d;
        }
    }
    *reinterpret_cast<uint32_t*>(self + 0x1C30) += totalDrawn;
    return 1u;
}

std::vector<KeyPtrEntry<uint8_t>> g_partSortA;
std::vector<KeyPtrEntry<uint8_t>> g_partSortB;

uint64_t g_statSpritePrepCalls = 0;
uint64_t g_statSpriteEmittersVis = 0;
uint64_t g_statSpriteParticles = 0;
int64_t g_ticksSpritePrep = 0;

void fastSpriteRadixSort(uint8_t** arr, uint32_t n) {
    if (n <= 1u) return;
    if (g_partSortA.size() < n) {
        g_partSortA.resize(n);
        g_partSortB.resize(n);
    }
    KeyPtrEntry<uint8_t>* src = g_partSortA.data();
    for (uint32_t i = 0; i < n; ++i) {
        if (i + 8u < n) {
            _mm_prefetch(reinterpret_cast<const char*>(arr[i + 8u] + 0x14), _MM_HINT_T0);
        }
        uint8_t* p = arr[i];
        src[i].key = *reinterpret_cast<const uint32_t*>(p + 0x14);
        src[i].ptr = p;
    }
    KeyPtrEntry<uint8_t>* sorted =
        radixSortKeyPtr<uint8_t>(src, g_partSortB.data(), static_cast<size_t>(n), 48u);
    for (uint32_t i = 0; i < n; ++i) {
        arr[i] = sorted[i].ptr;
    }
}

struct SpriteAnimParams {
    float frameDt;
    const uint32_t* sinCosTable;
    const Mat4* vp;
    float cFC, c100, c104, c108;
    uint8_t alignedToVel;
    uint32_t numUvFrames;
    float uvSpeed;
    uint32_t uvCols;
    float uvBaseU, uvBaseV, uvStepU, uvStepV;
};

inline SpriteAnimParams loadSpriteAnimParams(const uint8_t* self, const uint8_t* tmpl) noexcept {
    SpriteAnimParams a{};
    a.frameDt     = *reinterpret_cast<const float*>(self + 0x1C3C);
    a.sinCosTable = reinterpret_cast<const uint32_t*>(self + 0x1E14);
    a.vp          = reinterpret_cast<const Mat4*>(self + 0x1C98);
    a.cFC         = *reinterpret_cast<const float*>(tmpl + 0xFC);
    a.c100        = *reinterpret_cast<const float*>(tmpl + 0x100);
    a.c104        = *reinterpret_cast<const float*>(tmpl + 0x104);
    a.c108        = *reinterpret_cast<const float*>(tmpl + 0x108);
    a.alignedToVel = tmpl[0x21C];
    const uint8_t hasUvAnim = tmpl[0xD4];
    a.numUvFrames = hasUvAnim ? *reinterpret_cast<const uint32_t*>(tmpl + 0xE0) : 0u;
    a.uvSpeed     = hasUvAnim ? *reinterpret_cast<const float*>(tmpl + 0xD0) : 0.0f;
    a.uvCols      = hasUvAnim ? *reinterpret_cast<const uint32_t*>(tmpl + 0xE4) : 1u;
    a.uvBaseU     = hasUvAnim ? (static_cast<float>(*reinterpret_cast<const int16_t*>(tmpl + 0x21E)) * 3.0518509447574615e-05f) : 0.0f;
    a.uvBaseV     = hasUvAnim ? (static_cast<float>(*reinterpret_cast<const int16_t*>(tmpl + 0x220)) * 3.0518509447574615e-05f) : 0.0f;
    a.uvStepU     = hasUvAnim ? *reinterpret_cast<const float*>(tmpl + 0x13C) : 0.0f;
    a.uvStepV     = hasUvAnim ? *reinterpret_cast<const float*>(tmpl + 0x140) : 0.0f;
    return a;
}

inline void updateSpriteParticleAnim(uint8_t* p, float px, float py, float pz,
                                     const SpriteAnimParams& a) noexcept {
    uint32_t pFlags = *reinterpret_cast<uint32_t*>(p + 0x54);
    if ((pFlags & 0x80u) == 0u) return;

    pFlags &= ~0x80u;
    *reinterpret_cast<uint32_t*>(p + 0x54) = pFlags;

    constexpr float kTwoPi = 6.2831854820251465f;
    constexpr float kInvTwoPi = 1.0f / kTwoPi;
    constexpr float kRadToLut = 651.8986206054688f;

    const float age = *reinterpret_cast<const float*>(p + 0x24);
    float poly = ((a.cFC * age + a.c100) * age + a.c104) * age + a.c108;
    if (poly < 0.0f) poly = 0.0f;
    else if (poly > 1.0f) poly = 1.0f;
    const float effDt = poly * a.frameDt;

    float rot = *reinterpret_cast<float*>(p + 0x80);
    if (!a.alignedToVel) {
        rot += effDt * (*reinterpret_cast<const float*>(p + 0x7C));
        if (rot >= kTwoPi || rot <= -kTwoPi) {
            const float q = static_cast<float>(_mm_cvttss_si32(_mm_set_ss(rot * kInvTwoPi)));
            rot -= q * kTwoPi;
        }
    } else {
        const float vx = *reinterpret_cast<const float*>(p + 0x60) * 0.0010000000474974513f;
        const float vy = *reinterpret_cast<const float*>(p + 0x64) * 0.0010000000474974513f;
        const float vz = *reinterpret_cast<const float*>(p + 0x68) * 0.0010000000474974513f;
        const float qx = px - vx, qy = py - vy, qz = pz - vz;

        const Mat4* vp = a.vp;
        const float w0 = pz * vp->m[10] + py * vp->m[6] + px * vp->m[2] + vp->m[14];
        const float y0 = pz * vp->m[9]  + py * vp->m[5] + px * vp->m[1] + vp->m[13];
        const float x0 = pz * vp->m[8]  + py * vp->m[4] + px * vp->m[0] + vp->m[12];

        const float w1 = qz * vp->m[10] + qy * vp->m[6] + qx * vp->m[2] + vp->m[14];
        const float y1 = qz * vp->m[9]  + qy * vp->m[5] + qx * vp->m[1] + vp->m[13];
        const float x1 = qz * vp->m[8]  + qy * vp->m[4] + qx * vp->m[0] + vp->m[12];

        constexpr float kEps = 2.384185791015625e-07f;
        float sx0 = 0.0f, sy0 = 0.0f, sx1 = 0.0f, sy1 = 0.0f;
        if (std::fabs(w0) > kEps) { const float iw = 1.0f / w0; sx0 = x0 * iw; sy0 = y0 * iw; }
        if (std::fabs(w1) > kEps) { const float iw = 1.0f / w1; sx1 = x1 * iw; sy1 = y1 * iw; }
        const float ddx = sx0 - sx1;
        const float ddy = sy0 - sy1;
        const float len = std::sqrt(ddx * ddx + ddy * ddy);
        if (len > kEps && g_fnRendSafeAcos) {
            const float ang = g_fnRendSafeAcos(ddy / len);
            rot = (ddx <= 0.0f) ? (kTwoPi - ang) : ang;
        } else {
            rot = 0.0f;
        }
    }
    *reinterpret_cast<float*>(p + 0x80) = rot;

    const int32_t lutIdx = _mm_cvtss_si32(_mm_set_ss(rot * kRadToLut)) & 0xFFF;
    *reinterpret_cast<uint32_t*>(p + 0x88) = static_cast<uint32_t>(lutIdx);
    *reinterpret_cast<uint32_t*>(p + 0x3C) = a.sinCosTable[lutIdx];

    if (a.numUvFrames > 0u && a.uvCols > 0u) {
        const float frameF = *reinterpret_cast<float*>(p + 0x78) + effDt * a.uvSpeed;
        *reinterpret_cast<float*>(p + 0x78) = frameF;
        const int32_t frameI = fastFloorIntGuarded(frameF);
        *reinterpret_cast<float*>(p + 0x30) = frameF - static_cast<float>(frameI);
        uint32_t curFrame = 0u;
        if (a.numUvFrames > 1u) {
            int32_t wrapped = frameI % static_cast<int32_t>(a.numUvFrames);
            if (wrapped < 0) wrapped += static_cast<int32_t>(a.numUvFrames);
            curFrame = static_cast<uint32_t>(wrapped);
        }
        if (curFrame != (pFlags & 0xFu)) {
            *reinterpret_cast<uint32_t*>(p + 0x54) = (pFlags & ~0xFu) | (curFrame & 0xFu);
            const uint32_t nextFrame = (curFrame + 1u >= a.numUvFrames) ? 0u : (curFrame + 1u);
            uint32_t col0 = 0u, rowIdx0 = 0u, col1 = 0u, rowIdx1 = 0u;
            if (a.numUvFrames > 1u) {
                rowIdx0 = curFrame / a.uvCols;
                col0 = curFrame - rowIdx0 * a.uvCols;
                if (nextFrame != 0u) {
                    col1 = col0 + 1u;
                    rowIdx1 = rowIdx0;
                    if (col1 >= a.uvCols) {
                        col1 = 0u;
                        ++rowIdx1;
                    }
                }
            }
            *reinterpret_cast<int16_t*>(p + 0x40) = static_cast<int16_t>(
                static_cast<int32_t>((a.uvBaseU + static_cast<float>(col0) * a.uvStepU) * 32767.0f));
            *reinterpret_cast<int16_t*>(p + 0x42) = static_cast<int16_t>(
                static_cast<int32_t>((a.uvBaseV + static_cast<float>(rowIdx0) * a.uvStepV) * 32767.0f));
            *reinterpret_cast<int16_t*>(p + 0x44) = static_cast<int16_t>(
                static_cast<int32_t>((a.uvBaseU + static_cast<float>(col1) * a.uvStepU) * 32767.0f));
            *reinterpret_cast<int16_t*>(p + 0x46) = static_cast<int16_t>(
                static_cast<int32_t>((a.uvBaseV + static_cast<float>(rowIdx1) * a.uvStepV) * 32767.0f));
        }
    }
}

void fastPrepareSpriteEmitter(uint8_t* self, uint8_t* emit, uint8_t* tmpl,
                              const Vec3& camPos, float nearPlane, const uint8_t* psm) {
    const uint32_t count = *reinterpret_cast<const uint32_t*>(emit + 0x28);
    if (*reinterpret_cast<int32_t*>(tmpl + 0x08) == -1) {
        uint32_t nextId = *reinterpret_cast<uint32_t*>(self + 0x1D70);
        *reinterpret_cast<uint32_t*>(tmpl + 0x08) = nextId;
        *reinterpret_cast<uint32_t*>(self + 0x1D70) = nextId + 1u;
    }

    const uint32_t lodBucket = *reinterpret_cast<const uint32_t*>(tmpl + 0x64);
    const float fadeStart    = *reinterpret_cast<const float*>(psm + lodBucket * 4u + 0x8BEC);
    const float fadeInvRange = *reinterpret_cast<const float*>(psm + lodBucket * 4u + 0x8BE0);
    const float minAlpha     = *reinterpret_cast<const float*>(tmpl + 0x9C);
    const uint16_t tmplId    = *reinterpret_cast<const uint16_t*>(tmpl + 0x04);
    const uint8_t camFade    = tmpl[0x29C];
    const float camFadeDist  = *reinterpret_cast<const float*>(tmpl + 0x288);
    const float camFadeInv   = *reinterpret_cast<const float*>(tmpl + 0x28C);
    const float camFadeAge0  = *reinterpret_cast<const float*>(tmpl + 0x290);
    const float camFadeAgeInv = *reinterpret_cast<const float*>(tmpl + 0x294);
    const float camFadeMinA  = *reinterpret_cast<const float*>(tmpl + 0x298);

    const float zx = *reinterpret_cast<const float*>(self + 0x1C40);
    const float zy = *reinterpret_cast<const float*>(self + 0x1C44);
    const float zz = *reinterpret_cast<const float*>(self + 0x1C48);
    const float zw = *reinterpret_cast<const float*>(self + 0x1C4C);
    const SpriteAnimParams anim = loadSpriteAnimParams(self, tmpl);

    uint8_t** particles = *reinterpret_cast<uint8_t***>(emit + 0x24);
    uint8_t** outArr = *reinterpret_cast<uint8_t***>(self + 0x18);
    uint32_t outCount = *reinterpret_cast<uint32_t*>(self + 0x1C38);

    for (uint32_t i = 0; i < count; ++i) {
        if (i + 4u < count) {
            __builtin_prefetch(particles[i + 4u], 0, 1);
        }
        uint8_t* p = particles[i];

        const float px = *reinterpret_cast<const float*>(p + 0x18);
        const float py = *reinterpret_cast<const float*>(p + 0x1C);
        const float pz = *reinterpret_cast<const float*>(p + 0x20);
        float z = py * zy + pz * zz + px * zx + zw;
        if (!(z > nearPlane)) continue;

        float alpha = *reinterpret_cast<const float*>(p + 0x58);
        if (z > fadeStart) {
            float t = (z - fadeStart) * fadeInvRange;
            if (t > 1.0f) t = 1.0f;
            const float s = 1.0f - t;
            alpha = s * s * alpha;
        }
        if (!(alpha > minAlpha)) continue;

        z -= nearPlane;
        if (camFade && z < camFadeDist) {
            const float age = *reinterpret_cast<const float*>(p + 0x24);
            if (age > camFadeAge0) {
                float af = (age - camFadeAge0) * camFadeAgeInv;
                float ageFactor = (af > 1.0f) ? 0.0f : (1.0f - af);
                float df = (camFadeDist - z) * camFadeInv;
                alpha = (df > 1.0f) ? ageFactor : (df * ageFactor + (1.0f - df));
                if (!(alpha > camFadeMinA)) continue;
            }
        }

        *reinterpret_cast<uint16_t*>(p + 0x04) = tmplId;
        *reinterpret_cast<float*>(p + 0x2C) = alpha;

        const float dx = camPos.x - px;
        const float dy = camPos.y - py;
        const float dz = camPos.z - pz;
        *reinterpret_cast<float*>(p + 0x14) = dx * dx + dy * dy + dz * dz;

        updateSpriteParticleAnim(p, px, py, pz, anim);
        outArr[outCount++] = p;
    }

    *reinterpret_cast<uint32_t*>(self + 0x1C38) = outCount;

    auto* visVec = reinterpret_cast<VC71Vector<void*>*>(self + 0x08);
    if (visVec->first && visVec->last < visVec->end) {
        *visVec->last++ = emit;
    } else if (g_fnSpriteEmitInsert) {
        void* val = emit;
        g_fnSpriteEmitInsert(visVec, visVec->last, 1u, &val);
    }
}

// Fast SSE2 collector + flat radix sort for additive sprite emitters (RendDX9+0x171000).
// Matches retail 0x10171000 exactly: template ID counter at self+0x1D74, output pointer
// array at self+0x1C (base index self+0x1820), 256-entry batch tables at self+0x20 (count
// self+0x1824) and self+0xC20 (count self+0x1828) selected by tmpl+0x7C.
void fastPrepareAdditiveEmitter(uint8_t* self, uint8_t* emit, uint8_t* tmpl,
                                const Vec3& camPos, float nearPlane, const uint8_t* psm) {
    const uint32_t count = *reinterpret_cast<const uint32_t*>(emit + 0x28);
    if (*reinterpret_cast<int32_t*>(tmpl + 0x08) == -1) {
        const uint32_t nextId = *reinterpret_cast<uint32_t*>(self + 0x1D74);
        *reinterpret_cast<uint32_t*>(tmpl + 0x08) = nextId;
        *reinterpret_cast<uint32_t*>(self + 0x1D74) = nextId + 1u;
    }
    if (count == 0u) return;

    const uint32_t lodBucket = *reinterpret_cast<const uint32_t*>(tmpl + 0x64);
    const float fadeStart    = *reinterpret_cast<const float*>(psm + lodBucket * 4u + 0x8BEC);
    const float fadeInvRange = *reinterpret_cast<const float*>(psm + lodBucket * 4u + 0x8BE0);
    const float minAlpha     = *reinterpret_cast<const float*>(tmpl + 0x9C);
    const uint16_t tmplId    = *reinterpret_cast<const uint16_t*>(tmpl + 0x04);

    const float zx = *reinterpret_cast<const float*>(self + 0x1C40);
    const float zy = *reinterpret_cast<const float*>(self + 0x1C44);
    const float zz = *reinterpret_cast<const float*>(self + 0x1C48);
    const float zw = *reinterpret_cast<const float*>(self + 0x1C4C);
    const SpriteAnimParams anim = loadSpriteAnimParams(self, tmpl);

    uint8_t** particles = *reinterpret_cast<uint8_t***>(emit + 0x24);
    uint8_t** addArr    = *reinterpret_cast<uint8_t***>(self + 0x1C);
    const uint32_t baseIdx = *reinterpret_cast<const uint32_t*>(self + 0x1820);
    uint32_t emitted = 0u;

    for (uint32_t i = 0; i < count; ++i) {
        if (i + 4u < count) {
            __builtin_prefetch(particles[i + 4u], 0, 1);
        }
        uint8_t* p = particles[i];

        if (*reinterpret_cast<const float*>(p + 0x2C) < minAlpha) continue;

        const float px = *reinterpret_cast<const float*>(p + 0x18);
        const float py = *reinterpret_cast<const float*>(p + 0x1C);
        const float pz = *reinterpret_cast<const float*>(p + 0x20);
        const float z = py * zy + pz * zz + px * zx + zw;
        if (z < nearPlane) continue;

        float alpha = *reinterpret_cast<const float*>(p + 0x58);
        if (z > fadeStart) {
            float t = (z - fadeStart) * fadeInvRange;
            if (t > 1.0f) t = 1.0f;
            const float s = 1.0f - t;
            alpha = s * s * alpha;
        }
        *reinterpret_cast<float*>(p + 0x2C) = alpha;

        const float dx = camPos.x - px;
        const float dy = camPos.y - py;
        const float dz = camPos.z - pz;
        *reinterpret_cast<float*>(p + 0x14) = dx * dx + dy * dy + dz * dz;
        *reinterpret_cast<uint16_t*>(p + 0x04) = tmplId;

        updateSpriteParticleAnim(p, px, py, pz, anim);
        addArr[baseIdx + emitted] = p;
        ++emitted;
    }

    if (emitted == 0u) return;

    if (*reinterpret_cast<const uint32_t*>(tmpl + 0x7C) == 0u) {
        const uint32_t idx = *reinterpret_cast<const uint32_t*>(self + 0x1824);
        if (idx >= 0x100u) return;
        uint8_t* rec = self + 0x20 + idx * 12u;
        *reinterpret_cast<void**>(rec + 0x00) = emit;
        *reinterpret_cast<uint32_t*>(rec + 0x04) = baseIdx + emitted - 1u;
        *reinterpret_cast<uint32_t*>(rec + 0x08) = emitted;
        *reinterpret_cast<uint32_t*>(self + 0x1824) = idx + 1u;
    } else {
        const uint32_t idx = *reinterpret_cast<const uint32_t*>(self + 0x1828);
        if (idx >= 0x100u) return;
        uint8_t* rec = self + 0xC20 + idx * 12u;
        *reinterpret_cast<void**>(rec + 0x00) = emit;
        *reinterpret_cast<uint32_t*>(rec + 0x04) = baseIdx + emitted - 1u;
        *reinterpret_cast<uint32_t*>(rec + 0x08) = emitted;
        *reinterpret_cast<uint32_t*>(self + 0x1828) = idx + 1u;
    }

    fastSpriteRadixSort(addArr + baseIdx, emitted);
    *reinterpret_cast<uint32_t*>(self + 0x1820) = baseIdx + emitted;
}

} // namespace

void initSpriteOpt(uint8_t* rendBase) {
    using namespace proffsets::renddx9;
    g_origSpritePrep          = reinterpret_cast<FnSpritePrep>(rendBase + kFn_PSM_SpritePrep);
    g_rendBaseGlobalPtr       = reinterpret_cast<void**>(rendBase + kGlobal_RendererBase);
    g_spriteScalarPtr         = reinterpret_cast<const uint32_t*>(rendBase + kGlobal_SpriteParticleScalar);
    g_fnSpriteMat4Invert      = reinterpret_cast<FnMat4FullInvertF>(rendBase + kFn_Mat4_FullInvert);
    g_fnSpriteMat4Mult        = reinterpret_cast<FnMat4MultF>(rendBase + kFn_Mat4_Mult);
    g_fnRendSafeAcos          = reinterpret_cast<FnRendSafeAcos>(rendBase + kFn_Rend_SafeAcos);
    g_fnSpriteEmitInsert      = reinterpret_cast<FnEmitVecInsert>(rendBase + kFn_PSM_SpriteEmitVecInsert);
    g_fnSpritePrepareEmitAddr = rendBase + kFn_PSM_SpritePrepareEmit;
    g_fnSpritePrepareAddAddr  = rendBase + kFn_PSM_SpritePrepareAdditive;
    g_partSortA.reserve(16384);
    g_partSortB.reserve(16384);

    // Wave C1: Particles.fx Single-Lock SSE2 VB Pack + Direct-D3D Bypass
    g_origDrawSorted    = reinterpret_cast<FnDrawSorted>(rendBase + kFn_PSM_DrawSorted);
    g_origDrawAdditive  = reinterpret_cast<FnDrawAdditive>(rendBase + kFn_PSM_DrawAdditive);
    g_fnPsmGetTemplate  = reinterpret_cast<FnPsmGetTemplate>(rendBase + kFn_PSM_GetTemplateById);
    g_fnDynVbLock       = reinterpret_cast<FnDynVbLock>(rendBase + kFn_DynVB_Lock);
    g_fnDynVbUnlock     = reinterpret_cast<FnDynVbUnlock>(rendBase + kFn_DynVB_Unlock);
    g_fnEffSetTechnique = reinterpret_cast<FnEffectSetTech>(rendBase + kFn_Effect_SetTechnique);
    g_fnEffBegin        = reinterpret_cast<FnEffectBegin>(rendBase + kFn_DiceEffect_Begin);
    g_fnEffBeginPass    = reinterpret_cast<FnEffectBeginPass>(rendBase + kFn_DiceEffect_BeginPass);
    g_fnEffEnd          = reinterpret_cast<FnEffectEnd>(rendBase + kFn_DiceEffect_End);
    g_fnStateMgrPreDraw = reinterpret_cast<FnStateMgrPreDraw>(rendBase + kFn_StateManagerPreDraw);
    g_stateMgrGlobalPtr = reinterpret_cast<void**>(rendBase + kGlobal_StateManager);
    g_iatStrCtorCStr    = reinterpret_cast<FnVc71StrCtorCStr*>(rendBase + kIat_Vc71Str_CtorCStr);
    g_iatStrDtor        = reinterpret_cast<FnVc71StrDtor*>(rendBase + kIat_Vc71Str_Dtor);

    g_templateGroups.reserve(32);
    g_drawBatches.reserve(256);
    g_packedParticles.reserve(4096);

    patchRel32CallRva(rendBase, kCallSite_PSM_DrawSorted, kFn_PSM_DrawSorted,
                      reinterpret_cast<const void*>(&hookDrawSortedParticles),
                      nullptr, nullptr, "PSM::drawSortedParticles");
    patchRel32CallRva(rendBase, kCallSite_PSM_DrawAdd1, kFn_PSM_DrawAdditive,
                      reinterpret_cast<const void*>(&hookDrawAdditiveParticles),
                      nullptr, nullptr, "PSM::drawAdditiveParticles1");
    patchRel32CallRva(rendBase, kCallSite_PSM_DrawAdd2, kFn_PSM_DrawAdditive,
                      reinterpret_cast<const void*>(&hookDrawAdditiveParticles),
                      nullptr, nullptr, "PSM::drawAdditiveParticles2");
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSpriteParticlePrep(
    void* rawSelf, void* view, VC71Vector<void*>* emitList, float frameDt, uint32_t flag1P) {
    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    ++g_statSpritePrepCalls;

    if (!view) {
        if (g_origSpritePrep) {
            g_origSpritePrep(rawSelf, view, emitList, frameDt, flag1P);
        }
        if (g_logEnabled) g_ticksSpritePrep += (qpcNow() - t0);
        return;
    }

    auto* self = static_cast<uint8_t*>(rawSelf);
    const uint32_t nEmit = (emitList && emitList->first)
        ? static_cast<uint32_t>(emitList->last - emitList->first)
        : 0u;

    *reinterpret_cast<uint32_t*>(self + 0x1D7C) = 0;
    self[0x1D6C] = 0;
    auto* visVec = reinterpret_cast<VC71Vector<void*>*>(self + 0x08);
    visVec->last = visVec->first;
    *reinterpret_cast<uint32_t*>(self + 0x1820) = 0;
    *reinterpret_cast<uint32_t*>(self + 0x1824) = 0;
    *reinterpret_cast<uint32_t*>(self + 0x1828) = 0;

    if (nEmit == 0u || self[0x1D9C] == 0) {
        if (g_logEnabled) g_ticksSpritePrep += (qpcNow() - t0);
        return;
    }

    using FnGetMat4 = const Mat4* (__attribute__((thiscall)) *)(void*);
    using FnGetPtr  = const void* (__attribute__((thiscall)) *)(void*);
    using FnGetFlt  = float (__attribute__((thiscall)) *)(void*);
    using FnGetU32  = uint32_t (__attribute__((thiscall)) *)(void*);
    using FnGetType = uint32_t (__attribute__((thiscall)) *)(void*);

    const auto* frustumPlanes = static_cast<const Plane3*>(
        reinterpret_cast<FnGetPtr>(vtblOf(view)[0x74 / 4])(view));
    if (!frustumPlanes) {
        if (g_origSpritePrep) {
            g_origSpritePrep(rawSelf, view, emitList, frameDt, flag1P);
        }
        if (g_logEnabled) g_ticksSpritePrep += (qpcNow() - t0);
        return;
    }

    const Mat4* viewMat = nullptr;
    const Mat4* worldMat = nullptr;
    const Mat4* projMat = nullptr;
    FrustumSSE frustumSse{};
    float nearPlane = 0.0f;
    Vec3 camPos{};
    const uint8_t* psm = nullptr;
    uint32_t frameOrd = 0u;
    bool matricesReady = false;

    const bool wantFlag = ((flag1P & 0xFFu) != 0u);
    void** emits = emitList->first;

    for (uint32_t i = 0; i < nEmit; ++i) {
        if (i + 4u < nEmit) {
            __builtin_prefetch(emits[i + 4u], 0, 1);
        }
        auto* emit = static_cast<uint8_t*>(emits[i]);
        if (!emit) continue;
        // Verify getType() == 0 (SpriteParticleSystem) BEFORE reading SpriteParticleSystem-only
        // fields such as emit[0x14C] (non-sprite emitters can be smaller than 0x14D bytes).
        if (reinterpret_cast<FnGetType>(vtblOf(emit)[0x04 / 4])(emit) != 0u) continue;
        if ((emit[0x08] != 0u) != wantFlag) continue;

        const uint32_t pCount = *reinterpret_cast<const uint32_t*>(emit + 0x28);
        if (emit[0x14C] == 0u && pCount == 0u) continue;

        if (!matricesReady) {
            matricesReady = true;
            *reinterpret_cast<float*>(self + 0x1C3C) = frameDt;
            viewMat  = reinterpret_cast<FnGetMat4>(vtblOf(view)[0x68 / 4])(view);
            worldMat = reinterpret_cast<FnGetMat4>(vtblOf(view)[0x64 / 4])(view);
            projMat  = reinterpret_cast<FnGetMat4>(vtblOf(view)[0x6C / 4])(view);

            std::memcpy(self + 0x1C58, viewMat, sizeof(Mat4));
            Mat4 invWorld{};
            g_fnSpriteMat4Invert(worldMat, &invWorld);
            g_fnSpriteMat4Mult(reinterpret_cast<Mat4*>(self + 0x1C98), &invWorld, projMat);

            *reinterpret_cast<uint32_t*>(self + 0x1D18) = g_spriteScalarPtr ? *g_spriteScalarPtr : 0u;
            *reinterpret_cast<float*>(self + 0x1D1C) = 255.0f;
            *reinterpret_cast<uint32_t*>(self + 0x1D20) = 0;
            *reinterpret_cast<uint32_t*>(self + 0x1D24) = 0;

            *reinterpret_cast<float*>(self + 0x1C40) = viewMat->m[2];
            *reinterpret_cast<float*>(self + 0x1C44) = viewMat->m[6];
            *reinterpret_cast<float*>(self + 0x1C48) = viewMat->m[10];
            *reinterpret_cast<float*>(self + 0x1C4C) = viewMat->m[14];

            frustumSse = buildFrustumSSE(frustumPlanes);
            nearPlane = reinterpret_cast<FnGetFlt>(vtblOf(view)[0x34 / 4])(view);
            camPos = Vec3{worldMat->m[12], worldMat->m[13], worldMat->m[14]};
            psm = g_psmGlobalPtr ? static_cast<const uint8_t*>(*g_psmGlobalPtr) : nullptr;
            void* rendBase = g_rendBaseGlobalPtr ? *g_rendBaseGlobalPtr : nullptr;
            frameOrd = rendBase
                ? reinterpret_cast<FnGetU32>(vtblOf(rendBase)[0x54 / 4])(rendBase)
                : 0u;
        }

        const float minX = *reinterpret_cast<const float*>(emit + 0xFC);
        const float minY = *reinterpret_cast<const float*>(emit + 0x100);
        const float minZ = *reinterpret_cast<const float*>(emit + 0x104);
        const float maxX = *reinterpret_cast<const float*>(emit + 0x108);
        const float maxY = *reinterpret_cast<const float*>(emit + 0x10C);
        const float maxZ = *reinterpret_cast<const float*>(emit + 0x110);
        if (!frustumInsideAabbSSE(frustumSse, minX, minY, minZ, maxX, maxY, maxZ)) continue;

        uint8_t* owner = *reinterpret_cast<uint8_t**>(emit + 0x10);
        if (owner) {
            while (true) {
                uint8_t* parent = *reinterpret_cast<uint8_t**>(owner + 0x28);
                if (!parent) break;
                owner = parent;
            }
            if ((owner[0x04] & 1u) != 0u) continue;
        }

        *reinterpret_cast<uint32_t*>(emit + 0x124) = frameOrd;
        emit[0x128] = 1u;
        if (pCount == 0u) continue;

        ++g_statSpriteEmittersVis;
        uint8_t* tmpl = *reinterpret_cast<uint8_t**>(emit + 0x2C);
        if (!tmpl) continue;
        void* prepFn = *reinterpret_cast<void**>(tmpl + 0x2A0);
        if (prepFn == g_fnSpritePrepareEmitAddr && psm) {
            fastPrepareSpriteEmitter(self, emit, tmpl, camPos, nearPlane, psm);
        } else if (prepFn == g_fnSpritePrepareAddAddr && psm) {
            fastPrepareAdditiveEmitter(self, emit, tmpl, camPos, nearPlane, psm);
        } else if (prepFn) {
            reinterpret_cast<FnSpritePrepareEmit>(prepFn)(self, view, emit, tmpl);
        }
    }

    const uint32_t nPart = *reinterpret_cast<uint32_t*>(self + 0x1C38);
    if (nPart > 0u) {
        g_statSpriteParticles += nPart;
        fastSpriteRadixSort(*reinterpret_cast<uint8_t***>(self + 0x18), nPart);
        *reinterpret_cast<uint32_t*>(self + 0x04) = nPart - 1u;
    }
    g_statSpriteParticles += *reinterpret_cast<const uint32_t*>(self + 0x1820);

    if (g_logEnabled) g_ticksSpritePrep += (qpcNow() - t0);
}

SpriteStats getSpriteStats() {
    SpriteStats s;
    s.prepCalls   = g_statSpritePrepCalls;
    s.emittersVis = g_statSpriteEmittersVis;
    s.particles   = g_statSpriteParticles;
    s.ticksPrep   = g_ticksSpritePrep;
    return s;
}

void resetSpriteOptCaches() {
    for (auto& p : g_shaderPlans) p = ParticleShaderPlan{};
}

void logSpriteOptStats(LogFn logFn) {
    if (!logFn || (g_statDrawCalls == 0u && g_statFallbacks == 0u)) return;
    logFn("waveC1 spriteDraw stats: calls=%llu batches=%llu locksSaved=%llu directDraws=%llu fallbacks=%llu",
          static_cast<unsigned long long>(g_statDrawCalls),
          static_cast<unsigned long long>(g_statBatches),
          static_cast<unsigned long long>(g_statLocksSaved),
          static_cast<unsigned long long>(g_statDirectDraws),
          static_cast<unsigned long long>(g_statFallbacks));
}

} // namespace propti::frame
