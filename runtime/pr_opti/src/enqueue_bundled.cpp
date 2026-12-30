#include "enqueue_internal.h"

namespace propti::enq {

namespace {

// Zero-initialized (.bss) per Phase A.
struct BmShaderCacheSlot {
    void* tmpl = nullptr;
    uint32_t mask = 0u;
    void* shader = nullptr;
    uint8_t valid = 0u;
};
constexpr uint32_t kBmShaderCacheSize = 256u;
BmShaderCacheSlot g_bmShaderCache[kBmShaderCacheSize];

inline void* lookupBmShaderCached(void* tmpl, uint32_t mask) {
    const uint32_t mixed =
        (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(tmpl)) * 2654435761u) ^
        (mask * 2246822519u);
    const uint32_t h = (mixed >> 24) & (kBmShaderCacheSize - 1u);
    BmShaderCacheSlot& s = g_bmShaderCache[h];
    if (s.valid && s.tmpl == tmpl && s.mask == mask) return s.shader;
    void* sh = g_bmTmplGetShader(tmpl, mask);
    s.tmpl = tmpl;
    s.mask = mask;
    s.shader = sh;
    s.valid = 1u;
    return sh;
}

} // namespace

void resetBundledMeshShaderCache() {
    for (auto& slot : g_bmShaderCache) {
        slot = BmShaderCacheSlot{};
    }
}

