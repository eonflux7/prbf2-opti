#include "enqueue_internal.h"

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
    bool allowDirectShaderLookup;
    std::atomic<uint32_t> nextPoolSlot{0};
};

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
                               std::atomic<uint32_t>& nextPoolSlot, bool allowDirectShaderLookup) {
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

        const uint32_t slot = scratch.claimPoolSlot(nextPoolSlot);
        uint8_t* entry = snap.poolEntries[slot];
        fieldAt<uint32_t>(entry, 0x114) = 0;
        fieldAt<uint32_t>(entry, 0x13C) = 0;
        fieldAt<void*>(entry, 0x000) = mat;
        fieldAt<void*>(entry, 0x004) = mat + 0x2C;
        fieldAt<void*>(entry, 0x118) = sm + 0x38;

        auto* sun = fieldAt<RaLightRecordRaw*>(entry, 0x128);
        sun->color[0] = snap.staticSunColor.x;
        sun->color[1] = snap.staticSunColor.y;
        sun->color[2] = snap.staticSunColor.z;
        sun->scaled24 = 0.0f;
        sun->direction[0] = sunDir[0];
        sun->direction[1] = sunDir[1];
        sun->direction[2] = sunDir[2];

        const uint8_t* shaderMat = cfieldAt<const uint8_t*>(mat, 0x28);
        if (!shaderMat) {
            scratch.items.resize(itemsMark);
            scratch.fallbackStatic.push_back(sm);
            return;
        }
        const uint32_t combo = cfieldAt<uint32_t>(shaderMat, 0x24);
        if (combo >= 64u) {
            scratch.items.resize(itemsMark);
            scratch.fallbackStatic.push_back(sm);
            return;
        }
        uint32_t bits = g_shaderComboFlags[combo];
        if (clearBit8) bits &= ~8u;
        if (canUseLightmap) bits |= 1u;
        if (casterThisFrame) bits |= 0x200u;
        if (cfieldAt<uint32_t>(mat, 0x17C) == 2u) bits |= 0x800u;

        void* shader = nullptr;
        if (!isVegetation) {
            if (!scratch.tryLookupStaticShader(qualityMask & bits, allowDirectShaderLookup, shader)) {
                scratch.items.resize(itemsMark);
                scratch.fallbackStatic.push_back(sm);
                return;
            }
        } else if (cfieldAt<uint8_t>(mat, 0x1EC) != 0) {
            const float f = cfieldAt<float>(sm, 0x25C);
            sun->color[0] = (f * snap.treeSunColor.x) * f;
            sun->color[1] = (f * snap.treeSunColor.y) * f;
            sun->color[2] = (f * snap.treeSunColor.z) * f;
            if (!scratch.tryLookupStaticShader(qualityMask & (casterThisFrame ? 0xF0000200u : 0xF0000000u),
                                               allowDirectShaderLookup, shader)) {
                scratch.items.resize(itemsMark);
                scratch.fallbackStatic.push_back(sm);
                return;
            }

            float* ogAmb = reinterpret_cast<float*>(entry + 0x58);
            ogAmb[0] = f * snap.treeAmbientColor.x;
            ogAmb[1] = f * snap.treeAmbientColor.y;
            ogAmb[2] = f * snap.treeAmbientColor.z;
            ogAmb[3] = 1.0f;

            fieldAt<float>(sm, 0x204) = snap.globalWindSpeed;
        } else {
            uint32_t key = casterThisFrame ? 0x200u : 0u;
            key |= (bits & 4u) ? 0xF9000000u : 0xFA000000u;
            if (!scratch.tryLookupStaticShader(qualityMask & key, allowDirectShaderLookup, shader)) {
                scratch.items.resize(itemsMark);
                scratch.fallbackStatic.push_back(sm);
                return;
            }

            const float f = cfieldAt<float>(sm, 0x25C);
            const float f2 = f * f;
            sun->color[0] *= f2;
            sun->color[1] *= f2;
            sun->color[2] *= f2;
            sun->scaled24 *= f2;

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
        void* queue = transparent ? snap.transparencyQueue : (shader ? cfieldAt<void*>(shader, 0x04) : nullptr);
        if (queue) {
            scratch.items.push_back(PendingQueueItem{queue, entry, desiredLm});
        }
    }

    fieldAt<uint32_t>(sm, 0x20) = snap.frameOrdinal;
}

void processSkinnedMeshFullOnWorker(const SkinnedWorkItem& job, const FrameSnapshot& snap,
                                    WorkerScratch& scratch, std::atomic<uint32_t>& nextPoolSlot,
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

    // 2. LOD selection + bone palette assembly
    g_skinnedUpdateLod(skm);
    g_skinnedUpdateBones(skm);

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
        scratch.fallbackStatic.push_back(skm);
        return;
    }

    // 3. Cheap lighting flag
    fieldAt<uint8_t>(skm, 0x348) = (snap.skmShaderLodDist <= distance || snap.skmMode == 2) ? 1u : 0u;

    // 4. Inverse world transform
    g_mat4FullInvert(transform, reinterpret_cast<Mat4*>(skm + 0x60));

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
            scratch.fallbackStatic.push_back(skm);
            return;
        }
        if (!shader) continue;

        const uint32_t slot = scratch.claimPoolSlot(nextPoolSlot);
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
            const uint32_t sBegin = c * ctx->skGrain;
            const uint32_t sEnd = std::min<uint32_t>(sBegin + ctx->skGrain, ctx->skinnedCount);
            for (uint32_t i = sBegin; i < sEnd; ++i) {
                processSkinnedMeshFullOnWorker(ctx->skinnedMeshes[i], snap, scratch, ctx->nextPoolSlot, allowDirect);
            }
        } else {
            const uint32_t sc = c - skChunks;
            const uint32_t tBegin = sc * ctx->stGrain;
            const uint32_t tEnd = std::min<uint32_t>(tBegin + ctx->stGrain, ctx->staticCount);
            for (uint32_t i = tBegin; i < tEnd; ++i) {
                processStaticMeshOnWorker(ctx->staticMeshes[i], snap, scratch, ctx->nextPoolSlot, allowDirect);
            }
        }
    }
}

} // namespace

