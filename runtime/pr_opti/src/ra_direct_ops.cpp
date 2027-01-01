#include "ra_internal.h"

#include <algorithm>
#include <cstring>

namespace propti::ra {

// Main-thread-only static scratch buffers (out of executeDirectOps stack frame).
alignas(16) static float g_fusedMatBuf[32] = {};
alignas(16) static float g_fusedVsBuf[128] = {};
alignas(16) static float g_userDataBuf[28 * 4] = {};
alignas(16) static float g_bonePackBuf[26 * 16] = {};

static inline bool equalLightFloats(const float* cached, const float* src, uint32_t nFloats) noexcept {
    return std::memcmp(cached, src, static_cast<size_t>(nFloats) * sizeof(float)) == 0;
}

static inline void copyLightFloats(float* dst, const float* src, uint32_t nFloats) noexcept {
    std::memcpy(dst, src, static_cast<size_t>(nFloats) * sizeof(float));
}

template <bool Profile>
static inline void bindCachedTexture(IDirect3DDevice9* dev,
                                     uint32_t st,
                                     IDirect3DBaseTexture9* tex,
                                     uint32_t& localTexWrites,
                                     uint32_t& localTexSkipped) {
    using namespace proffsets::renddx9;
    const uint32_t stBit = 1u << st;
    if (!(g_lastTexValidMask & stBit) && !(g_directTexTouchedMask & stBit) &&
        g_stateManagerPtr && *g_stateManagerPtr) {
        auto* smBase = static_cast<uint8_t*>(*g_stateManagerPtr);
        g_lastTex[st] = *reinterpret_cast<IDirect3DBaseTexture9**>(
            smBase + kStateMgr_TexSlotsBaseOff + kStateMgr_TexSlotPtrOff + st * kStateMgr_TexSlotStride);
        g_lastTexValidMask |= stBit;
    }
    if ((g_lastTexValidMask & stBit) && g_lastTex[st] == tex) {
        if constexpr (Profile) ++localTexSkipped;
    } else {
        dev->SetTexture(static_cast<DWORD>(st), tex);
        g_lastTex[st] = tex;
        g_lastTexValidMask |= stBit;
        g_directTexTouchedMask |= stBit;
        if constexpr (Profile) ++localTexWrites;
    }
}

[[gnu::noinline]] void applyClipPlanesSlow(IDirect3DDevice9* dev, const RenderQueueEntryRaw* e) {
    const size_t planeCount = e->clipPlanes.size() / 16;
    const uint8_t* ptr = e->clipPlanes.first;
    for (size_t ci = 0; ci < planeCount; ++ci) {
        dev->SetClipPlane(static_cast<DWORD>(ci),
                          reinterpret_cast<const float*>(ptr + ci * 16));
    }
}

bool flushPreDrawApply(void* sm, ID3DXEffect* eff) {
    using namespace proffsets::renddx9;
    bool committed = false;
    if (!g_effectDirty && g_effectManagerPtr && *g_effectManagerPtr) {
        auto* effMgr = static_cast<uint8_t*>(*g_effectManagerPtr);
        void*& activeEff = *reinterpret_cast<void**>(effMgr + kEffMgr_ActiveEffectOff);
        if (activeEff == eff) {
            activeEff = nullptr;
            g_stateMgrPreDraw(sm);
            activeEff = eff;
            if (g_profileEnabled) ++g_statCommitSkipped;
        } else {
            g_stateMgrPreDraw(sm);
            resetDirectCachesAfterPreDraw();
            if (g_profileEnabled) ++g_statCommitRun;
            committed = true;
        }
    } else {
        g_stateMgrPreDraw(sm);
        g_effectDirty = false;
        resetDirectCachesAfterPreDraw();
        if (g_profileEnabled) ++g_statCommitRun;
        committed = true;
    }
    g_materialStateDirty = false;
    return committed;
}

[[gnu::noinline]] static void executeBoneArrayOp(IDirect3DDevice9* dev,
                                                 const DirectOp& op,
                                                 const uint8_t* payload) {
    const float* const* ptrs = *reinterpret_cast<const float* const* const*>(payload);
    const uint32_t rawCount = *reinterpret_cast<const uint32_t*>(payload + 4);
    if (!ptrs || rawCount == 0) return;
    const uint32_t nMat = (rawCount <= 26u) ? rawCount : 26u;

    auto packBones = [](float* dst, const float* const* srcPtrs, uint32_t mats,
                        uint8_t transpose, uint8_t rpm, uint32_t maxRegs) -> uint32_t {
        uint32_t totalRegs = mats * static_cast<uint32_t>(rpm);
        if (totalRegs > maxRegs) totalRegs = maxRegs;
        const uint32_t neededMats = (totalRegs + rpm - 1u) / rpm;
        float* out = dst;
        const size_t bytesPerMat = static_cast<size_t>(rpm) * 16u;
        if (transpose) {
            if (rpm == 4u) {
                for (uint32_t k = 0; k < neededMats; ++k) {
                    const float* m = srcPtrs[k];
                    if (!m) std::memset(out, 0, 64u);
                    else    transpose4x4Aligned(m, out);
                    out += 16u;
                }
            } else if (rpm == 3u) {
                for (uint32_t k = 0; k < neededMats; ++k) {
                    const float* m = srcPtrs[k];
                    if (!m) std::memset(out, 0, 48u);
                    else    transpose4x3Aligned(m, out);
                    out += 12u;
                }
            } else {
                for (uint32_t k = 0; k < neededMats; ++k) {
                    const float* m = srcPtrs[k];
                    if (!m) {
                        std::memset(out, 0, bytesPerMat);
                    } else {
                        out[0] = m[0]; out[1] = m[4]; out[2] = m[8]; out[3] = m[12];
                        if (rpm >= 2u) { out[4] = m[1]; out[5] = m[5]; out[6] = m[9]; out[7] = m[13]; }
                    }
                    out += static_cast<size_t>(rpm) * 4u;
                }
            }
        } else {
            for (uint32_t k = 0; k < neededMats; ++k) {
                const float* m = srcPtrs[k];
                if (!m) std::memset(out, 0, bytesPerMat);
                else    copyMat4Regs(out, m, rpm);
                out += static_cast<size_t>(rpm) * 4u;
            }
        }
        return totalRegs;
    };

    bool packedVs = false;
    if (op.vsReg >= 0 && op.vsCount > 0 && op.u.bone.vsRegsPerMat > 0) {
        const uint32_t regs = packBones(g_bonePackBuf, ptrs, nMat, op.vsTranspose, op.u.bone.vsRegsPerMat, op.vsCount);
        if (regs > 0) {
            dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), g_bonePackBuf, regs);
            if (g_profileEnabled) ++g_statConstWrites;
        }
        packedVs = true;
    }
    if (op.psReg >= 0 && op.psCount > 0 && op.u.bone.psRegsPerMat > 0) {
        uint32_t regs = 0;
        if (packedVs && op.psTranspose == op.vsTranspose && op.u.bone.psRegsPerMat == op.u.bone.vsRegsPerMat &&
            op.psCount <= op.vsCount) {
            regs = std::min<uint32_t>(nMat * static_cast<uint32_t>(op.u.bone.psRegsPerMat), op.psCount);
        } else {
            regs = packBones(g_bonePackBuf, ptrs, nMat, op.psTranspose, op.u.bone.psRegsPerMat, op.psCount);
        }
        if (regs > 0) {
            dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), g_bonePackBuf, regs);
            if (g_profileEnabled) ++g_statConstWrites;
        }
    }
}