// Fast main-thread BundledMesh::draw for standard 3P meshes (Wave 4D).
bool tryFastBundledMeshDraw(uint8_t* bm, const FrameSnapshot& snap, RenderEntryPoolRaw* pool,
                            uint32_t& probesThisFrame) {
    if (!snap.bmEnabled || snap.skmExpansionPack || snap.skmFlag69C ||
        !snap.bmQualityMasksFirst || snap.bmQualityMasksCount == 0u ||
        !g_bmUpdateLod || !g_bmUpdateHeight || !g_bmTmplGetShader ||
        !snap.fnSampleShadow || !snap.fnSampleShadowIO) {
        return false;
    }
    uint8_t* tmpl = cfieldAt<uint8_t*>(bm, 0x258);
    if (!tmpl || cfieldAt<uint8_t>(tmpl, 0x4C) == 0) return true; // unloaded -> retail returns immediately

    const Mat4** parts = cfieldAt<const Mat4**>(bm, 0x25C);
    if (!parts || !parts[0]) return true;

    if (snap.forceAllDynamicLights || snap.dynLightCount > 0u) {
        if (geometryIntersectsDynamicLight(snap, bm, parts[0])) {
            ++g_statDynLightHitFb;
            return false;
        }
        ++g_statDynLightKeptFast;
    }

    const float transparency = cfieldAt<float>(bm, 0x1E4);
    if (transparency < 1.0e-5f) return true;
    const bool meshTransparent = (transparency < 1.0f);

    if (cfieldAt<uint32_t>(bm, 0x268) != 0xBF800000u) return false; // 1P custom FOV -> retail

    // Check owner root for 1P vehicle exclusion and dynamic shadow-caster status (matches 0x101045E0)
    void* owner = cfieldAt<void*>(bm, 0x2AC);
    void* root = nullptr;
    if (owner) {
        if ((cfieldAt<uint8_t>(owner, 0x07) & 1u) != 0) {
            fieldAt<void*>(owner, 0x0C) = owner;
            root = owner;
        } else {
            root = cfieldAt<void*>(owner, 0x0C);
            if (!root) {
                root = walkRootParent(owner);
                fieldAt<void*>(owner, 0x0C) = root;
            }
        }
    }
    if (snap.localPlayer1PRoot && root == snap.localPlayer1PRoot) return false;

    // Check if root casts dynamic shadow this frame (ObjectTemplate::getFlags is vtable slot +0x44!)
    if (root) {
        void* rootTmpl = cfieldAt<void*>(root, 0x14);
        if (rootTmpl) {
            using FnGetU32 = uint32_t (__attribute__((thiscall)) *)(void*);
            const uint32_t tFlags = reinterpret_cast<FnGetU32>(vtblOf(rootTmpl)[0x44 / 4])(rootTmpl);
            if ((tFlags & 0x800u) != 0) {
                fieldAt<uint8_t>(bm, 0x2DC) = 1u;
                uint32_t casterFrame = cfieldAt<uint32_t>(bm, 0x2B0);
                if (root != owner) {
                    void* rootGeom = cfieldAt<void*>(root, 0x38);
                    if (rootGeom) {
                        casterFrame = reinterpret_cast<FnGetU32>(vtblOf(rootGeom)[0xB0 / 4])(rootGeom);
                    }
                }
                if (casterFrame == snap.frameOrdinal) return false; // active shadow caster -> retail
            } else {
                fieldAt<uint8_t>(bm, 0x2DC) = 0u;
            }
        } else {
            fieldAt<uint8_t>(bm, 0x2DC) = 0u;
        }
    } else {
        fieldAt<uint8_t>(bm, 0x2DC) = 0u;
    }

    // Distance to camera
    const Mat4* rootMat = parts[0];
    const float px = rootMat->m[12];
    const float py = rootMat->m[13];
    const float pz = rootMat->m[14];
    const float dx = snap.dupCamMat.m[12] - px;
    const float dy = snap.dupCamMat.m[13] - py;
    const float dz = snap.dupCamMat.m[14] - pz;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    fieldAt<float>(bm, 0x264) = dist;
    fieldAt<float>(bm, 0x254) = dist;

    // LOD selection (updates m_lodIndex, m_lodMaterials, m_lodRecord, m_shaderLod)
    g_bmUpdateLod(bm);

    const uint32_t maxParts = cfieldAt<uint32_t>(tmpl, 0x120);
    if (maxParts > 1u) {
        if (!g_bmZeroMatCached && g_fnGetZeroMat) g_bmZeroMatCached = g_fnGetZeroMat();
        if (parts[1] == g_bmZeroMatCached) {
            for (uint32_t i = 1u; i < maxParts; ++i) parts[i] = rootMat;
        }
    }

    const auto* matVec = cfieldAt<const VC71Vector<uint8_t*>*>(bm, 0x288);
    const uint8_t* lodRec = cfieldAt<const uint8_t*>(bm, 0x284);
    if (!matVec || !lodRec) return false;
    const size_t matCount = matVec->size();
    if (matCount == 0) {
        fieldAt<uint32_t>(bm, 0x20) = snap.frameOrdinal;
        return true;
    }

    // Pre-verify all materials are standard 3P non-animated non-additive non-cockpit
    uint8_t* const* mats = matVec->first;
    bool hasKind1 = false;
    for (size_t i = 0; i < matCount; ++i) {
        uint8_t* mat = mats[i];
        uint8_t* st = cfieldAt<uint8_t*>(mat, 0x0C);
        const uint32_t kind = cfieldAt<uint32_t>(mat, 0x160);
        if (!st || st[0x34] != 0 || st[0x3B] != 0 || st[0x3C] != 0) {
            return false;
        }
        if (st[0x37]) {
            EngineTextureRaw* desired = snap.bmEnvTex;
            EngineTextureRaw* old = cfieldAt<EngineTextureRaw*>(mat, 0x130);
            if (old != desired && old) {
                int32_t needed = 1;
                for (size_t j = 0; j < i; ++j) {
                    const uint8_t* prevMat = mats[j];
                    if (prevMat == mat) continue;
                    const uint8_t* prevSt = cfieldAt<const uint8_t*>(prevMat, 0x0C);
                    if (prevSt && prevSt[0x37] && cfieldAt<EngineTextureRaw*>(prevMat, 0x130) == old) {
                        ++needed;
                    }
                }
                if (old->refCount <= needed) {
                    return false;
                }
            }
        }
        if (kind == 1u) hasKind1 = true;
    }

    // Throttled height probe (only run when due)
    const bool isNew = (cfieldAt<uint32_t>(bm, 0x20) == 0);
    if (shouldRunHeightProbe(bm, snap.frameOrdinal, snap.skmPostTime, px, py, pz, isNew, probesThisFrame)) {
        fieldAt<uint32_t>(bm, 0x2E4) = snap.frameOrdinal;
        g_bmUpdateHeight(bm);
    } else {
        fieldAt<uint32_t>(bm, 0x2E4) = snap.frameOrdinal;
    }

    // Hemi / simple shadow map factor
    bool inside = false;
    const float hemiFactor = computeHemiShadowFactor(
        snap, px, pz,
        cfieldAt<uint8_t>(bm, 0x274) != 0,
        cfieldAt<float>(bm, 0x270),
        &inside);

    // Shadow fade ease toward 1.0f
    easeFadeTowardOne(snap.skmPostTime, fieldAt<double>(bm, 0x2F0),
                      snap.skmFadeSeconds, fieldAt<float>(bm, 0x2E8));

    // Clear m_lights (+0x2BC) without realloc/memset
    auto& lightsVec = fieldAt<VC71Vector<void*>>(bm, 0x2BC);
    lightsVec.last = lightsVec.first;

    const Vec3 animCamPos{snap.dupCamMat.m[12], snap.dupCamMat.m[13], snap.dupCamMat.m[14]};
    const uint32_t animIdx = (hasKind1 && g_bmAnimIndex) ? g_bmAnimIndex(bm, &animCamPos) : 0u;
    const uint32_t primType = hasKind1 ? cfieldAt<uint32_t>(tmpl, 0xAC) : 0u;

    // O(1) worldHeight from template LocalBoundingBox (+0x19C)
    const auto& tb = cfieldAt<LocalBoundingBoxRaw>(tmpl, 0x19C);
    const float bx = tb.maxPt.x - tb.minPt.x;
    const float by = tb.maxPt.y - tb.minPt.y;
    const float bz = tb.maxPt.z - tb.minPt.z;
    const float wy = std::fabs(rootMat->m[1]) * bx + std::fabs(rootMat->m[5]) * by + std::fabs(rootMat->m[9]) * bz;
    const float heightScale = (wy != 0.0f) ? (2.0f / wy) : 0.0f;

    // Populate BundledMesh RaObjectParameters (+0x34) once across all materials
    fieldAt<float>(bm, 0x22C) = cfieldAt<float>(bm, 0x26C); // heightOverTerrain
    fieldAt<uintptr_t>(bm, 0x1D8) = reinterpret_cast<uintptr_t>(parts);
    fieldAt<uint32_t>(bm, 0x1DC) = cfieldAt<uint32_t>(lodRec, 0x00);
    std::memcpy(bm + 0x84, snap.viewProj.m, 64);
    fieldAt<float>(bm, 0x234) = snap.skmSkyColor.x;
    fieldAt<float>(bm, 0x238) = snap.skmSkyColor.y;
    fieldAt<float>(bm, 0x23C) = snap.skmSkyColor.z;

    const uint32_t maxBmQIdx = (snap.bmQualityMasksCount > 0u) ? (snap.bmQualityMasksCount - 1u) : 0u;
    uint32_t quality = snap.raPath;
    if (snap.bmUseShaderLod) {
        const uint32_t slod = cfieldAt<uint32_t>(bm, 0x298);
        if (slod > quality) quality = slod;
    }
    if (quality > maxBmQIdx) quality = maxBmQIdx;
    const uint32_t qualityMask = (snap.bmQualityMasksFirst && snap.bmQualityMasksCount > 0u)
        ? snap.bmQualityMasksFirst[quality]
        : 0u;
    const uint32_t geomIdx = cfieldAt<uint32_t>(bm, 0x28C);
    const uint32_t lodIdx  = cfieldAt<uint32_t>(bm, 0x290);

    const float sunR = snap.skmSunColor.x * hemiFactor;
    const float sunG = snap.skmSunColor.y * hemiFactor;
    const float sunB = snap.skmSunColor.z * hemiFactor;
    const float specR = snap.skmSunSpecColor.x * hemiFactor;
    const float specG = snap.skmSunSpecColor.y * hemiFactor;
    const float specB = snap.skmSunSpecColor.z * hemiFactor;

    using FnGetSpecPow = int (__attribute__((thiscall)) *)(void*, uint32_t, uint32_t, uint32_t);
    using FnGetFloat3  = float (__attribute__((thiscall)) *)(void*, uint32_t, uint32_t, uint32_t);
    void** tmplVt = vtblOf(tmpl);

    for (size_t i = 0; i < matCount; ++i) {
        uint8_t* mat = mats[i];
        const uint8_t* st = cfieldAt<const uint8_t*>(mat, 0x0C);
        const uint32_t kind = cfieldAt<uint32_t>(mat, 0x160);

        uint32_t mask = 0u;
        if (st[0x35]) mask |= 0x004u; // normalMap
        if (st[0x36]) mask |= 0x008u; // extraMap
        if (st[0x37]) mask |= 0x010u; // envMap
        if (!st[0x3D]) mask |= 0x040u; // !noHemiLight
        if (mask == 0u) mask |= 0x001u;
        if (st[0x38]) mask |= 0x100u; // colorMapGloss
        if (st[0x39]) mask |= 0x200u; // feature39
        if (st[0x3A]) mask |= 0x400u; // alphaTest
        if (inside) mask = (mask & ~0x100u) | 0x200u;
        mask &= qualityMask;
        if ((mask & 0x5Fu) == 0u) mask |= 0x001u;

        void* shader = lookupBmShaderCached(tmpl, mask);
        const bool transparent = (kind == 1u) || meshTransparent;
        void* queue = transparent ? snap.transparencyQueue : (shader ? cfieldAt<void*>(shader, 0x04) : nullptr);
        if (!shader || !queue) continue;

        uint8_t* entry = g_poolAcquire(pool);
        auto* sun = cfieldAt<RaLightRecordRaw*>(entry, 0x128);
        sun->color[0] = sunR;
        sun->color[1] = sunG;
        sun->color[2] = sunB;
        sun->scaled24 = 0.7f;
        sun->specularColor[0] = specR;
        sun->specularColor[1] = specG;
        sun->specularColor[2] = specB;
        if (snap.hasSkyLight) {
            sun->direction[0] = snap.skyLightDir.x;
            sun->direction[1] = snap.skyLightDir.y;
            sun->direction[2] = snap.skyLightDir.z;
        }

        if (kind == 2u) {
            if (st[0x3A]) {
                if (mask & 0x400u) {
                    fieldAt<uint8_t>(mat, 0x2C) = 1u;
                    fieldAt<uint32_t>(mat, 0xB4) = 15u;
                } else {
                    fieldAt<uint8_t>(mat, 0x2C) = 0u;
                }
            } else {
                fieldAt<uint8_t>(mat, 0x2C) = 1u;
                fieldAt<uint32_t>(mat, 0xB4) = 127u;
            }
        } else if (kind == 1u) {
            fieldAt<uint8_t>(mat, 0x2C) = 1u;
            fieldAt<uint32_t>(mat, 0xB4) = 0u;
            fieldAt<uint8_t>(mat, 0x1C) = 1u;
            fieldAt<uint32_t>(mat, 0xAC) = 1u;
            fieldAt<uint8_t>(mat, 0x24) = 0u;
        }

        fieldAt<void*>(mat, 0x15C) = shader;
        fieldAt<float>(mat, 0x94) = static_cast<float>(
            reinterpret_cast<FnGetSpecPow>(tmplVt[0xFC / 4])(tmpl, geomIdx, lodIdx, static_cast<uint32_t>(i)));

        if (st[0x37]) {
            EngineTextureRaw* desired = snap.bmEnvTex;
            EngineTextureRaw* old = cfieldAt<EngineTextureRaw*>(mat, 0x130);
            if (old != desired) {
                if (old) --old->refCount;
                fieldAt<EngineTextureRaw*>(mat, 0x130) = desired;
                if (desired) {
                    using FnAddRef = void (__attribute__((thiscall)) *)(void*);
                    reinterpret_cast<FnAddRef>(vtblOf(desired)[0x08 / 4])(desired);
                }
            }
            fieldAt<float>(mat, 0xA4) =
                reinterpret_cast<FnGetFloat3>(tmplVt[0x44 / 4])(tmpl, geomIdx, lodIdx, static_cast<uint32_t>(i));
        }
        if (st[0x39]) {
            fieldAt<float>(mat, 0x104) =
                reinterpret_cast<FnGetFloat3>(tmplVt[0xF4 / 4])(tmpl, geomIdx, lodIdx, static_cast<uint32_t>(i));
        }

        fieldAt<float>(mat, 0x114) = heightScale;
        fieldAt<void*>(entry, 0x00) = mat;
        fieldAt<void*>(entry, 0x04) = mat + 0x10;
        fieldAt<void*>(entry, 0x118) = bm + 0x34;
        fieldAt<void*>(entry, 0x138) = shader;

        if (kind == 1u) {
            const uint32_t primCount = cfieldAt<uint32_t>(mat, 0x16C);
            if (primType == 4u) {
                fieldAt<uint32_t>(entry, 0x114) = 3u * animIdx * primCount;
            } else if (primType == 5u) {
                fieldAt<uint32_t>(entry, 0x114) = animIdx * (primCount + 2u);
            }
        }

        g_renderQueueAdd(queue, entry);
    }

    fieldAt<uint32_t>(bm, 0x20) = snap.frameOrdinal;
    return true;
}

} // namespace propti::enq
