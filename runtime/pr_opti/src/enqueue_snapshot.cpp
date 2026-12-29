#include "enqueue_internal.h"

namespace propti::enq {

namespace {

inline void computeCamRelViewProjD(const Mat4& camMat, const Mat4& projMat,
                                   double outCamPos[3], double outCamRelVp[16]) {
    outCamPos[0] = static_cast<double>(camMat.m[12]);
    outCamPos[1] = static_cast<double>(camMat.m[13]);
    outCamPos[2] = static_cast<double>(camMat.m[14]);

    double invRot[16] = {
        static_cast<double>(camMat.m[0]), static_cast<double>(camMat.m[4]), static_cast<double>(camMat.m[8]),  0.0,
        static_cast<double>(camMat.m[1]), static_cast<double>(camMat.m[5]), static_cast<double>(camMat.m[9]),  0.0,
        static_cast<double>(camMat.m[2]), static_cast<double>(camMat.m[6]), static_cast<double>(camMat.m[10]), 0.0,
        0.0,                              0.0,                              0.0,                               1.0
    };
    for (int r = 0; r < 4; ++r) {
        const double a0 = invRot[r * 4 + 0];
        const double a1 = invRot[r * 4 + 1];
        const double a2 = invRot[r * 4 + 2];
        const double a3 = invRot[r * 4 + 3];
        for (int c = 0; c < 4; ++c) {
            outCamRelVp[r * 4 + c] =
                a0 * static_cast<double>(projMat.m[0 + c]) +
                a1 * static_cast<double>(projMat.m[4 + c]) +
                a2 * static_cast<double>(projMat.m[8 + c]) +
                a3 * static_cast<double>(projMat.m[12 + c]);
        }
    }
}

void snapshotWindManager(FrameSnapshot& snap, void* windMgr) {
    if (!windMgr) return;
    using FnGetBool  = uint8_t (__attribute__((thiscall)) *)(void*);
    using FnGetFloat = float (__attribute__((thiscall)) *)(void*);
    using FnGetVec3  = const Vec3& (__attribute__((thiscall)) *)(void*);

    const Vec3& gw = reinterpret_cast<FnGetVec3>(vtblOf(windMgr)[0x2C / 4])(windMgr);
    snap.globalWindSpeed = std::sqrt(gw.x * gw.x + gw.y * gw.y + gw.z * gw.z);

    // Snapshot active WindAffector spheres from WindManager::m_windAffectors (VC7.1 std::set at +0x08).
    const uint32_t affectorCount = cfieldAt<uint32_t>(windMgr, 0x10);
    if (affectorCount == 0) return;

    const auto* head = cfieldAt<const VC71SetNode*>(windMgr, 0x0C);
    if (!head || affectorCount > 256) {
        snap.tooManyWindAffectors = true;
        return;
    }

    const VC71SetNode* cur = head->left; // begin()
    uint32_t visited = 0;
    while (cur && cur != head && !cur->isNil && visited < affectorCount) {
        ++visited;
        void* aff = cur->value;
        if (aff) {
            // IWindAffector slots: +0x3C getIsActive, +0x44 getBoundingRadius, +0x48 getAbsolutePosition
            if (reinterpret_cast<FnGetBool>(vtblOf(aff)[0x3C / 4])(aff) != 0) {
                if (snap.activeWindAffectorCount >= kMaxWindAffectors) {
                    snap.tooManyWindAffectors = true;
                    break;
                }
                const float r = reinterpret_cast<FnGetFloat>(vtblOf(aff)[0x44 / 4])(aff);
                const Vec3& pos = reinterpret_cast<FnGetVec3>(vtblOf(aff)[0x48 / 4])(aff);
                if (r > 0.0f) {
                    snap.windAffectors[snap.activeWindAffectorCount++] =
                        WindAffectorSphere{pos.x, pos.y, pos.z, r * r};
                }
            }
        }
        // Standard RB-tree in-order successor
        cur = vc71NextNode<VC71SetNode, &VC71SetNode::isNil>(cur);
    }
}

} // namespace

void snapshotDynamicLights(FrameSnapshot& snap, uint8_t* lightMgr, bool& outNoDynamicLights) {
    const auto& visibleLights = cfieldAt<VC71Vector<void*>>(lightMgr, proffsets::renddx9::kLightMgr_VisibleLightsOff);
    snap.dynLightCount = 0u;
    snap.forceAllDynamicLights = false;
    if (!visibleLights.empty()) {
        const size_t nLights = visibleLights.size();
        if (nLights > kMaxDynamicLights) {
            snap.forceAllDynamicLights = true;
        } else {
            using FnGetFloat   = float (__attribute__((thiscall)) *)(void*);
            using FnGetVec3Ptr = const Vec3* (__attribute__((thiscall)) *)(void*);
            for (size_t i = 0; i < nLights; ++i) {
                void* light = visibleLights.first[i];
                if (!light) {
                    snap.forceAllDynamicLights = true;
                    break;
                }
                void** lVt = vtblOf(light);
                const float r = reinterpret_cast<FnGetFloat>(lVt[0x90 / 4])(light);
                const Vec3* p = reinterpret_cast<FnGetVec3Ptr>(lVt[0x68 / 4])(light);
                if (!p) {
                    snap.forceAllDynamicLights = true;
                    break;
                }
                snap.dynLights[snap.dynLightCount++] = DynamicLightSphere{p->x, p->y, p->z, r};
            }
            if (snap.forceAllDynamicLights) {
                snap.dynLightCount = 0u;
            }
        }
    }
    outNoDynamicLights = !snap.forceAllDynamicLights && (snap.dynLightCount == 0u);
}

bool captureFrameSnapshot(FrameSnapshot& snap,
                          void* rendererBase,
                          uint8_t* renderer,
                          RenderQueueTableRaw* rqTable,
                          uint8_t* smr,
                          uint8_t* lightMgr,
                          bool& outNoDynamicLights) {
    using FnGetBool    = uint8_t (__attribute__((thiscall)) *)(void*);
    using FnGetPtr     = void* (__attribute__((thiscall)) *)(void*);
    using FnGetFloat   = float (__attribute__((thiscall)) *)(void*);
    using FnGetUint    = uint32_t (__attribute__((thiscall)) *)(void*);
    using FnGetVec2    = const Vec2& (__attribute__((thiscall)) *)(void*);
    using FnGetVec3    = const Vec3& (__attribute__((thiscall)) *)(void*);
    using FnGetVec3Out = Vec3* (__attribute__((thiscall)) *)(void*, Vec3*);
    using FnGetQual    = int (__attribute__((thiscall)) *)(void*, int);

    // Zero only the fixed header up to windAffectors (avoids zeroing & copying 4 KB of cold arrays every frame).
    // FrameSnapshot is static_assert'd trivially copyable & standard-layout in enqueue_internal.h.
    std::memset(static_cast<void*>(&snap), 0, offsetof(FrameSnapshot, windAffectors));

    if (reinterpret_cast<FnGetBool>(vtblOf(rendererBase)[0xAC / 4])(rendererBase)) {
        return false; // Expansion pack mode
    }

    void* mainView = reinterpret_cast<FnGetPtr>(vtblOf(rendererBase)[0x48 / 4])(rendererBase);
    void* viewDup  = reinterpret_cast<FnGetPtr>(vtblOf(rendererBase)[0x50 / 4])(rendererBase);
    if (!mainView || !viewDup) return false;

    snap.mainView  = mainView;
    snap.viewDup   = viewDup;
    snap.camMat    = *static_cast<const Mat4*>(reinterpret_cast<FnGetPtr>(vtblOf(mainView)[0x64 / 4])(mainView));
    snap.dupCamMat = *static_cast<const Mat4*>(reinterpret_cast<FnGetPtr>(vtblOf(viewDup)[0x64 / 4])(viewDup));
    snap.viewProj  = *static_cast<const Mat4*>(reinterpret_cast<FnGetPtr>(vtblOf(viewDup)[0x84 / 4])(viewDup));
    const Mat4* dupProj = static_cast<const Mat4*>(reinterpret_cast<FnGetPtr>(vtblOf(viewDup)[0x6C / 4])(viewDup));
    if (dupProj) {
        double camRelViewProjD[16] = {};
        computeCamRelViewProjD(snap.dupCamMat, *dupProj, snap.dupCamPosD, camRelViewProjD);
        for (int i = 0; i < 16; ++i) {
            snap.camRelViewProjF[i] = static_cast<float>(camRelViewProjD[i]);
        }
        snap.hasCamRelViewProjD = true;
    } else {
        snap.dupCamPosD[0] = static_cast<double>(snap.dupCamMat.m[12]);
        snap.dupCamPosD[1] = static_cast<double>(snap.dupCamMat.m[13]);
        snap.dupCamPosD[2] = static_cast<double>(snap.dupCamMat.m[14]);
        snap.hasCamRelViewProjD = false;
    }
    snap.frustum   = *static_cast<const FrustumPlanesRaw*>(reinterpret_cast<FnGetPtr>(vtblOf(viewDup)[0x74 / 4])(viewDup));
    snap.invZoom   = reinterpret_cast<FnGetFloat>(vtblOf(mainView)[0x2C / 4])(mainView);
    snap.frameOrdinal = reinterpret_cast<FnGetUint>(vtblOf(rendererBase)[0x54 / 4])(rendererBase);

    snap.lodScale = cfieldAt<float>(renderer, 0x8B0) * cfieldAt<float>(renderer, 0x84C);
    snap.shaderLodEnabled = cfieldAt<uint8_t>(renderer, 0x708) != 0;
    if (snap.shaderLodEnabled) {
        for (int i = 0; i < 4; ++i) {
            snap.shaderLodThresholds[i] = cfieldAt<float>(renderer, 0x70C + 4u * static_cast<uint32_t>(i));
        }
    }

    snap.raPath = cfieldAt<uint32_t>(renderer, 0x6CC);
    snap.useLodAsQuality = cfieldAt<uint8_t>(renderer, 0x6D0) != 0;
    snap.qualityMasksFirst = g_staticMeshQualityMasks ? g_staticMeshQualityMasks->first : nullptr;
    snap.qualityMasksCount = g_staticMeshQualityMasks ? static_cast<uint32_t>(g_staticMeshQualityMasks->size()) : 0u;

    snap.smrEnabled = cfieldAt<uint8_t>(smr, 0x04) != 0;
    snap.smrCullMaterials = cfieldAt<uint8_t>(smr, 0x60) != 0;
    snap.smrForceLod0 = cfieldAt<uint8_t>(smr, 0x94) != 0;
    snap.smrMaxLightmapLod = cfieldAt<int32_t>(smr, 0x98);
    snap.allowOvergrowth = cfieldAt<uint8_t>(renderer, 0x6A7) != 0;

    void* videoOpts = reinterpret_cast<FnGetPtr>(vtblOf(rendererBase)[0x74 / 4])(rendererBase);
    snap.qualityUsesLightmaps = videoOpts ? (reinterpret_cast<FnGetQual>(vtblOf(videoOpts)[0x04 / 4])(videoOpts, 2) > 1) : false;

    snap.staticSunColor   = reinterpret_cast<FnGetVec3>(vtblOf(lightMgr)[0x1D8 / 4])(lightMgr);
    snap.treeSunColor     = reinterpret_cast<FnGetVec3>(vtblOf(lightMgr)[0x1C8 / 4])(lightMgr);
    snap.treeAmbientColor = reinterpret_cast<FnGetVec3>(vtblOf(lightMgr)[0x40 / 4])(lightMgr);
    snap.staticSkyColor   = reinterpret_cast<FnGetVec3>(vtblOf(lightMgr)[0x1E8 / 4])(lightMgr);

    void* skyLight = reinterpret_cast<FnGetPtr>(vtblOf(lightMgr)[0x28 / 4])(lightMgr);
    if (skyLight) {
        snap.hasSkyLight = true;
        snap.skyLightDir = reinterpret_cast<FnGetVec3>(vtblOf(skyLight)[0x17C / 4])(skyLight);
        snap.skyLightColor = reinterpret_cast<FnGetVec3>(vtblOf(skyLight)[0x198 / 4])(skyLight);
    } else {
        snap.skyLightDir = Vec3{0.0f, -1.0f, 0.0f};
        snap.skyLightColor = Vec3{1.0f, 1.0f, 1.0f};
    }

    // SkinnedMesh snapshot fields
    snap.skmEnabled = cfieldAt<uint8_t>(renderer, 0x6A3) != 0;
    snap.skmLitPath = cfieldAt<uint8_t>(renderer, 0x6AB) != 0;
    snap.skmFlag69C = cfieldAt<uint8_t>(renderer, 0x69C) != 0;
    snap.skmExpansionPack = reinterpret_cast<FnGetBool>(vtblOf(renderer)[0xAC / 4])(renderer) != 0;
    void* skmRend = g_skinnedMeshRendererPtr ? *g_skinnedMeshRendererPtr : nullptr;
    snap.skmMode = (skmRend && g_skinnedMode) ? g_skinnedMode(skmRend) : 0;
    snap.skmVideoQuality = videoOpts ? static_cast<uint32_t>(reinterpret_cast<FnGetQual>(vtblOf(videoOpts)[0x04 / 4])(videoOpts, 4)) : 0u;
    snap.skmShaderLodDist = reinterpret_cast<FnGetFloat>(vtblOf(lightMgr)[0x80 / 4])(lightMgr);
    snap.skmShadowSunScalePower = reinterpret_cast<FnGetFloat>(vtblOf(lightMgr)[0x2A8 / 4])(lightMgr);
    snap.skmShadowSunHeightFade = reinterpret_cast<FnGetVec2>(vtblOf(lightMgr)[0x2C0 / 4])(lightMgr);
    snap.skmPostTime = g_rendererPostTime ? g_rendererPostTime(renderer) : 0.0;
    snap.skmFadeSeconds = g_lightMgrFadeSecs ? g_lightMgrFadeSecs(lightMgr) : 1.0;
    reinterpret_cast<FnGetVec3Out>(vtblOf(lightMgr)[0x1AC / 4])(lightMgr, &snap.skmSunColor);
    reinterpret_cast<FnGetVec3Out>(vtblOf(lightMgr)[0x1B4 / 4])(lightMgr, &snap.skmSunSpecColor);
    snap.skmSkyColor = reinterpret_cast<FnGetVec3>(vtblOf(lightMgr)[0x30 / 4])(lightMgr);
    snap.skmQualityMasksFirst = g_skinnedMeshQualityMasks ? g_skinnedMeshQualityMasks->first : nullptr;
    snap.skmQualityMasksCount = g_skinnedMeshQualityMasks ? static_cast<uint32_t>(g_skinnedMeshQualityMasks->size()) : 0u;
    snap.lightMgr = lightMgr;
    snap.fnSampleShadow = reinterpret_cast<FnSampleShadowMap>(vtblOf(lightMgr)[proffsets::renddx9::kSlot_LightMgr_SampleShadow]);
    snap.fnSampleShadowIO = reinterpret_cast<FnSampleShadowMap>(vtblOf(lightMgr)[proffsets::renddx9::kSlot_LightMgr_SampleShadowIO]);

    // Resolve local player's 1P vehicle root once per frame
    snap.localPlayer1PRoot = nullptr;
    void* pm = g_playerManagerPtr ? *g_playerManagerPtr : nullptr;
    if (pm) {
        void* player = reinterpret_cast<FnGetPtr>(vtblOf(pm)[0x30 / 4])(pm);
        if (player && reinterpret_cast<FnGetBool>(vtblOf(player)[0x184 / 4])(player)) {
            snap.localPlayer1PRoot = walkRootParent(reinterpret_cast<FnGetPtr>(vtblOf(player)[0x44 / 4])(player));
        }
    }

    snapshotWindManager(snap, g_windManagerPtr ? *g_windManagerPtr : nullptr);

    snap.transparencyQueue = rqTable->slots[1];
    snapshotDynamicLights(snap, lightMgr, outNoDynamicLights);

    // BundledMesh snapshot fields (Wave 4D)
    void* bmStateMgr = g_bmStateMgrPtr ? *g_bmStateMgrPtr : nullptr;
    snap.bmEnabled = bmStateMgr && (reinterpret_cast<FnGetBool>(vtblOf(bmStateMgr)[0x14 / 4])(bmStateMgr) != 0);
    snap.bmUseShaderLod = cfieldAt<uint8_t>(renderer, 0x708) != 0;
    if (g_bmQualityMasks && g_bmQualityMasks->first && g_bmQualityMasks->last > g_bmQualityMasks->first) {
        snap.bmQualityMasksFirst = g_bmQualityMasks->first;
        snap.bmQualityMasksCount = static_cast<uint32_t>(g_bmQualityMasks->last - g_bmQualityMasks->first);
    } else {
        snap.bmQualityMasksFirst = nullptr;
        snap.bmQualityMasksCount = 0u;
    }
    uint8_t* envOwner = g_bmEnvTexOwnerPtr ? *g_bmEnvTexOwnerPtr : nullptr;
    snap.bmEnvTex = envOwner ? cfieldAt<EngineTextureRaw*>(envOwner, 0x64) : nullptr;
    snap.valid = true;
    return true;
}

} // namespace propti::enq