[[gnu::noinline]] static void executeFallbackOp(ID3DXEffect* effect,
                                                const DirectOp& op,
                                                const DirectOpMeta* metas,
                                                uint8_t* holder) {
    if (!metas) return;
    const DirectOpMeta& meta = metas[op.metaIdx];
    using ApplyFn = int (__attribute__((thiscall)) *)(void*, void*, D3DXHANDLE);
    void** vt = *reinterpret_cast<void***>(holder);
    reinterpret_cast<ApplyFn>(vt[0])(holder, effect, meta.fallbackHandle);
    g_effectDirty = true;
    if (g_profileEnabled) {
        ++g_statEffectFallbackOps;
        ++meta.hitCount;
    }
}

template <bool Profile>
static void executeDirectOpsImpl(IDirect3DDevice9* dev,
                                 ID3DXEffect* effect,
                                 RenderQueueEntryRaw* entry,
                                 const DirectOp* ops,
                                 uint32_t opCount,
                                 const DirectOpMeta* metas,
                                 uint8_t* globalConstBlk,
                                 bool hasBytesOp) {
    if (opCount == 0 || !ops) return;

    using namespace proffsets::renddx9;

    uint8_t* blocks[5];
    fillEntryBlocks(blocks, entry, globalConstBlk);

    // Pre-pass: only for shaders containing HolderKind::Bytes ops, run any unaligned
    // fallbacks and CommitChanges() BEFORE issuing direct D3D9 uploads.
    if (hasBytesOp) {
        bool didBytesFallback = false;
        for (uint32_t i = 0; i < opCount; ++i) {
            const DirectOp& op = ops[i];
            if (op.kind != HolderKind::Bytes) continue;
            uint8_t* block = blocks[op.blockIdx];
            if (!block) continue;
            uint8_t* holder = block + op.byteOffset;
            const uint8_t* first = *reinterpret_cast<const uint8_t* const*>(holder + kParamBytes_FirstOff);
            const uint8_t* last  = *reinterpret_cast<const uint8_t* const*>(holder + kParamBytes_LastOff);
            if (!first || last <= first) continue;
            const uint32_t byteSize = static_cast<uint32_t>(last - first);
            const bool needTranspose = (op.vsReg >= 0 && op.vsTranspose) || (op.psReg >= 0 && op.psTranspose);
            if ((byteSize & 15u) != 0u || (needTranspose && (byteSize & 63u) != 0u)) {
                if (metas) {
                    executeFallbackOp(effect, op, metas, holder);
                    didBytesFallback = true;
                }
            }
        }
        if (didBytesFallback && effect) {
            // Flush via StateManager::preDrawApply when available so pending StateManager
            // state changes run alongside CommitChanges(). Both paths invoke
            // resetDirectCachesAfterPreDraw(), setting g_templateDirectDirty = true so callers
            // re-upload directTemplateOps (with hasBytesOp=false) right after this call returns.
            if (g_stateManagerPtr && *g_stateManagerPtr && g_stateMgrPreDraw) {
                flushPreDrawApply(*g_stateManagerPtr, effect);
            } else {
                effect->CommitChanges();
                g_effectDirty = false;
                resetDirectCachesAfterPreDraw();
            }
        }
    }

    uint32_t localConstWrites = 0;
    uint32_t localConstSkipped = 0;
    uint32_t localTexWrites = 0;
    uint32_t localTexSkipped = 0;

    for (uint32_t i = 0; i < opCount; ++i) {
        const DirectOp& op = ops[i];
        if (isVsBatchHead(op)) {
            const uint32_t blen = op.u.val.vsBatchLen;
            const uint32_t bregs = op.u.val.vsBatchRegs;
            if (__builtin_expect(i + blen <= opCount && bregs <= 32u, 1)) {
                bool allOk = true;
                for (uint32_t k = 0; k < blen; ++k) {
                    if (!blocks[ops[i + k].blockIdx]) { allOk = false; break; }
                }
                if (__builtin_expect(allOk, 1)) {
                    float* dst = g_fusedVsBuf;
                    for (uint32_t k = 0; k < blen; ++k) {
                        const DirectOp& bop = ops[i + k];
                        const uint8_t* bp = blocks[bop.blockIdx] + bop.byteOffset + 4;
                        switch (bop.kind) {
                        case HolderKind::Mat4: {
                            const float* m = reinterpret_cast<const float*>(bp);
                            if (bop.vsTranspose) {
                                if (bop.vsCount == 4u) {
                                    transpose4x4Aligned(m, dst);
                                } else if (bop.vsCount == 3u) {
                                    transpose4x3Aligned(m, dst);
                                } else {
                                    alignas(16) float t[16];
                                    transpose4x4Aligned(m, t);
                                    copyMat4Regs(dst, t, bop.vsCount);
                                }
                            } else {
                                copyMat4Regs(dst, m, bop.vsCount);
                            }
                            dst += static_cast<size_t>(bop.vsCount) * 4u;
                            break;
                        }
                        case HolderKind::Vec4: {
                            _mm_store_ps(dst, _mm_loadu_ps(reinterpret_cast<const float*>(bp)));
                            dst += 4u;
                            break;
                        }
                        case HolderKind::Vec3: {
                            const float* v = reinterpret_cast<const float*>(bp);
                            _mm_store_ps(dst, _mm_set_ps(0.0f, v[2], v[1], v[0]));
                            dst += 4u;
                            break;
                        }
                        case HolderKind::Vec2: {
                            const float* v = reinterpret_cast<const float*>(bp);
                            _mm_store_ps(dst, _mm_set_ps(0.0f, 0.0f, v[1], v[0]));
                            dst += 4u;
                            break;
                        }
                        case HolderKind::Float:
                        case HolderKind::FloatSplat: {
                            _mm_store_ps(dst, _mm_set1_ps(*reinterpret_cast<const float*>(bp)));
                            dst += 4u;
                            break;
                        }
                        default:
                            break;
                        }
                    }
                    dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), g_fusedVsBuf, bregs);
                    if constexpr (Profile) ++localConstWrites;
                    i += blen - 1u;
                    continue;
                }
            }
        }
        uint8_t* block = blocks[op.blockIdx];
        if (!block) continue;
        uint8_t* holder = block + op.byteOffset;
        const uint8_t* payload = holder + 4;

        switch (op.kind) {
        case HolderKind::FusedMat4Pair: {
            uint8_t* block2 = blocks[op.u.fused.blockIdx2];
            if (!block2) break;
            const float* m1 = reinterpret_cast<const float*>(payload);
            const float* m2 = reinterpret_cast<const float*>(block2 + op.u.fused.byteOffset2 + 4);
            const bool psReuseFullLo =
                (op.psReg >= 0 && op.psTranspose == op.vsTranspose &&
                 op.psCount == 4u && op.vsCount == 3u);
            __m128 savedLoRow3 = _mm_setzero_ps();
            if (op.vsTranspose) {
                if (op.vsCount == 3u) {
                    __m128 r0 = _mm_loadu_ps(m1 + 0);
                    __m128 r1 = _mm_loadu_ps(m1 + 4);
                    __m128 r2 = _mm_loadu_ps(m1 + 8);
                    __m128 r3 = _mm_loadu_ps(m1 + 12);
                    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
                    _mm_store_ps(g_fusedMatBuf + 0, r0);
                    _mm_store_ps(g_fusedMatBuf + 4, r1);
                    _mm_store_ps(g_fusedMatBuf + 8, r2);
                    if (psReuseFullLo) savedLoRow3 = r3;
                } else {
                    transpose4x4Aligned(m1, g_fusedMatBuf);
                }
            } else {
                copyMat4Regs(g_fusedMatBuf, m1, op.vsCount);
                if (psReuseFullLo) savedLoRow3 = _mm_loadu_ps(m1 + 12);
            }
            float* dst2 = g_fusedMatBuf + static_cast<size_t>(op.vsCount) * 4u;
            const bool psReuseFullHi =
                (op.u.fused.psReg2 >= 0 && op.u.fused.psTranspose2 == op.u.fused.vsTranspose2 &&
                 op.u.fused.psCount2 == 4u && op.u.fused.vsCount2 == 3u);
            const uint32_t hiWriteCnt = psReuseFullHi ? 4u : static_cast<uint32_t>(op.u.fused.vsCount2);
            if (op.u.fused.vsTranspose2) {
                if (hiWriteCnt == 3u) transpose4x3Aligned(m2, dst2);
                else transpose4x4Aligned(m2, dst2);
            } else {
                copyMat4Regs(dst2, m2, hiWriteCnt);
            }
            dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), g_fusedMatBuf,
                                          static_cast<UINT>(op.vsCount) + op.u.fused.vsCount2);
            if constexpr (Profile) ++localConstWrites;
            if (op.psReg >= 0) {
                const float* psSrc = g_fusedMatBuf;
                alignas(16) float psTmp[16];
                if (psReuseFullLo) {
                    _mm_store_ps(psTmp + 0,  _mm_load_ps(g_fusedMatBuf + 0));
                    _mm_store_ps(psTmp + 4,  _mm_load_ps(g_fusedMatBuf + 4));
                    _mm_store_ps(psTmp + 8,  _mm_load_ps(g_fusedMatBuf + 8));
                    _mm_store_ps(psTmp + 12, savedLoRow3);
                    psSrc = psTmp;
                } else if (op.psTranspose != op.vsTranspose || op.psCount > op.vsCount) {
                    if (op.psTranspose) {
                        if (op.psCount == 3) transpose4x3Aligned(m1, psTmp);
                        else transpose4x4Aligned(m1, psTmp);
                        psSrc = psTmp;
                    } else {
                        psSrc = m1;
                    }
                }
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), psSrc, op.psCount);
                if constexpr (Profile) ++localConstWrites;
            }
            if (op.u.fused.psReg2 >= 0) {
                const float* psSrc2 = dst2;
                alignas(16) float psTmp2[16];
                if (!psReuseFullHi && (op.u.fused.psTranspose2 != op.u.fused.vsTranspose2 ||
                                       op.u.fused.psCount2 > op.u.fused.vsCount2)) {
                    if (op.u.fused.psTranspose2) {
                        if (op.u.fused.psCount2 == 3) transpose4x3Aligned(m2, psTmp2);
                        else transpose4x4Aligned(m2, psTmp2);
                        psSrc2 = psTmp2;
                    } else {
                        psSrc2 = m2;
                    }
                }
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.u.fused.psReg2), psSrc2, op.u.fused.psCount2);
                if constexpr (Profile) ++localConstWrites;
            }
            break;
        }
        case HolderKind::Mat4: {
            const float* m = reinterpret_cast<const float*>(payload);
            alignas(16) float transposed[16];
            bool hasTransposed = false;
            if (op.vsReg >= 0) {
                const float* src = m;
                if (op.vsTranspose) {
                    if (op.vsCount == 3 && !(op.psReg >= 0 && op.psTranspose && op.psCount > 3)) {
                        transpose4x3Aligned(m, transposed);
                    } else {
                        transpose4x4Aligned(m, transposed);
                    }
                    hasTransposed = true;
                    src = transposed;
                }
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), src, op.vsCount);
                if constexpr (Profile) ++localConstWrites;
            }
            if (op.psReg >= 0) {
                const float* src = m;
                if (op.psTranspose) {
                    if (!hasTransposed) transpose4x4Aligned(m, transposed);
                    src = transposed;
                }
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), src, op.psCount);
                if constexpr (Profile) ++localConstWrites;
            }
            break;
        }
        case HolderKind::MatrixPointerArray: {
            executeBoneArrayOp(dev, op, payload);
            break;
        }
        case HolderKind::Bytes: {
            const uint8_t* first = *reinterpret_cast<const uint8_t* const*>(holder + kParamBytes_FirstOff);
            const uint8_t* last  = *reinterpret_cast<const uint8_t* const*>(holder + kParamBytes_LastOff);
            if (!first || last <= first) break;
            const uint32_t byteSize = static_cast<uint32_t>(last - first);
            const bool needTranspose = (op.vsReg >= 0 && op.vsTranspose) || (op.psReg >= 0 && op.psTranspose);
            if ((byteSize & 15u) != 0u || (needTranspose && (byteSize & 63u) != 0u)) {
                break;
            }
            const uint32_t totalRegs = byteSize >> 4u;
            if (totalRegs == 0u) break;
            const float* rawSrc = reinterpret_cast<const float*>(first);
            bool hasTransposed = false;
            uint32_t transposedRegs = 0;
            if (op.vsReg >= 0) {
                const uint32_t regs = std::min<uint32_t>(totalRegs, op.vsCount);
                if (regs > 0u) {
                    const float* src = rawSrc;
                    if (op.vsTranspose) {
                        const uint32_t mats = regs >> 2u;
                        for (uint32_t m = 0; m < mats; ++m) {
                            transpose4x4Aligned(rawSrc + m * 16u, g_userDataBuf + m * 16u);
                        }
                        hasTransposed = true;
                        transposedRegs = regs;
                        src = g_userDataBuf;
                    }
                    dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), src, regs);
                    if constexpr (Profile) ++localConstWrites;
                }
            }
            if (op.psReg >= 0) {
                const uint32_t regs = std::min<uint32_t>(totalRegs, op.psCount);
                if (regs > 0u) {
                    const float* src = rawSrc;
                    if (op.psTranspose) {
                        if (!hasTransposed || regs > transposedRegs) {
                            const uint32_t mats = regs >> 2u;
                            for (uint32_t m = 0; m < mats; ++m) {
                                transpose4x4Aligned(rawSrc + m * 16u, g_userDataBuf + m * 16u);
                            }
                        }
                        src = g_userDataBuf;
                    }
                    dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), src, regs);
                    if constexpr (Profile) ++localConstWrites;
                }
            }
            break;
        }
        case HolderKind::RenderStateBool:
        case HolderKind::RenderStateInt: {
            const DWORD val = (op.kind == HolderKind::RenderStateBool)
                ? ((*payload != 0) ? 1u : 0u)
                : static_cast<DWORD>(*reinterpret_cast<const int32_t*>(payload));
            const uint8_t slot = op.u.rs.rsSlot;
            if (g_lastRsValid[slot] && g_lastRsVal[slot] == val) {
                if constexpr (Profile) ++localConstSkipped;
                break;
            }
            if (g_stateManagerPtr && *g_stateManagerPtr) {
                using FnSetRS = HRESULT (__stdcall *)(void*, DWORD, DWORD);
                void* sm = *g_stateManagerPtr;
                void** vt = *reinterpret_cast<void***>(sm);
                reinterpret_cast<FnSetRS>(vt[kSlot_StateMgr_SetRenderState])(
                    sm, static_cast<DWORD>(op.u.rs.rsD3dState), val);
                g_lastRsVal[slot] = val;
                g_lastRsValid[slot] = true;
                g_materialStateDirty = true;
                if constexpr (Profile) ++localConstWrites;
            }
            break;
        }
        case HolderKind::Vec4: {
            const uint8_t tag = op.u.val.dedupTag;
            if (tag != 0) {
                const uint32_t bit = 1u << tag;
                __m128i* c = reinterpret_cast<__m128i*>(g_dedupVal[tag]);
                const __m128i cur = _mm_loadu_si128(reinterpret_cast<const __m128i*>(payload));
                if ((g_dedupValidMask & bit) &&
                    _mm_movemask_epi8(_mm_cmpeq_epi32(cur, _mm_load_si128(c))) == 0xFFFF) {
                    if constexpr (Profile) ++localConstSkipped;
                    break;
                }
                _mm_store_si128(c, cur);
                g_dedupValidMask |= bit;
            }
            const float* v = reinterpret_cast<const float*>(payload);
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), v, 1);
                if constexpr (Profile) ++localConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), v, 1);
                if constexpr (Profile) ++localConstWrites;
            }
            break;
        }
        case HolderKind::Vec3: {
            const uint32_t* d = reinterpret_cast<const uint32_t*>(payload);
            const uint8_t tag = op.u.val.dedupTag;
            alignas(16) float tmp[4];
            if (tag != 0) {
                const uint32_t bit = 1u << tag;
                __m128i* c = reinterpret_cast<__m128i*>(g_dedupVal[tag]);
                const __m128i cur = _mm_set_epi32(0, static_cast<int>(d[2]),
                                                  static_cast<int>(d[1]), static_cast<int>(d[0]));
                if ((g_dedupValidMask & bit) &&
                    _mm_movemask_epi8(_mm_cmpeq_epi32(cur, _mm_load_si128(c))) == 0xFFFF) {
                    if constexpr (Profile) ++localConstSkipped;
                    break;
                }
                _mm_store_si128(c, cur);
                g_dedupValidMask |= bit;
                _mm_store_ps(tmp, _mm_castsi128_ps(cur));
            } else {
                const float* v = reinterpret_cast<const float*>(payload);
                _mm_store_ps(tmp, _mm_set_ps(0.0f, v[2], v[1], v[0]));
            }
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), tmp, 1);
                if constexpr (Profile) ++localConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                if constexpr (Profile) ++localConstWrites;
            }
            break;
        }
        case HolderKind::Vec2: {
            const uint32_t* d = reinterpret_cast<const uint32_t*>(payload);
            const uint8_t tag = op.u.val.dedupTag;
            alignas(16) float tmp[4];
            if (tag != 0) {
                const uint32_t bit = 1u << tag;
                __m128i* c = reinterpret_cast<__m128i*>(g_dedupVal[tag]);
                const __m128i cur = _mm_set_epi32(0, 0, static_cast<int>(d[1]), static_cast<int>(d[0]));
                if ((g_dedupValidMask & bit) &&
                    _mm_movemask_epi8(_mm_cmpeq_epi32(cur, _mm_load_si128(c))) == 0xFFFF) {
                    if constexpr (Profile) ++localConstSkipped;
                    break;
                }
                _mm_store_si128(c, cur);
                g_dedupValidMask |= bit;
                _mm_store_ps(tmp, _mm_castsi128_ps(cur));
            } else {
                const float* v = reinterpret_cast<const float*>(payload);
                _mm_store_ps(tmp, _mm_set_ps(0.0f, 0.0f, v[1], v[0]));
            }
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), tmp, 1);
                if constexpr (Profile) ++localConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                if constexpr (Profile) ++localConstWrites;
            }
            break;
        }
        case HolderKind::Float:
        case HolderKind::FloatSplat: {
            const uint32_t bits = *reinterpret_cast<const uint32_t*>(payload);
            const uint8_t tag = op.u.val.dedupTag;
            if (tag != 0) {
                const uint32_t bit = 1u << tag;
                uint32_t* c = g_dedupVal[tag];
                if ((g_dedupValidMask & bit) && c[0] == bits) {
                    if constexpr (Profile) ++localConstSkipped;
                    break;
                }
                c[0] = bits;
                g_dedupValidMask |= bit;
            }
            const float f = *reinterpret_cast<const float*>(payload);
            alignas(16) float tmp[4] = {f, f, f, f};
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), tmp, 1);
                if constexpr (Profile) ++localConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                if constexpr (Profile) ++localConstWrites;
            }
            break;
        }
        case HolderKind::Texture: {
            IDirect3DBaseTexture9* tex = *reinterpret_cast<IDirect3DBaseTexture9* const*>(payload);
            bindCachedTexture<Profile>(dev, static_cast<uint32_t>(op.u.samplerStage), tex, localTexWrites, localTexSkipped);
            break;
        }
        case HolderKind::EngineTexture: {
            const uint8_t* engTex = *reinterpret_cast<const uint8_t* const*>(payload);
            if (!engTex) break; // Matches retail raApplyEngineTexture: no-op on null EngineTexture*
            IDirect3DBaseTexture9* tex = *reinterpret_cast<IDirect3DBaseTexture9* const*>(engTex + kEngineTex_BaseTexOff);
            bindCachedTexture<Profile>(dev, static_cast<uint32_t>(op.u.samplerStage), tex, localTexWrites, localTexSkipped);
            break;
        }
        case HolderKind::LightRecordPtr: {
            const float* f = *reinterpret_cast<const float* const*>(payload);
            if (!f || (op.vsReg < 0 && op.psReg < 0)) break;
            uint32_t maxRegs = 0;
            if (op.vsReg >= 0 && op.vsCount > maxRegs) maxRegs = op.vsCount;
            if (op.psReg >= 0 && op.psCount > maxRegs) maxRegs = op.psCount;
            if (maxRegs > 5u) maxRegs = 5u;
            if (maxRegs == 0u) break;
            const uint32_t nFloats = kLightFloats[maxRegs];
            if (g_lastDirectLightsRegs >= maxRegs &&
                equalLightFloats(g_lastDirectLights, f, nFloats)) {
                if constexpr (Profile) ++localConstSkipped;
                break;
            }
            copyLightFloats(g_lastDirectLights, f, nFloats);
            g_lastDirectLightsRegs = static_cast<uint8_t>(maxRegs);
            alignas(16) float regs[5][4];
            regs[0][0] = f[0]; regs[0][1] = f[1]; regs[0][2] = f[2]; regs[0][3] = 0.0f; // pos
            if (maxRegs >= 2u) {
                regs[1][0] = f[3]; regs[1][1] = f[4]; regs[1][2] = f[5]; regs[1][3] = 0.0f; // dir
            }
            if (maxRegs >= 3u) {
                regs[2][0] = f[6]; regs[2][1] = f[7]; regs[2][2] = f[8]; regs[2][3] = f[9]; // color
            }
            if (maxRegs >= 4u) {
                regs[3][0] = f[10]; regs[3][1] = f[11]; regs[3][2] = f[12]; regs[3][3] = f[13]; // specularColor
            }
            if (maxRegs >= 5u) {
                regs[4][0] = f[14]; regs[4][1] = 0.0f; regs[4][2] = 0.0f; regs[4][3] = 0.0f; // attenuation
            }
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), &regs[0][0], op.vsCount);
                if constexpr (Profile) ++localConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), &regs[0][0], op.psCount);
                if constexpr (Profile) ++localConstWrites;
            }
            break;
        }
        case HolderKind::EffectFallback: {
            executeFallbackOp(effect, op, metas, holder);
            break;
        }
        default:
            break;
        }
    }

    if constexpr (Profile) {
        g_statConstWrites += localConstWrites;
        g_statConstSkipped += localConstSkipped;
        g_statTexWrites += localTexWrites;
        g_statTexSkipped += localTexSkipped;
    }
}

