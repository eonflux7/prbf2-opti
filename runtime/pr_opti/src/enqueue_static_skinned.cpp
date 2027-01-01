#include "enqueue_internal.h"
#include "lod_fade_opt.h"

#include <algorithm>

namespace propti::enq {

KnownShaderMap g_knownStaticShaders;
KnownShaderMap g_knownSkinnedShaders;

namespace {

struct EnqueueWorkCtx {
    const FrameSnapshot* snap;
    uint8_t* const* staticMeshes;
    uint32_t staticCount;
    const SkinnedWorkItem* skinnedMeshes;
    uint32_t skinnedCount;
    uint32_t skGrain;
    uint32_t skChunks;
    uint32_t stGrain;
    uint32_t basePoolSlot;
    uint32_t skStride;
    uint32_t stStride;
    uint32_t stBaseOffset;
    uint32_t poolCap;
    float skmLodScale84C;
    float skmLodScale8B8;
    float skmInvZoom;
    bool allowDirectShaderLookup;
    std::atomic<uint32_t> overflowPoolSlot{0};
};

inline bool claimDeterministicPoolSlot(uint32_t& chunkCur, uint32_t chunkEnd,
                                       std::atomic<uint32_t>& overflowPoolSlot,
                                       uint32_t poolCap, uint32_t& outSlot) noexcept {
    if (chunkCur < chunkEnd) {
        outSlot = chunkCur++;
        return true;
    }
    const uint32_t s = overflowPoolSlot.fetch_add(1u, std::memory_order_relaxed);
    if (s < poolCap) {
        outSlot = s;
        return true;
    }
    return false;
}

inline void storeZeroMat4(float out[16]) noexcept {
    const __m128 z = _mm_setzero_ps();
    _mm_storeu_ps(&out[0], z);
    _mm_storeu_ps(&out[4], z);
    _mm_storeu_ps(&out[8], z);
    _mm_storeu_ps(&out[12], z);
}

inline void storeIdentityMat4(float out[16]) noexcept {
    _mm_storeu_ps(&out[0], _mm_set_ps(0.0f, 0.0f, 0.0f, 1.0f));
    _mm_storeu_ps(&out[4], _mm_set_ps(0.0f, 0.0f, 1.0f, 0.0f));
    _mm_storeu_ps(&out[8], _mm_set_ps(0.0f, 1.0f, 0.0f, 0.0f));
    _mm_storeu_ps(&out[12], _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f));
}

// Fast 3x3 orthonormal rigid inverse (matches retail Mat4::fullInvert to < 1e-3 tolerance);
// falls back to g_mat4FullInvert for any scaled, sheared, or projective transform.
inline void invertRigidOrFull(const Mat4* src, Mat4* dst) {
    const float* m = src->m;
    if (m[3] == 0.0f && m[7] == 0.0f && m[11] == 0.0f && m[15] == 1.0f) {
        const float l0 = m[0] * m[0] + m[1] * m[1] + m[2]  * m[2];
        const float l1 = m[4] * m[4] + m[5] * m[5] + m[6]  * m[6];
        const float l2 = m[8] * m[8] + m[9] * m[9] + m[10] * m[10];
        const float d01 = m[0] * m[4] + m[1] * m[5] + m[2]  * m[6];
        const float d02 = m[0] * m[8] + m[1] * m[9] + m[2]  * m[10];
        const float d12 = m[4] * m[8] + m[5] * m[9] + m[6]  * m[10];
        if (std::fabs(l0 - 1.0f) < 1e-4f &&
            std::fabs(l1 - 1.0f) < 1e-4f &&
            std::fabs(l2 - 1.0f) < 1e-4f &&
            std::fabs(d01) < 1e-4f &&
            std::fabs(d02) < 1e-4f &&
            std::fabs(d12) < 1e-4f) {
            float* o = dst->m;
            o[0]  = m[0]; o[1]  = m[4]; o[2]  = m[8];  o[3]  = 0.0f;
            o[4]  = m[1]; o[5]  = m[5]; o[6]  = m[9];  o[7]  = 0.0f;
            o[8]  = m[2]; o[9]  = m[6]; o[10] = m[10]; o[11] = 0.0f;
            const float tx = m[12];
            const float ty = m[13];
            const float tz = m[14];
            o[12] = -(tx * m[0] + ty * m[1] + tz * m[2]);
            o[13] = -(tx * m[4] + ty * m[5] + tz * m[6]);
            o[14] = -(tx * m[8] + ty * m[9] + tz * m[10]);
            o[15] = 1.0f;
            return;
        }
    }
    g_mat4FullInvert(src, dst);
}

// Inline SkinnedMesh::updateLod matching retail RendDX9+0x1A7660.
inline void inlineSkinnedUpdateLod(uint8_t* skm, float distance, uint32_t frameOrdinal,
                                   float invZoom, float r84c, float r8b8) {
    if (cfieldAt<uint32_t>(skm, 0x350) == frameOrdinal) return;
    if (cfieldAt<uint8_t>(skm, 0x44) != 0) {
        fieldAt<uint32_t>(skm, 0x350) = frameOrdinal;
        return;
    }
    if (cfieldAt<uint32_t>(skm, 0x340) != 0xBF800000u) {
        g_skinnedUpdateLod(skm);
        return;
    }
    const uint8_t* skTmpl = cfieldAt<const uint8_t*>(skm, 0x58);
    if (!skTmpl) {
        g_skinnedUpdateLod(skm);
        return;
    }
    const uint32_t gIdx = cfieldAt<uint32_t>(skm, 0x3C);
    const uint8_t* geomsBase = cfieldAt<const uint8_t*>(skTmpl, 0xE0);
    const uint8_t* geomsLast = cfieldAt<const uint8_t*>(skTmpl, 0xE4);
    const size_t geomCount = (geomsBase && geomsLast > geomsBase)
        ? static_cast<size_t>(geomsLast - geomsBase) / 32u : 0u;
    if (gIdx >= geomCount) {
        g_skinnedUpdateLod(skm);
        return;
    }
    const uint8_t* gEntry = geomsBase + (gIdx << 5);
    const uint8_t* lod0 = cfieldAt<const uint8_t*>(gEntry, 0x04);
    const uint8_t* lodsEnd = cfieldAt<const uint8_t*>(gEntry, 0x08);
    if (!lod0 || lodsEnd <= lod0 || cfieldAt<uint8_t>(lod0, 0x20) != 0) {
        g_skinnedUpdateLod(skm);
        return;
    }

    fieldAt<uint32_t>(skm, 0x350) = frameOrdinal;
    const float lodDist = invZoom * distance - cfieldAt<float>(lod0, 0x1C);
    const auto* switchDists = reinterpret_cast<const VC71Vector<float>*>(gEntry + 0x10);
    const uint32_t count = (switchDists->first && switchDists->last > switchDists->first)
        ? static_cast<uint32_t>(switchDists->last - switchDists->first) : 0u;

    uint32_t selected = 0u;
    const float* dists = switchDists->first;
    for (uint32_t i = 0u; i < count; ++i) {
        const float thresh = (dists[i] * r84c) * r8b8;
        if (thresh < lodDist) {
            selected = i + 1u;
        }
    }

    if (selected != cfieldAt<uint32_t>(skm, 0x40)) {
        const uint8_t* geomMatsBase = cfieldAt<const uint8_t*>(skTmpl, 0xD0);
        if (!geomMatsBase) {
            fieldAt<uint32_t>(skm, 0x350) = frameOrdinal - 1u;
            g_skinnedUpdateLod(skm);
            return;
        }
        fieldAt<uint32_t>(skm, 0x40) = selected;
        fieldAt<const uint8_t*>(skm, 0x34) = lod0 + selected * 0x84u; // (32 + 1) * 4
        fieldAt<const uint8_t*>(skm, 0x38) =
            cfieldAt<const uint8_t*>(geomMatsBase + (gIdx << 4), 0x04) + (selected << 4);
    }
}

// Inline SSE SkinnedMesh::updateBones matching retail RendDX9+0x1A7850.
// BoneMap entry layout: { uint32_t boneIdx; Mat4 invBindMat; } (stride 0x44).
inline void inlineSkinnedUpdateBones(uint8_t* skm, uint32_t frameOrdinal) {
    if (cfieldAt<uint32_t>(skm, 0x34C) == frameOrdinal) return;

    const auto* matVec = cfieldAt<const VC71Vector<uint8_t>*>(skm, 0x38);
    const uint8_t* lodRec = cfieldAt<const uint8_t*>(skm, 0x34);
    const uint8_t* skeleton = cfieldAt<const uint8_t*>(skm, 0x174);
    if (!matVec || !matVec->first || matVec->last < matVec->first || !lodRec || !skeleton) {
        g_skinnedUpdateBones(skm);
        return;
    }

    const uint32_t matCount = static_cast<uint32_t>(
        static_cast<size_t>(matVec->last - matVec->first) / kSkinnedMeshMaterialSize);
    if (matCount > 4u) {
        g_skinnedUpdateBones(skm);
        return;
    }

    constexpr uint32_t kBoneEntryStride = 0x44u;
    constexpr uint32_t kMaxPaletteBones = 26u; // 0x68 / sizeof(Mat4*)
    // Pre-validate every material's bone map before mutating frame stamp or palette slots.
    for (uint32_t i = 0u; i < matCount; ++i) {
        const uint8_t* begin = cfieldAt<const uint8_t*>(lodRec, 0x44u + (i << 4));
        const uint8_t* end   = cfieldAt<const uint8_t*>(lodRec, 0x48u + (i << 4));
        if (end < begin) {
            g_skinnedUpdateBones(skm);
            return;
        }
        const size_t span = static_cast<size_t>(end - begin);
        if ((span % kBoneEntryStride) != 0u || (span / kBoneEntryStride) > kMaxPaletteBones) {
            g_skinnedUpdateBones(skm);
            return;
        }
        auto** dstPtrs = reinterpret_cast<Mat4**>(skm + 0x180 + i * 0x68u);
        const uint32_t count = static_cast<uint32_t>(span / kBoneEntryStride);
        for (uint32_t b = 0u; b < count; ++b) {
            if (!dstPtrs[b]) {
                g_skinnedUpdateBones(skm);
                return;
            }
        }
        if (count == 0u && i == 0u && !dstPtrs[0]) {
            g_skinnedUpdateBones(skm);
            return;
        }
    }

    fieldAt<uint32_t>(skm, 0x34C) = frameOrdinal;
    const uint32_t sentinel = cfieldAt<uint32_t>(skm, 0x17C);

    for (uint32_t i = 0u; i < matCount; ++i) {
        const uint8_t* begin = cfieldAt<const uint8_t*>(lodRec, 0x44u + (i << 4));
        const uint8_t* end   = cfieldAt<const uint8_t*>(lodRec, 0x48u + (i << 4));
        auto** dstPtrs = reinterpret_cast<Mat4**>(skm + 0x180 + i * 0x68u);
        uint32_t boneCount = 0u;

        for (const uint8_t* entry = begin; entry != end; entry += kBoneEntryStride) {
            const uint32_t boneIdx = *reinterpret_cast<const uint32_t*>(entry);
            Mat4* dst = dstPtrs[boneCount];
            if (boneIdx == sentinel) {
                storeZeroMat4(dst->m);
            } else {
                const float* invBind = reinterpret_cast<const float*>(entry + 4u);
                const float* skelMat = reinterpret_cast<const float*>(skeleton + (boneIdx << 6));
                mat4FullMult(dst->m, invBind, skelMat);
            }
            ++boneCount;
        }

        if (boneCount == 0u && i == 0u) {
            storeIdentityMat4(dstPtrs[0]->m);
            boneCount = 1u;
        }
        fieldAt<uint32_t>(skm, 0x320u + i * 4u) = boneCount;
    }
}

inline void swapD3DTextureMainThread(void*& slot, void* incoming) {
    if (slot == incoming) return;
    if (slot) {
        reinterpret_cast<FnComRelease>(vtblOf(slot)[2])(slot);
    }
    slot = incoming;
    if (incoming) {
        reinterpret_cast<FnComAddRef>(vtblOf(incoming)[1])(incoming);
    }
}

void processStaticMeshOnWorker(uint8_t* sm, const FrameSnapshot& snap, WorkerScratch& scratch,
                               uint32_t& chunkCur, uint32_t chunkEnd,
                               std::atomic<uint32_t>& overflowPoolSlot, uint32_t poolCap,
                               bool allowDirectShaderLookup) {
    if (!isStaticMeshEligibleForFastPath(sm, snap, /*allowVirtualOwnerCheck=*/false,
                                         &scratch.dynLightKeptFast, &scratch.dynLightHitFb)) {
        scratch.fallbackStatic.push_back(sm);
        return;
    }

    const float transparency = cfieldAt<float>(sm, 0x1E8);
    if (transparency < 0.0000099999997f) return;

    uint8_t* tmpl = fieldAt<uint8_t*>(sm, 0x280);
    if (!tmpl || !cfieldAt<void*>(tmpl, 0x154)) return;

    const Mat4* transform = cfieldAt<const Mat4*>(sm, 0x284);
    if (!transform) return;

    // 1. Camera distance
    const float dx = snap.camMat.m[12] - transform->m[12];
    const float dy = snap.camMat.m[13] - transform->m[13];
    const float dz = snap.camMat.m[14] - transform->m[14];
    const float distance = std::sqrt(dz * dz + dy * dy + dx * dx);
    fieldAt<float>(sm, 0x288) = distance;
    fieldAt<float>(sm, 0x258) = distance; // op.tail220 (+0x38 + 0x220)

    // Smooth cull-distance fade-in: if a distant StaticMesh newly appeared this frame,
    // send it to main-thread fallback so tryDrawSmoothStaticMesh can start a 0%->100% fade.
    if (__builtin_expect(lodfade::shouldCheckCullFadeIn(), 0) && distance >= 45.0f) {
        const uint32_t lastDrawn = cfieldAt<uint32_t>(sm, 0x20);
        if (lastDrawn == 0u || snap.frameOrdinal <= lastDrawn || (snap.frameOrdinal - lastDrawn) > 8u) {
            scratch.fallbackStatic.push_back(sm);
            return;
        }
    }

    // 2. LOD selection (identical math to StaticMesh::drawVanilla)
    const uint32_t geomIdx = cfieldAt<uint32_t>(sm, 0x314);
    const uint32_t curLod  = cfieldAt<uint32_t>(sm, 0x318);
    const uint8_t lodExplicit = cfieldAt<uint8_t>(sm, 0x357);

    if (!lodExplicit) {
        const float* radii = cfieldAt<const float*>(sm, 0x360);
        const uint32_t* lodCounts = cfieldAt<const uint32_t*>(sm, 0x370);
        const StaticMeshGeomRaw* geoms = cfieldAt<const StaticMeshGeomRaw*>(tmpl, 0xE0);
        const StaticMeshGeomRaw* geomsEnd = cfieldAt<const StaticMeshGeomRaw*>(tmpl, 0xE4);
        if (!radii || !lodCounts || !geoms || geomsEnd <= geoms ||
            geomIdx >= static_cast<uint32_t>(geomsEnd - geoms)) {
            scratch.fallbackStatic.push_back(sm);
            return;
        }
        const float radius = radii[geomIdx];
        const float lodDistance = snap.invZoom * distance - radius;

        int selected = 0;
        int i = static_cast<int>(lodCounts[geomIdx]) - 1;
        if (i >= 0) {
            const float* switchDistances = geoms[geomIdx].lodDistances.first;
            const float* switchEnd = geoms[geomIdx].lodDistances.last;
            if (!switchDistances || static_cast<int>(switchEnd - switchDistances) <= i) {
                scratch.fallbackStatic.push_back(sm);
                return;
            }
            const float scale = snap.lodScale;
            for (; i >= 0; --i) {
                if (scale * switchDistances[i] < lodDistance) {
                    selected = i + 1;
                    break;
                }
            }
        }

        uint32_t shaderLod = 0;
        if (snap.shaderLodEnabled) {
            for (int b = 3; b >= 0; --b) {
                if (lodDistance > snap.shaderLodThresholds[b]) {
                    shaderLod = static_cast<uint32_t>(b + 1);
                    break;
                }
            }
        }
        fieldAt<uint32_t>(sm, 0x320) = shaderLod;

        if (selected != static_cast<int>(curLod) || (snap.smrForceLod0 && curLod != 0)) {
            scratch.fallbackStatic.push_back(sm);
            return;
        }
    }

    // 3. Inverse transform (rare dirty refresh)
    if (cfieldAt<uint8_t>(sm, 0x358)) {
        g_mat4FullInvert(transform, reinterpret_cast<Mat4*>(sm + 0x290));
        fieldAt<uint8_t>(sm, 0x358) = 0;
    }

    // 4. Update RaObjectParameters (pure per-instance writes, camera-relative double WVP)
    mat4CamRelWvpD(reinterpret_cast<float*>(sm + 0xCC), transform->m, snap);
    std::memcpy(sm + 0x44, transform->m, 64);

    const float* invM = reinterpret_cast<const float*>(sm + 0x290);
    float camObj[3];
    computeCamPosObjectSpace(invM, snap.dupCamPosD, camObj);
    fieldAt<float>(sm, 0x1F0) = camObj[0];
    fieldAt<float>(sm, 0x1F4) = camObj[1];
    fieldAt<float>(sm, 0x1F8) = camObj[2];
    fieldAt<float>(sm, 0x1FC) = 1.0f;

    fieldAt<float>(sm, 0x24C) = invM[4];
    fieldAt<float>(sm, 0x250) = invM[5];
    fieldAt<float>(sm, 0x254) = invM[6];

    bool casterThisFrame = false;
    const uint8_t* casterRec = cfieldAt<const uint8_t*>(sm, 0x34C);
    if (casterRec) {
        if (cfieldAt<uint32_t>(sm, 0x350) == snap.frameOrdinal) {
            casterThisFrame = true;
        }
    }
    fieldAt<uint8_t>(sm, 0x355) = casterThisFrame ? 1u : 0u;
    if (casterThisFrame) {
        mat4FullMult(reinterpret_cast<float*>(sm + 0x110), transform->m,
                     reinterpret_cast<const float*>(casterRec + 0x2F8));
        mat4FullMult(reinterpret_cast<float*>(sm + 0x198), transform->m,
                     reinterpret_cast<const float*>(casterRec + 0x3B8));
    }

    // 5. Clear point-light vector (visibleLights guaranteed empty for fast path)
    auto& lightVec = fieldAt<VC71Vector<void*>>(sm, 0x2D0);
    lightVec.last = lightVec.first;
    fieldAt<uint8_t>(sm, 0x354) = 0;

    // 6. Sun direction in object space
    float sunDir[3] = {0.0f, 0.0f, 0.0f};
    if (snap.hasSkyLight) {
        transformDirByInvMat(invM, snap.skyLightDir, sunDir);
    }

    // 7. Quality mask & material loop
    const uint32_t maxMaskIdx = (snap.qualityMasksCount > 0u) ? (snap.qualityMasksCount - 1u) : 0u;
    uint32_t maskIndex = snap.raPath;
    if (snap.useLodAsQuality) {
        maskIndex = (curLod > maxMaskIdx) ? maxMaskIdx : curLod;
    } else if (snap.shaderLodEnabled && cfieldAt<uint32_t>(sm, 0x320) > maskIndex) {
        maskIndex = cfieldAt<uint32_t>(sm, 0x320);
    }
    if (maskIndex > maxMaskIdx) maskIndex = maxMaskIdx;
    const uint32_t qualityMask = (snap.qualityMasksFirst && snap.qualityMasksCount > 0u)
        ? snap.qualityMasksFirst[maskIndex]
        : 0u;

    const auto* matVec = cfieldAt<const VC71Vector<uint8_t>*>(sm, 0x310);
    if (!matVec || !matVec->first || matVec->last <= matVec->first) {
        fieldAt<uint32_t>(sm, 0x20) = snap.frameOrdinal;
        return;
    }

    const size_t byteSpan = static_cast<size_t>(matVec->last - matVec->first);
    const uint32_t matCount = fastStaticMatCount(byteSpan);

    const bool transparent = transparency < 1.0f;
    const bool isVegetation = cfieldAt<uint8_t>(tmpl, 0x29E) != 0;
    const bool noLightmap = cfieldAt<uint8_t>(sm, 0x35A) != 0;
    const EngineTextureRaw* lightmapTex = cfieldAt<const EngineTextureRaw*>(sm, 0x26C);
    const bool tmplFinished = cfieldAt<uint8_t>(tmpl, 0x185) != 0;
    const bool canUseLightmap = !noLightmap && tmplFinished && snap.qualityUsesLightmaps &&
                                lightmapTex != nullptr &&
                                static_cast<int32_t>(curLod) <= snap.smrMaxLightmapLod;

    const uint32_t geomFlags = cfieldAt<uint32_t>(sm, 0x32C);
    const bool clearBit8 = (geomFlags & 1u) != 0;

    Plane3 localPlanes[6];
    uint8_t localPlaneSign[6];
    if (snap.smrCullMaterials && matCount > 1u) {
        const float* wm = transform->m;
        for (int p = 0; p < 6; ++p) {
            const Plane3& pl = snap.frustum.planes[p];
            const float lx = wm[0] * pl.nx + wm[1] * pl.ny + wm[2]  * pl.nz;
            const float ly = wm[4] * pl.nx + wm[5] * pl.ny + wm[6]  * pl.nz;
            const float lz = wm[8] * pl.nx + wm[9] * pl.ny + wm[10] * pl.nz;
            const float ld = wm[12] * pl.nx + wm[13] * pl.ny + wm[14] * pl.nz + pl.d;
            localPlanes[p] = {lx, ly, lz, ld};
            localPlaneSign[p] = static_cast<uint8_t>(
                (lx >= 0.0f ? 1u : 0u) | (ly >= 0.0f ? 2u : 0u) | (lz >= 0.0f ? 4u : 0u));
        }
    }

    const size_t itemsMark = scratch.items.size();
    const uint32_t chunkCurMark = chunkCur;
    for (uint32_t i = 0; i < matCount; ++i) {
        uint8_t* mat = matVec->first + i * kStaticMeshMaterialSize;

        if (snap.smrCullMaterials) {
            const auto& bounds = cfieldAt<LocalBoundingBoxRaw>(mat, 0x198);
            bool outside = false;
            if (matCount > 1u) {
                for (int p = 0; p < 6; ++p) {
                    const Plane3& lp = localPlanes[p];
                    const uint8_t s = localPlaneSign[p];
                    const float px = (s & 1u) ? bounds.minPt.x : bounds.maxPt.x;
                    const float py = (s & 2u) ? bounds.minPt.y : bounds.maxPt.y;
                    const float pz = (s & 4u) ? bounds.minPt.z : bounds.maxPt.z;
                    if ((px * lp.nx + py * lp.ny + pz * lp.nz + lp.d) > 0.0f) {
                        outside = true;
                        break;
                    }
                }
            } else {
                outside = obbOutsideFrustum(bounds, *transform, snap.frustum.planes);
            }
            if (outside) {
                ++scratch.culledMaterials;
                continue;
            }
        }

        // Only update current material index after surviving frustum cull.
        fieldAt<uint32_t>(sm, 0x31C) = i;

        const uint8_t* shaderMat = cfieldAt<const uint8_t*>(mat, 0x28);
        if (!shaderMat) {
            scratch.items.resize(itemsMark);
            chunkCur = chunkCurMark;
            scratch.fallbackStatic.push_back(sm);
            return;
        }
        const uint32_t combo = cfieldAt<uint32_t>(shaderMat, 0x24);
        if (combo >= 64u) {
            scratch.items.resize(itemsMark);
            chunkCur = chunkCurMark;
            scratch.fallbackStatic.push_back(sm);
            return;
        }
        uint32_t bits = g_shaderComboFlags[combo];
        if (clearBit8) bits &= ~8u;
        if (canUseLightmap) bits |= 1u;
        if (casterThisFrame) bits |= 0x200u;
        if (cfieldAt<uint32_t>(mat, 0x17C) == 2u) bits |= 0x800u;

        const bool isTree = isVegetation && (cfieldAt<uint8_t>(mat, 0x1EC) != 0);
        uint32_t shaderKey;
        if (!isVegetation) {
            shaderKey = qualityMask & bits;
        } else if (isTree) {
            shaderKey = qualityMask & (casterThisFrame ? 0xF0000200u : 0xF0000000u);
        } else {
            uint32_t key = casterThisFrame ? 0x200u : 0u;
            key |= (bits & 4u) ? 0xF9000000u : 0xFA000000u;
            shaderKey = qualityMask & key;
        }

        void* shader = nullptr;
        if (!scratch.tryLookupStaticShader(shaderKey, allowDirectShaderLookup, shader)) {
            scratch.items.resize(itemsMark);
            chunkCur = chunkCurMark;
            scratch.fallbackStatic.push_back(sm);
            return;
        }

        void* queue = transparent ? snap.transparencyQueue : (shader ? cfieldAt<void*>(shader, 0x04) : nullptr);
        if (!queue) continue;

        uint32_t slot = 0u;
        if (!claimDeterministicPoolSlot(chunkCur, chunkEnd, overflowPoolSlot, poolCap, slot)) {
            scratch.items.resize(itemsMark);
            chunkCur = chunkCurMark;
            scratch.fallbackStatic.push_back(sm);
            return;
        }
        uint8_t* entry = snap.poolEntries[slot];
        fieldAt<uint32_t>(entry, 0x114) = 0;
        fieldAt<uint32_t>(entry, 0x13C) = 0;
        fieldAt<void*>(entry, 0x000) = mat;
        fieldAt<void*>(entry, 0x004) = mat + 0x2C;
        fieldAt<void*>(entry, 0x118) = sm + 0x38;

        auto* sun = fieldAt<RaLightRecordRaw*>(entry, 0x128);
        sun->scaled24 = 0.0f;
        sun->direction[0] = sunDir[0];
        sun->direction[1] = sunDir[1];
        sun->direction[2] = sunDir[2];

        if (!isVegetation) {
            sun->color[0] = snap.staticSunColor.x;
            sun->color[1] = snap.staticSunColor.y;
            sun->color[2] = snap.staticSunColor.z;
        } else if (isTree) {
            const float f = cfieldAt<float>(sm, 0x25C);
            sun->color[0] = (f * snap.treeSunColor.x) * f;
            sun->color[1] = (f * snap.treeSunColor.y) * f;
            sun->color[2] = (f * snap.treeSunColor.z) * f;

            float* ogAmb = reinterpret_cast<float*>(entry + 0x58);
            ogAmb[0] = f * snap.treeAmbientColor.x;
            ogAmb[1] = f * snap.treeAmbientColor.y;
            ogAmb[2] = f * snap.treeAmbientColor.z;
            ogAmb[3] = 1.0f;

            fieldAt<float>(sm, 0x204) = snap.globalWindSpeed;
        } else {
            const float f = cfieldAt<float>(sm, 0x25C);
            const float f2 = f * f;
            sun->color[0] = snap.staticSunColor.x * f2;
            sun->color[1] = snap.staticSunColor.y * f2;
            sun->color[2] = snap.staticSunColor.z * f2;

            float* ogAmb = reinterpret_cast<float*>(entry + 0x58);
            ogAmb[0] = f * snap.staticSkyColor.x;
            ogAmb[1] = f * snap.staticSkyColor.y;
            ogAmb[2] = f * snap.staticSkyColor.z;
            ogAmb[3] = 1.0f;
        }

        void* desiredLm = nullptr;
        if (lightmapTex && (bits & 1u) != 0) {
            desiredLm = lightmapTex->baseTexture;
            float* lmOff = reinterpret_cast<float*>(entry + 0x38);
            lmOff[0] = cfieldAt<float>(sm, 0x270);
            lmOff[1] = cfieldAt<float>(sm, 0x274);
            lmOff[2] = cfieldAt<float>(sm, 0x278);
            lmOff[3] = cfieldAt<float>(sm, 0x27C);
        }

        fieldAt<void*>(entry, 0x138) = shader;
        scratch.items.push_back(PendingQueueItem{queue, entry, desiredLm});
    }

    fieldAt<uint32_t>(sm, 0x20) = snap.frameOrdinal;
}

void processSkinnedMeshFullOnWorker(const SkinnedWorkItem& job, const FrameSnapshot& snap,
                                    WorkerScratch& scratch,
                                    uint32_t& chunkCur, uint32_t chunkEnd,
                                    std::atomic<uint32_t>& overflowPoolSlot, uint32_t poolCap,
                                    float skmInvZoom, float r84c, float r8b8,
                                    bool allowDirectShaderLookup) {
    uint8_t* skm = job.skm;
    const float transparency = cfieldAt<float>(skm, 0x510);
    if (transparency < 0.0000099999997f) return;

    const Mat4* transform = cfieldAt<const Mat4*>(skm, 0x5C);
    if (!transform) return;

    // 1. Camera distance
    const float dx = snap.dupCamMat.m[12] - transform->m[12];
    const float dy = snap.dupCamMat.m[13] - transform->m[13];
    const float dz = snap.dupCamMat.m[14] - transform->m[14];
    const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
    fieldAt<float>(skm, 0x344) = distance;
    fieldAt<float>(skm, 0x580) = distance;

    // 2. Inline LOD selection + inline SSE bone palette assembly
    inlineSkinnedUpdateLod(skm, distance, snap.frameOrdinal, skmInvZoom, r84c, r8b8);
    inlineSkinnedUpdateBones(skm, snap.frameOrdinal);

    const auto* matVec = cfieldAt<const VC71Vector<uint8_t>*>(skm, 0x38);
    if (!matVec || !matVec->first || matVec->last <= matVec->first) {
        fieldAt<uint32_t>(skm, 0x20) = snap.frameOrdinal;
        return;
    }
    const uint32_t matCount = static_cast<uint32_t>(
        static_cast<size_t>(matVec->last - matVec->first) / kSkinnedMeshMaterialSize);
    if (matCount == 0) {
        fieldAt<uint32_t>(skm, 0x20) = snap.frameOrdinal;
        return;
    }
    if (matCount > 4u) {
        scratch.fallbackSkinned.push_back(skm);
        return;
    }

    // 3. Cheap lighting flag
    fieldAt<uint8_t>(skm, 0x348) = (snap.skmShaderLodDist <= distance || snap.skmMode == 2) ? 1u : 0u;

    // 4. Inverse world transform (fast 3x3 orthonormal rigid transpose + -R^T * t)
    invertRigidOrFull(transform, reinterpret_cast<Mat4*>(skm + 0x60));

    // 5. Hemi / simple shadow map factor (skips std::pow when factor == 1.0)
    const float hemiFactor = computeHemiShadowFactor(
        snap, transform->m[12], transform->m[14],
        cfieldAt<uint8_t>(skm, 0x50) != 0,
        cfieldAt<float>(skm, 0x4C));

    // 6. Ease m_float354 toward 1.0f
    easeFadeTowardOne(snap.skmPostTime, fieldAt<double>(skm, 0x358),
                      snap.skmFadeSeconds, fieldAt<float>(skm, 0x354));

    // 7. Clear point-light vectors (visibleLights guaranteed empty for fast path)
    auto& lightVec = fieldAt<VC71Vector<void*>>(skm, 0x164);
    lightVec.last = lightVec.first;
    auto& lightRecVec = fieldAt<VC71Vector<uint8_t>>(skm, 0x584);
    lightRecVec.last = lightRecVec.first;

    // 8. Populate RaObjectParameters at skm + 0x360 (camera-relative double WVP)
    mat4CamRelWvpD(reinterpret_cast<float*>(skm + 0x3F4), transform->m, snap);
    std::memcpy(skm + 0x36C, transform->m, 64);

    const float* invM = reinterpret_cast<const float*>(skm + 0x60);
    float camObj[3];
    computeCamPosObjectSpace(invM, snap.dupCamPosD, camObj);
    fieldAt<float>(skm, 0x518) = camObj[0];
    fieldAt<float>(skm, 0x51C) = camObj[1];
    fieldAt<float>(skm, 0x520) = camObj[2];
    fieldAt<float>(skm, 0x524) = 1.0f;

    fieldAt<float>(skm, 0x574) = invM[4];
    fieldAt<float>(skm, 0x578) = invM[5];
    fieldAt<float>(skm, 0x57C) = invM[6];

    fieldAt<uint32_t>(skm, 0x558) = cfieldAt<uint32_t>(skm, 0x48); // heightOverTerrain
    fieldAt<float>(skm, 0x560) = snap.skmSkyColor.x;
    fieldAt<float>(skm, 0x564) = snap.skmSkyColor.y;
    fieldAt<float>(skm, 0x568) = snap.skmSkyColor.z;

    const bool casterThisFrame = (job.isCaster != 0);
    if (casterThisFrame) {
        const uint8_t* casterRec = cfieldAt<const uint8_t*>(skm, 0x33C);
        if (casterRec) {
            std::memcpy(skm + 0x438, casterRec + 0x2F8, 64);
            std::memcpy(skm + 0x4C0, casterRec + 0x3B8, 64);
            std::memcpy(skm + 0x47C, casterRec + 0x338, 64);
        }
    }

    // 9. Object-space sky light direction
    float skyDir[3] = {0.0f, 0.0f, 0.0f};
    if (snap.hasSkyLight) {
        transformDirByInvMat(invM, snap.skyLightDir, skyDir);
    }

    const Vec3 baseSun = snap.hasSkyLight ? snap.skyLightColor : snap.skmSunColor;
    const float sunR = hemiFactor * baseSun.x;
    const float sunG = hemiFactor * baseSun.y;
    const float sunB = hemiFactor * baseSun.z;
    const float specR = hemiFactor * snap.skmSunSpecColor.x;
    const float specG = hemiFactor * snap.skmSunSpecColor.y;
    const float specB = hemiFactor * snap.skmSunSpecColor.z;

    const bool translucent = (transparency < 1.0f);
    const uint32_t maxQIdx = (snap.skmQualityMasksCount > 0u) ? (snap.skmQualityMasksCount - 1u) : 0u;
    uint32_t qIdx = snap.raPath;
    if (snap.useLodAsQuality) {
        const uint32_t curLod = cfieldAt<uint32_t>(skm, 0x40);
        qIdx = (curLod > maxQIdx) ? maxQIdx : curLod;
    }
    if (qIdx > maxQIdx) qIdx = maxQIdx;
    const uint32_t qualityMask = (snap.skmQualityMasksFirst && snap.skmQualityMasksCount > 0u)
        ? snap.skmQualityMasksFirst[qIdx]
        : 0u;

    // 10. Emit one RenderQueueEntry per material (do NOT write shared material->shaderSlot +0x184!)
    const size_t itemsMark = scratch.items.size();
    const uint32_t chunkCurMark = chunkCur;
    for (uint32_t i = 0; i < matCount; ++i) {
        uint8_t* mat = matVec->first + i * kSkinnedMeshMaterialSize;

        uint32_t mask = 0x10u; // usehemimap
        if (cfieldAt<uint8_t>(mat, 0x188)) mask |= 2u; // hasNormalMap
        if (cfieldAt<uint8_t>(mat, 0x189)) mask |= 4u; // objSpaceNormalMap
        if (cfieldAt<uint8_t>(mat, 0x18B)) mask |= 8u; // hasEnvMap
        if (casterThisFrame) {
            mask |= 0x40u;
            if (snap.skmVideoQuality >= 3u && !snap.skmExpansionPack) {
                mask |= 0x100u;
            }
        }
        uint32_t bits = qualityMask & mask;
        if ((bits & 0x1Bu) == 0u) bits |= 1u;

        void* shader = nullptr;
        if (!scratch.tryLookupSkinnedShader(bits, allowDirectShaderLookup, shader)) {
            scratch.items.resize(itemsMark);
            chunkCur = chunkCurMark;
            scratch.fallbackSkinned.push_back(skm);
            return;
        }
        if (!shader) continue;

        uint32_t slot = 0u;
        if (!claimDeterministicPoolSlot(chunkCur, chunkEnd, overflowPoolSlot, poolCap, slot)) {
            scratch.items.resize(itemsMark);
            chunkCur = chunkCurMark;
            scratch.fallbackSkinned.push_back(skm);
            return;
        }
        uint8_t* entry = snap.poolEntries[slot];
        fieldAt<uint32_t>(entry, 0x114) = 0;
        fieldAt<uint32_t>(entry, 0x13C) = 0;
        fieldAt<void*>(entry, 0x000) = mat;
        fieldAt<void*>(entry, 0x004) = mat + 0x38;
        fieldAt<void*>(entry, 0x118) = skm + 0x360;
        fieldAt<void*>(entry, 0x138) = shader;
        fieldAt<void*>(entry, 0x04C) = skm + 0x180 + i * 0x68; // &m_bonePalettes[i][0]
        fieldAt<uint32_t>(entry, 0x050) = cfieldAt<uint32_t>(skm, 0x320 + i * 4); // m_boneCounts[i]

        auto* sun = fieldAt<RaLightRecordRaw*>(entry, 0x128);
        sun->color[0] = sunR;
        sun->color[1] = sunG;
        sun->color[2] = sunB;
        sun->scaled24 = 0.0f;
        sun->specularColor[0] = specR;
        sun->specularColor[1] = specG;
        sun->specularColor[2] = specB;
        if (snap.hasSkyLight) {
            sun->direction[0] = skyDir[0];
            sun->direction[1] = skyDir[1];
            sun->direction[2] = skyDir[2];
        } else {
            sun->direction[0] = 0.0f;
            sun->direction[1] = 0.0f;
            sun->direction[2] = 0.0f;
        }

        void* queue = translucent ? snap.transparencyQueue : cfieldAt<void*>(shader, 0x04);
        if (queue) {
            scratch.items.push_back(PendingQueueItem{queue, entry, nullptr});
        }
    }

    fieldAt<uint32_t>(skm, 0x20) = snap.frameOrdinal;
}

void enqueueWorkerSlice(uint32_t begin, uint32_t end, uint32_t workerIdx, void* rawCtx) {
    auto* ctx = static_cast<EnqueueWorkCtx*>(rawCtx);
    const FrameSnapshot& snap = *ctx->snap;
    const uint32_t wIdx = (workerIdx < kMaxWorkers) ? workerIdx : 0u;
    WorkerScratch& scratch = g_workerScratch[wIdx];

    // Process SkinnedMesh chunks first (smaller grain 2-4) so heavier skeletal jobs
    // are spread evenly across all workers before workers steal StaticMesh chunks.
    const uint32_t skChunks = ctx->skChunks;
    const bool allowDirect = ctx->allowDirectShaderLookup;
    for (uint32_t c = begin; c < end; ++c) {
        if (c < skChunks) {
            uint32_t chunkCur = ctx->basePoolSlot + c * ctx->skStride;
            const uint32_t chunkEnd = chunkCur + ctx->skStride;
            const uint32_t sBegin = c * ctx->skGrain;
            const uint32_t sEnd = std::min<uint32_t>(sBegin + ctx->skGrain, ctx->skinnedCount);
            for (uint32_t i = sBegin; i < sEnd; ++i) {
                processSkinnedMeshFullOnWorker(ctx->skinnedMeshes[i], snap, scratch,
                                               chunkCur, chunkEnd, ctx->overflowPoolSlot, ctx->poolCap,
                                               ctx->skmInvZoom, ctx->skmLodScale84C, ctx->skmLodScale8B8,
                                               allowDirect);
            }
        } else {
            const uint32_t sc = c - skChunks;
            uint32_t chunkCur = ctx->basePoolSlot + ctx->stBaseOffset + sc * ctx->stStride;
            const uint32_t chunkEnd = chunkCur + ctx->stStride;
            const uint32_t tBegin = sc * ctx->stGrain;
            const uint32_t tEnd = std::min<uint32_t>(tBegin + ctx->stGrain, ctx->staticCount);
            for (uint32_t i = tBegin; i < tEnd; ++i) {
                processStaticMeshOnWorker(ctx->staticMeshes[i], snap, scratch,
                                          chunkCur, chunkEnd, ctx->overflowPoolSlot, ctx->poolCap,
                                          allowDirect);
            }
        }
    }
}

} // namespace

