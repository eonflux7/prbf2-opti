#include "frame_internal.h"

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
    g_origSpritePrep          = reinterpret_cast<FnSpritePrep>(rendBase + proffsets::renddx9::kFn_PSM_SpritePrep);
    g_rendBaseGlobalPtr       = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_RendererBase);
    g_spriteScalarPtr         = reinterpret_cast<const uint32_t*>(rendBase + proffsets::renddx9::kGlobal_SpriteParticleScalar);
    g_fnSpriteMat4Invert      = reinterpret_cast<FnMat4FullInvertF>(rendBase + proffsets::renddx9::kFn_Mat4_FullInvert);
    g_fnSpriteMat4Mult        = reinterpret_cast<FnMat4MultF>(rendBase + proffsets::renddx9::kFn_Mat4_Mult);
    g_fnRendSafeAcos          = reinterpret_cast<FnRendSafeAcos>(rendBase + proffsets::renddx9::kFn_Rend_SafeAcos);
    g_fnSpriteEmitInsert      = reinterpret_cast<FnEmitVecInsert>(rendBase + proffsets::renddx9::kFn_PSM_SpriteEmitVecInsert);
    g_fnSpritePrepareEmitAddr = rendBase + proffsets::renddx9::kFn_PSM_SpritePrepareEmit;
    g_fnSpritePrepareAddAddr  = rendBase + kFn_PSM_SpritePrepareAdditive;
    g_partSortA.reserve(16384);
    g_partSortB.reserve(16384);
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

} // namespace propti::frame