void executeDirectOps(IDirect3DDevice9* dev,
                      ID3DXEffect* effect,
                      RenderQueueEntryRaw* entry,
                      const DirectOp* ops,
                      uint32_t opCount,
                      const DirectOpMeta* metas,
                      uint8_t* globalConstBlk,
                      bool hasBytesOp) {
    if (__builtin_expect(!g_profileEnabled, 1)) {
        executeDirectOpsImpl<false>(dev, effect, entry, ops, opCount, metas, globalConstBlk, hasBytesOp);
    } else {
        executeDirectOpsImpl<true>(dev, effect, entry, ops, opCount, metas, globalConstBlk, hasBytesOp);
    }
}

void executeSmWorldPsFixup(IDirect3DDevice9* dev,
                           RenderQueueEntryRaw* entry,
                           const InstStmWorldPsFixup& fx,
                           uint8_t* globalConstBlk) {
    if (!g_smWorldPsUploaded) {
        alignas(16) static constexpr float kIdentity4x3[12] = {
            1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 1.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 1.0f, 0.0f
        };
        dev->SetPixelShaderConstantF(static_cast<UINT>(fx.worldPsReg), kIdentity4x3, fx.worldPsCount);
        if (g_profileEnabled) ++g_statConstWrites;
        g_smWorldPsUploaded = true;
    } else {
        if (g_profileEnabled) ++g_statConstSkipped;
    }

    uint8_t* blocks[5];
    fillEntryBlocks(blocks, entry, globalConstBlk);
    uint8_t* wBlk = blocks[fx.worldBlockIdx];
    uint8_t* lBlk = blocks[fx.lightsBlockIdx];
    if (!wBlk || !lBlk) return;

    const float* f = *reinterpret_cast<const float* const*>(lBlk + fx.lightsByteOffset + 4);
    if (!f) return;

    const float* m = reinterpret_cast<const float*>(wBlk + fx.worldByteOffset + 4);
    const float dx = f[3], dy = f[4], dz = f[5];
    float wx, wy, wz;
    if (fx.worldPsTranspose) {
        wx = dx * m[0] + dy * m[4] + dz * m[8];
        wy = dx * m[1] + dy * m[5] + dz * m[9];
        wz = dx * m[2] + dy * m[6] + dz * m[10];
    } else {
        wx = dx * m[0] + dy * m[1] + dz * m[2];
        wy = dx * m[4] + dy * m[5] + dz * m[6];
        wz = dx * m[8] + dy * m[9] + dz * m[10];
    }

    const uint32_t keyDwords = (fx.lightsPsCount >= 5u) ? 9u
                             : (fx.lightsPsCount >= 4u) ? 8u : 4u;
    bool same = false;
    if (g_smLightsPsUploaded) {
        const float ex = wx - g_smLastWorldDir[0];
        const float ey = wy - g_smLastWorldDir[1];
        const float ez = wz - g_smLastWorldDir[2];
        constexpr float kDirEps = 2e-5f;
        if (ex >= -kDirEps && ex <= kDirEps &&
            ey >= -kDirEps && ey <= kDirEps &&
            ez >= -kDirEps && ez <= kDirEps) {
            uint32_t diff = 0u;
            for (uint32_t i = 0; i < keyDwords; ++i) {
                uint32_t cur;
                std::memcpy(&cur, f + 6 + i, 4);
                diff |= (cur ^ g_smLastLightKey[i]);
            }
            same = (diff == 0u);
        }
    }

    if (same) {
        if (g_profileEnabled) ++g_statConstSkipped;
        return;
    }

    alignas(16) float lregs[5][4] = {};
    lregs[1][0] = wx;   lregs[1][1] = wy;   lregs[1][2] = wz;   lregs[1][3] = 0.0f;
    lregs[2][0] = f[6]; lregs[2][1] = f[7]; lregs[2][2] = f[8]; lregs[2][3] = f[9];
    if (fx.lightsPsCount >= 4u) {
        lregs[3][0] = f[10]; lregs[3][1] = f[11]; lregs[3][2] = f[12]; lregs[3][3] = f[13];
    }
    if (fx.lightsPsCount >= 5u) {
        lregs[4][0] = f[14];
    }
    dev->SetPixelShaderConstantF(static_cast<UINT>(fx.lightsPsReg), &lregs[0][0], fx.lightsPsCount);
    if (g_profileEnabled) ++g_statConstWrites;

    g_smLastWorldDir[0] = wx;
    g_smLastWorldDir[1] = wy;
    g_smLastWorldDir[2] = wz;
    for (uint32_t i = 0; i < keyDwords; ++i) {
        std::memcpy(&g_smLastLightKey[i], f + 6 + i, 4);
    }
    g_smLightsPsUploaded = true;
    g_lastDirectLightsRegs = 0;
}

} // namespace propti::ra