bool dispatchStaticAndSkinnedBatch(FrameSnapshot& snap,
                                   RenderEntryPoolRaw* pool,
                                   uint8_t* smr,
                                   uint32_t maxPooledEntries,
                                   uint32_t staticCount,
                                   uint32_t skinnedCount,
                                   uint32_t numSlots,
                                   uint32_t minParallelJobs,
                                   uint32_t staticGrain,
                                   uint32_t staticGrainDiv,
                                   bool capSkinnedGrain,
                                   bool& outPoolReady,
                                   uint64_t* outMergedEntries,
                                   int64_t* outAfterParallelQpc,
                                   int64_t* outAfterMergeQpc) {
    uint32_t poolChunkSize = kPoolChunkSize;
    if (maxPooledEntries <= 64u) {
        poolChunkSize = 4u;
    } else if (maxPooledEntries <= 256u) {
        poolChunkSize = 8u;
    } else if (maxPooledEntries <= 512u) {
        poolChunkSize = 16u;
    }

    const uint32_t savedPoolNext = pool->next;
    const uint32_t neededEntries = savedPoolNext + maxPooledEntries + numSlots * poolChunkSize;
    outPoolReady = true;
    if (pool->entries.size() < neededEntries) {
        while (pool->entries.size() < neededEntries) {
            const size_t prevSize = pool->entries.size();
            pool->next = static_cast<uint32_t>(prevSize);
            g_poolAcquire(pool);
            if (pool->entries.size() <= prevSize) {
                outPoolReady = false;
                break;
            }
        }
        pool->next = savedPoolNext;
    }
    if (!outPoolReady || pool->entries.size() < neededEntries || !pool->entries.first) {
        outPoolReady = false;
        return false;
    }
    snap.poolEntries = pool->entries.first;

    const uint32_t totalJobs = staticCount + skinnedCount;
    for (uint32_t w = 0; w < numSlots; ++w) {
        g_workerScratch[w].items.clear();
        g_workerScratch[w].fallbackStatic.clear();
        g_workerScratch[w].missingStaticKeys.clear();
        g_workerScratch[w].missingSkinnedKeys.clear();
        g_workerScratch[w].culledMaterials = 0;
        g_workerScratch[w].poolCur = 0;
        g_workerScratch[w].poolEnd = 0;
        g_workerScratch[w].poolChunkSize = poolChunkSize;
    }

    const uint32_t skGrain = capSkinnedGrain
        ? ((skinnedCount >= numSlots * 4u) ? 4u : 2u)
        : 4u;
    const uint32_t stGrain = (staticCount > 0u)
        ? std::max<uint32_t>(staticGrain, staticCount / (numSlots * staticGrainDiv))
        : staticGrain;
    const uint32_t skChunks = (skinnedCount > 0u) ? ((skinnedCount + skGrain - 1u) / skGrain) : 0u;
    const uint32_t stChunks = (staticCount > 0u) ? ((staticCount + stGrain - 1u) / stGrain) : 0u;
    const uint32_t totalChunks = skChunks + stChunks;
    const bool runParallel = (totalChunks > 0u) && g_mtEnqueue && g_pool && g_pool->active() &&
                             totalChunks >= 2u && (totalJobs >= minParallelJobs || skinnedCount >= 8u);

    EnqueueWorkCtx workCtx{};
    workCtx.snap = &snap;
    workCtx.staticMeshes = g_staticBatch.data();
    workCtx.staticCount = staticCount;
    workCtx.skinnedMeshes = (skinnedCount > 0u) ? g_skinnedBatch.data() : nullptr;
    workCtx.skinnedCount = skinnedCount;
    workCtx.skGrain = skGrain;
    workCtx.skChunks = skChunks;
    workCtx.stGrain = stGrain;
    workCtx.allowDirectShaderLookup = !runParallel;
    workCtx.nextPoolSlot.store(savedPoolNext, std::memory_order_relaxed);

    if (totalChunks > 0u) {
        if (runParallel) {
            g_pool->parallelFor(totalChunks, 1u, &enqueueWorkerSlice, &workCtx);
        } else {
            enqueueWorkerSlice(0u, totalChunks, 0u, &workCtx);
        }
    }

    // Resolve any newly-seen shader bitmask keys strictly on the main thread (D3D9 / D3DX safe)
    // so subsequent frames hit g_knownStaticShaders / g_knownSkinnedShaders lock-free.
    for (uint32_t w = 0; w < numSlots; ++w) {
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

    pool->next = workCtx.nextPoolSlot.load(std::memory_order_relaxed);
    if (outAfterParallelQpc && g_logEnabled) *outAfterParallelQpc = qpcNow();

    uint32_t totalCulled = 0;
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
                g_renderQueueAdd(it.queue, it.entry);
            }
        }
    }
    fieldAt<uint32_t>(smr, 0x5C) += totalCulled;
    if (outMergedEntries) *outMergedEntries = mergedEntries;
    if (outAfterMergeQpc && g_logEnabled) *outAfterMergeQpc = qpcNow();
    return true;
}

} // namespace propti::enq