bool dispatchStaticAndSkinnedBatch(FrameSnapshot& snap,
                                   RenderEntryPoolRaw* pool,
                                   uint8_t* smr,
                                   uint32_t staticSlotsPerMesh,
                                   uint32_t staticCount,
                                   uint32_t skinnedCount,
                                   uint32_t numSlots,
                                   uint32_t minParallelJobs,
                                   uint32_t staticGrain,
                                   uint32_t staticGrainDiv,
                                   bool capSkinnedGrain,
                                   uint64_t* outMergedEntries,
                                   int64_t* outAfterParallelQpc,
                                   int64_t* outAfterMergeQpc) {
    const uint32_t totalJobs = staticCount + skinnedCount;
    const uint32_t skGrain = capSkinnedGrain
        ? ((skinnedCount >= numSlots * 4u) ? 4u : 2u)
        : 4u;
    const uint32_t stGrain = (staticCount > 0u)
        ? std::max<uint32_t>(staticGrain, staticCount / (numSlots * staticGrainDiv))
        : staticGrain;
    const uint32_t skChunks = (skinnedCount > 0u) ? ((skinnedCount + skGrain - 1u) / skGrain) : 0u;
    const uint32_t stChunks = (staticCount > 0u) ? ((staticCount + stGrain - 1u) / stGrain) : 0u;
    const uint32_t totalChunks = skChunks + stChunks;

    const uint32_t skStride = skGrain * 4u;
    const uint32_t stStride = stGrain * std::max<uint32_t>(1u, staticSlotsPerMesh);
    const uint32_t reservedSlots = skChunks * skStride + stChunks * stStride;
    const uint32_t overflowSlack = (staticCount > 0u) ? std::max<uint32_t>(256u, staticCount / 2u) : 0u;

    const uint32_t savedPoolNext = pool->next;
    const uint32_t neededEntries = savedPoolNext + reservedSlots + overflowSlack;
    bool poolReady = true;
    if (pool->entries.size() < neededEntries) {
        while (pool->entries.size() < neededEntries) {
            const size_t prevSize = pool->entries.size();
            pool->next = static_cast<uint32_t>(prevSize);
            g_poolAcquire(pool);
            if (pool->entries.size() <= prevSize) {
                poolReady = false;
                break;
            }
        }
        pool->next = savedPoolNext;
    }
    if (!poolReady || pool->entries.size() < neededEntries || !pool->entries.first) {
        return false;
    }
    snap.poolEntries = pool->entries.first;

    for (uint32_t w = 0; w < numSlots; ++w) {
        g_workerScratch[w].items.clear();
        g_workerScratch[w].fallbackStatic.clear();
        g_workerScratch[w].fallbackSkinned.clear();
        g_workerScratch[w].missingStaticKeys.clear();
        g_workerScratch[w].missingSkinnedKeys.clear();
        g_workerScratch[w].culledMaterials = 0;
        g_workerScratch[w].dynLightKeptFast = 0;
        g_workerScratch[w].dynLightHitFb = 0;
    }

    const bool runParallel = (totalChunks > 0u) && g_mtEnqueue && g_pool && g_pool->active() &&
                             totalChunks >= 2u && (totalJobs >= minParallelJobs || skinnedCount >= 8u);

    float skmInvZoom = snap.invZoom;
    float r84c = 1.0f;
    float r8b8 = 1.0f;
    if (skinnedCount > 0u) {
        if (snap.viewDup) {
            using FnGetFloat = float (__attribute__((thiscall)) *)(void*);
            skmInvZoom = reinterpret_cast<FnGetFloat>(vtblOf(snap.viewDup)[0x2C / 4])(snap.viewDup);
        }
        const uint8_t* renderer = g_rendererPtr ? static_cast<const uint8_t*>(*g_rendererPtr) : nullptr;
        if (renderer) {
            r84c = cfieldAt<float>(renderer, 0x84C);
            r8b8 = cfieldAt<float>(renderer, 0x8B8);
        }
    }

    EnqueueWorkCtx workCtx{};
    workCtx.snap = &snap;
    workCtx.staticMeshes = g_staticBatch.data();
    workCtx.staticCount = staticCount;
    workCtx.skinnedMeshes = (skinnedCount > 0u) ? g_skinnedBatch.data() : nullptr;
    workCtx.skinnedCount = skinnedCount;
    workCtx.skGrain = skGrain;
    workCtx.skChunks = skChunks;
    workCtx.stGrain = stGrain;
    workCtx.basePoolSlot = savedPoolNext;
    workCtx.skStride = skStride;
    workCtx.stStride = stStride;
    workCtx.stBaseOffset = skChunks * skStride;
    workCtx.poolCap = neededEntries;
    workCtx.skmLodScale84C = r84c;
    workCtx.skmLodScale8B8 = r8b8;
    workCtx.skmInvZoom = skmInvZoom;
    workCtx.allowDirectShaderLookup = !runParallel;
    workCtx.overflowPoolSlot.store(savedPoolNext + reservedSlots, std::memory_order_relaxed);

    if (totalChunks > 0u) {
        if (runParallel) {
            // totalChunks is already pre-chunked by stGrain/skGrain (~8-20 chunks); minGrain=1 ensures full fan-out.
            g_pool->parallelFor(totalChunks, 1u, &enqueueWorkerSlice, &workCtx);
        } else {
            enqueueWorkerSlice(0u, totalChunks, 0u, &workCtx);
        }
    }

    // Resolve any newly-seen shader bitmask keys strictly on the main thread (D3D9 / D3DX safe)
    // so subsequent frames hit g_knownStaticShaders / g_knownSkinnedShaders lock-free.
    for (uint32_t w = 0; w < numSlots; ++w) {
        g_statDynLightKeptFast += g_workerScratch[w].dynLightKeptFast;
        g_statDynLightHitFb += g_workerScratch[w].dynLightHitFb;
        for (uint32_t key : g_workerScratch[w].missingStaticKeys) {
            void* dummy = nullptr;
            if (!g_knownStaticShaders.find(key, dummy)) {
                g_knownStaticShaders.insert(key, g_findShaderBits(key));
            }
        }
        for (uint32_t key : g_workerScratch[w].missingSkinnedKeys) {
            void* dummy = nullptr;
            if (!g_knownSkinnedShaders.find(key, dummy)) {
                propti::diagCheckSkinnedShaderLookup(key, "enqueue_resolve");
                g_knownSkinnedShaders.insert(key, g_skinnedFindShaderBits(key));
            }
        }
    }

    uint32_t finalPoolNext = workCtx.overflowPoolSlot.load(std::memory_order_relaxed);
    if (finalPoolNext > neededEntries) finalPoolNext = neededEntries;
    pool->next = finalPoolNext;
    if (outAfterParallelQpc && g_logEnabled) *outAfterParallelQpc = qpcNow();

    uint32_t totalCulled = 0;
    uint32_t inlineQueuedStats = 0;
    uint64_t mergedEntries = 0;
    for (uint32_t w = 0; w < numSlots; ++w) {
        totalCulled += g_workerScratch[w].culledMaterials;
        const auto& items = g_workerScratch[w].items;
        mergedEntries += items.size();
        for (const PendingQueueItem& it : items) {
            void*& entryLmSlot = fieldAt<void*>(it.entry, 0x30);
            if (it.desiredLightMap) {
                swapD3DTextureMainThread(entryLmSlot, it.desiredLightMap);
            } else if (entryLmSlot != nullptr) {
                swapD3DTextureMainThread(entryLmSlot, nullptr);
            }
            if (it.queue) {
                // Inline RenderQueue::add (RendDX9+0x03BEC0) fast path; fall back if disabled,
                // shader missing, or vector capacity full.
                if (cfieldAt<uint8_t>(it.queue, 0x288) != 0 &&
                    cfieldAt<void*>(it.entry, 0x138) != nullptr) {
                    auto& entries = fieldAt<VC71Vector<uint8_t*>>(it.queue, 0x278);
                    if (entries.first && entries.last < entries.end) {
                        *entries.last++ = it.entry;
                        ++inlineQueuedStats;
                        continue;
                    }
                }
                g_renderQueueAdd(it.queue, it.entry);
            }
        }
    }
    if (inlineQueuedStats > 0u && g_rendererBasePtr && *g_rendererBasePtr) {
        using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
        void* stats = reinterpret_cast<FnGetPtr>(vtblOf(*g_rendererBasePtr)[0x6C / 4])(*g_rendererBasePtr);
        if (stats) {
            const uint32_t idx = cfieldAt<uint32_t>(stats, 0x14);
            fieldAt<uint32_t>(stats, 0x04 + idx * 4u) += inlineQueuedStats;
            fieldAt<uint32_t>(stats, 0x10) += inlineQueuedStats;
        }
    }
    fieldAt<uint32_t>(smr, 0x5C) += totalCulled;
    if (outMergedEntries) *outMergedEntries = mergedEntries;
    if (outAfterMergeQpc && g_logEnabled) *outAfterMergeQpc = qpcNow();
    return true;
}

} // namespace propti::enq
