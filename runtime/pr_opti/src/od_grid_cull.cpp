#include "od_internal.h"
#include "overlap_opt.h"

#include <algorithm>

namespace propti::od {

int64_t g_ticksGridCuller = 0;
int64_t g_ticksGridPar = 0;
int64_t g_ticksGridRootOnly = 0;
uint64_t g_statGridParDispatches = 0;
uint64_t g_statGridFusedCalls = 0;
uint64_t g_statGridRootMobileCalls = 0;
uint64_t g_statGridRootFullCalls = 0;
uint64_t g_statGridFallbackCalls = 0;

namespace {

AlignedVec<void*> g_gridVecOut[kMaxWorkers];
AlignedVec<void*> g_gridDeferMain[kMaxWorkers];

struct FlatGridTask {
    uint32_t nodeIdx;
    uint32_t leafBegin;
    uint32_t leafEnd;
    bool isLeafSlice;
};
std::vector<FlatGridTask> g_flatTasks;

constexpr uint32_t kQuadChunkSize = 128u;

struct alignas(16) FusedGridCullCtx {
    FrustumSSE frustumSse;
    ObjectManagerRaw* self;
    const void* frustum;
    void* predicator;
    bool predIsFlag;
    uint32_t predMask;
    bool frustumTestEachObject;
    CullConstsRaw baseConsts;
    CullConstsRaw pcoConsts;
    CullConstsRaw subConsts;
    float cullConstVal;
    float cullConstPcoVal;
    float subCullConstVal;
    float subMinCullVal;
    const FlatBinNode* flatNodes;
    const FlatBinLeaf* flatLeaves;
    const FlatGridTask* flatTasks;
    void* cullerB;
    const QuadMirrorEntry* quadEntries;
    uint32_t quadEntryCount;
    uint32_t quadTaskCount;
    bool useQuadMirror;
    bool isParallel;
};

inline void applyGeomOpacityFast(void* geom, float fade, float baseOp) {
    auto* gb = static_cast<uint8_t*>(geom);
    if (*reinterpret_cast<const float*>(gb + 0x2C) != fade) {
        *reinterpret_cast<float*>(gb + 0x2C) = fade;
    }
    const float opacity = fade * baseOp;
    if (*reinterpret_cast<void**>(geom) == g_vtableStaticMesh) {
        if (*reinterpret_cast<const float*>(gb + 0x1E8) != opacity) {
            *reinterpret_cast<float*>(gb + 0x1E8) = opacity;
        }
    } else {
        geomSetOpacity(geom, opacity);
    }
}

inline bool fastSetCullFade(void* /*obj*/, void* geom, const Vec3& pos, float scaledRadius, const CullConstsRaw& fc) {
    const float dx = fc.cameraX - pos.x;
    const float dy = fc.cameraY - pos.y;
    const float dz = fc.cameraZ - pos.z;
    const float radiusSq = scaledRadius * scaledRadius;
    float distSq = dz * dz + dy * dy + dx * dx - radiusSq;
    if (distSq < 0.0f) distSq = 0.0f;

    const float areaTerm = radiusSq * 3.1415927f * fc.distanceCullConst;
    const float threshold = (areaTerm > fc.minCullDistance) ? areaTerm : fc.minCullDistance;
    const float outer = scaledRadius + fc.radiusBias;

    auto* gb = static_cast<uint8_t*>(geom);
    const float baseOp = *reinterpret_cast<const float*>(gb + 0x28);

    if (distSq > outer * outer || distSq > 1.2f * threshold) {
        const float cur = *reinterpret_cast<const float*>(gb + 0x2C);
        if (*reinterpret_cast<void**>(geom) == g_vtableStaticMesh) {
            if (cur != 0.0f) {
                *reinterpret_cast<float*>(gb + 0x2C) = 0.0f;
                *reinterpret_cast<float*>(gb + 0x1E8) = 0.0f;
            }
        } else {
            applyGeomOpacityFast(geom, 0.0f, baseOp);
        }
        return false;
    }

    const float inner = 0.8f * threshold;
    if (!(distSq > inner)) {
        const float cur = *reinterpret_cast<const float*>(gb + 0x2C);
        if (*reinterpret_cast<void**>(geom) == g_vtableStaticMesh) {
            if (cur != 1.0f) {
                *reinterpret_cast<float*>(gb + 0x2C) = 1.0f;
                *reinterpret_cast<float*>(gb + 0x1E8) = baseOp;
            }
        } else {
            if (cur != 1.0f) *reinterpret_cast<float*>(gb + 0x2C) = 1.0f;
            geomSetOpacity(geom, baseOp);
        }
        return true;
    }

    const float cur = *reinterpret_cast<const float*>(gb + 0x2C);
    if (!(distSq > threshold)) {
        if (!(cur < 1.0f)) {
            return cur > 0.0f;
        }
        const float target = 1.0f - (distSq - inner) / (0.2f * distSq);
        const float rateLimited = cur + 4.0f * fc.fadeStep;
        float fade = (rateLimited > target) ? rateLimited : target;
        if (fade > 1.0f) fade = 1.0f;
        applyGeomOpacityFast(geom, fade, baseOp);
        return fade > 0.0f;
    } else {
        if (!(cur > 0.0f)) {
            return false;
        }
        const float target = 1.0f - (distSq - threshold) / (0.2f * distSq);
        const float rateLimited = cur - 4.0f * fc.fadeStep;
        float fade = (rateLimited < target) ? rateLimited : target;
        if (fade < 0.0f) fade = 0.0f;
        applyGeomOpacityFast(geom, fade, baseOp);
        return fade > 0.0f;
    }
}

void fastCullChild(void* obj, const CullConstsRaw& parentC, const CullConstsRaw& parentSC,
                   const FusedGridCullCtx* ctx, std::vector<void*>& out) {
    const uint32_t flags = objectFlags(obj);
    if ((flags & 1u) != 0) return;
    if (!evalPredicateObj(obj, flags, ctx->predicator, ctx->predIsFlag, ctx->predMask)) return;

    const CullConstsRaw* selC = &parentC;
    const CullConstsRaw* selSC = &parentSC;
    CullConstsRaw localC;
    CullConstsRaw localSC;

    void* const tmpl = objectTemplate(obj);
    const uint32_t classId = tmpl ? tmplClassId(tmpl) : 0u;
    float cachedVisRad = -1.0f;
    float cachedCullScale = -1.0f;

    if (tmpl && (classId == g_cidSoldierTemplate || classId == g_cidPcoTemplate)) {
        localC = parentC;
        localSC = parentSC;
        localC.distanceCullConst = ctx->cullConstPcoVal;
        localSC.distanceCullConst = ctx->subCullConstVal;
        localSC.minCullDistance = parentC.minCullDistance * 0.25f;
        cachedVisRad = fastObjectVisualBoundingRadius(obj, flags);
        cachedCullScale = fastTmplCullRadiusScale(tmpl);
        const float thr = cachedCullScale * cachedVisRad * 0.8f;
        localC.radiusThreshold = thr;
        localSC.radiusThreshold = thr;
        selC = &localC;
        selSC = &localSC;
    }

    void* const geom = objectGeometry(obj);
    if (geom) {
        const float visRad = (cachedVisRad >= 0.0f) ? cachedVisRad : fastObjectVisualBoundingRadius(obj, flags);
        const float cullScale = (cachedCullScale >= 0.0f) ? cachedCullScale : (tmpl ? fastTmplCullRadiusScale(tmpl) : 1.0f);
        const float scaledRadius = cullScale * visRad;
        const CullConstsRaw* fc = (selC->radiusThreshold > scaledRadius) ? selSC : selC;
        const Vec3& pos = fastObjectAbsolutePosition(obj, flags);
        if (!fastSetCullFade(obj, geom, pos, scaledRadius, *fc)) return;
    }

    out.push_back(obj);

    if ((flags & 0x00800000u) != 0) {
        for (void* ch = fastObjectChild(obj); ch; ch = objectSibling(ch)) {
            fastCullChild(ch, *selC, *selSC, ctx, out);
        }
    }
}

inline void pushDeferMain(std::vector<void*>& defer, void* obj, bool whollyInside) {
    defer.push_back(reinterpret_cast<void*>(
        reinterpret_cast<uintptr_t>(obj) | (whollyInside ? static_cast<uintptr_t>(1u) : static_cast<uintptr_t>(0u))));
}

inline void fastCullRootWithBounds(void* obj, uint32_t flags, const Vec3& pos, float visRad,
                                   const FusedGridCullCtx* ctx, std::vector<void*>& out) {
    void* const tmpl = objectTemplate(obj);
    const uint32_t classId = tmpl ? tmplClassId(tmpl) : 0u;
    const bool isPcoOrSoldier = (tmpl && (classId == g_cidPcoTemplate || classId == g_cidSoldierTemplate));

    void* const geom = objectGeometry(obj);
    const bool hasChildren = (flags & 0x00800000u) != 0;

    const CullConstsRaw& baseC = isPcoOrSoldier ? ctx->pcoConsts : ctx->baseConsts;
    float thr = 0.0f;

    if (geom || hasChildren) {
        const float cullScale = tmpl ? fastTmplCullRadiusScale(tmpl) : 1.0f;
        const float scaledRadius = cullScale * visRad;
        thr = scaledRadius * 0.8f;

        if (geom) {
            if (!fastSetCullFade(obj, geom, pos, scaledRadius, baseC)) return;
        }
    }

    out.push_back(obj);

    if (hasChildren) {
        CullConstsRaw c = baseC;
        c.radiusThreshold = thr;
        CullConstsRaw sc = ctx->subConsts;
        sc.radiusThreshold = thr;
        for (void* ch = fastObjectChild(obj); ch; ch = objectSibling(ch)) {
            fastCullChild(ch, c, sc, ctx, out);
        }
    }
}

inline void fastCullRoot(void* obj, bool whollyInside, const FusedGridCullCtx* ctx, std::vector<void*>& out) {
    const uint32_t flags = objectFlags(obj);
    if ((flags & 1u) != 0) return;
    if (!evalPredicateObj(obj, flags, ctx->predicator, ctx->predIsFlag, ctx->predMask)) return;

    float visRad = 0.0f;
    Vec3 pos{};
    bool hasPos = false;
    bool hasRad = false;

    if (!whollyInside && ctx->frustumTestEachObject) {
        visRad = fastObjectVisualBoundingRadius(obj, flags);
        pos = fastObjectAbsolutePosition(obj, flags);
        hasRad = true;
        hasPos = true;
        if (!frustumTestSphereSSE<true>(ctx->frustumSse, pos.x, pos.y, pos.z, visRad)) return;
    }

    if (!hasRad) visRad = fastObjectVisualBoundingRadius(obj, flags);
    if (!hasPos) pos = fastObjectAbsolutePosition(obj, flags);
    fastCullRootWithBounds(obj, flags, pos, visRad, ctx, out);
}

inline void fastCullFlatLeaf(const FlatBinLeaf& leaf, bool whollyInside,
                             const FusedGridCullCtx* ctx, std::vector<void*>& out,
                             std::vector<void*>* deferMain) {
    void* const obj = leaf.obj;
    if (!obj) return;
    const uint32_t flags = objectFlags(obj);
    if ((flags & 1u) != 0) return;
    if (!evalPredicateObj(obj, flags, ctx->predicator, ctx->predIsFlag, ctx->predMask)) return;

    void* const geom = objectGeometry(obj);
    const bool posFresh = ((flags & 0x00080000u) == 0) && ((leaf.bits & 2u) != 0);
    const bool radFresh = (geom == leaf.geom) && ((flags & 0x00040001u) == 0) && ((leaf.bits & 4u) != 0);
    const bool hasChildren = (flags & 0x00800000u) != 0;

    // On parallel workers, defer any object that would invoke virtual lazy-updating getters,
    // non-StaticMesh geomSetOpacity, or child recursion so workers never race on shared
    // GeometryTemplate::LocalBoundingBox or parent transform chains.
    if (deferMain && (!posFresh || !radFresh || hasChildren ||
                      (geom && *reinterpret_cast<void**>(geom) != g_vtableStaticMesh))) {
        pushDeferMain(*deferMain, obj, whollyInside);
        return;
    }

    float visRad = leaf.visRad;
    Vec3 pos = leaf.pos;
    bool hasPos = posFresh;
    bool hasRad = radFresh;

    if (!whollyInside && ctx->frustumTestEachObject) {
        if (!hasRad) { visRad = objectVisualBoundingRadius(obj); hasRad = true; }
        if (!hasPos) { pos = objectAbsolutePosition(obj); hasPos = true; }
        if (!frustumTestSphereSSE<true>(ctx->frustumSse, pos.x, pos.y, pos.z, visRad)) return;
    }

    const bool isPcoOrSoldier = (leaf.bits & 1u) != 0;

    if (geom || hasChildren) {
        if (!hasRad) visRad = objectVisualBoundingRadius(obj);
        const float scaledRadius = leaf.cullScale * visRad;
        const CullConstsRaw& baseC = isPcoOrSoldier ? ctx->pcoConsts : ctx->baseConsts;

        if (geom) {
            if (!hasPos) pos = objectAbsolutePosition(obj);
            if (!fastSetCullFade(obj, geom, pos, scaledRadius, baseC)) return;
        }

        out.push_back(obj);

        if (hasChildren) {
            const float thr = scaledRadius * 0.8f;
            CullConstsRaw c = baseC;
            c.radiusThreshold = thr;
            CullConstsRaw sc = ctx->subConsts;
            sc.radiusThreshold = thr;
            for (void* ch = fastObjectChild(obj); ch; ch = objectSibling(ch)) {
                fastCullChild(ch, c, sc, ctx, out);
            }
        }
        return;
    }

    out.push_back(obj);
}

void traverseFlatBinSubtree(uint32_t startIdx, const FusedGridCullCtx* ctx,
                            std::vector<void*>& out, std::vector<void*>* deferMain) {
    const FlatBinLeaf* leaves = ctx->flatLeaves;
    walkFlatBinNodes(
        startIdx, ctx->flatNodes, ctx->frustumSse,
        [&](const FlatBinNode& n) {
            for (uint32_t li = n.leafBegin; li < n.leafEnd; ++li) {
                if (li + 4u < n.leafEnd && leaves[li + 4u].obj) {
                    _mm_prefetch(static_cast<const char*>(leaves[li + 4u].obj), _MM_HINT_T0);
                }
                fastCullFlatLeaf(leaves[li], true, ctx, out, deferMain);
            }
        },
        [&](uint32_t leafIdx) {
            fastCullFlatLeaf(leaves[leafIdx], false, ctx, out, deferMain);
        });
}

void fusedGridWorkerSlice(uint32_t begin, uint32_t end, uint32_t workerIdx, void* rawCtx) {
    auto* ctx = static_cast<FusedGridCullCtx*>(rawCtx);
    const uint32_t wIdx = (workerIdx < kMaxWorkers) ? workerIdx : 0u;
    std::vector<void*>& wOut = g_gridVecOut[wIdx].v;
    std::vector<void*>* deferMain = ctx->isParallel ? &g_gridDeferMain[wIdx].v : nullptr;

    for (uint32_t t = begin; t < end; ++t) {
        if (t < ctx->quadTaskCount) {
            if (ctx->useQuadMirror) {
                const uint32_t qBegin = t * kQuadChunkSize;
                const uint32_t qEnd = std::min<uint32_t>(qBegin + kQuadChunkSize, ctx->quadEntryCount);
                const QuadMirrorEntry* entries = ctx->quadEntries;
                for (uint32_t i = qBegin; i < qEnd; ++i) {
                    if (i + 4u < qEnd && entries[i + 4u].obj) {
                        _mm_prefetch(static_cast<const char*>(entries[i + 4u].obj), _MM_HINT_T0);
                    }
                    void* obj = entries[i].obj;
                    if (!obj) continue;
                    const uint32_t flags = objectFlags(obj);
                    if ((flags & 1u) != 0) continue;
                    if (ctx->predIsFlag && (flags & ctx->predMask) != ctx->predMask) continue;
                    if (deferMain) {
                        void* geom = objectGeometry(obj);
                        if (!objSafeForParallelPosRad(obj, flags) || (flags & 0x00800000u) != 0u ||
                            (geom && *reinterpret_cast<void**>(geom) != g_vtableStaticMesh)) {
                            pushDeferMain(*deferMain, obj, false);
                            continue;
                        }
                    }
                    const float visRad = fastObjectVisualBoundingRadius(obj, flags);
                    const Vec3& pos = fastObjectAbsolutePosition(obj, flags);
                    if (!frustumTestSphereSSE<true>(ctx->frustumSse, pos.x, pos.y, pos.z, visRad)) continue;
                    fastCullRootWithBounds(obj, flags, pos, visRad, ctx, wOut);
                }
            }
        } else {
            const uint32_t btIdx = t - ctx->quadTaskCount;
            const FlatGridTask& ft = ctx->flatTasks[btIdx];
            if (ft.isLeafSlice) {
                const FlatBinLeaf* leaves = ctx->flatLeaves;
                for (uint32_t li = ft.leafBegin; li < ft.leafEnd; ++li) {
                    if (li + 4u < ft.leafEnd && leaves[li + 4u].obj) {
                        _mm_prefetch(static_cast<const char*>(leaves[li + 4u].obj), _MM_HINT_T0);
                    }
                    fastCullFlatLeaf(leaves[li], true, ctx, wOut, deferMain);
                }
            } else {
                traverseFlatBinSubtree(ft.nodeIdx, ctx, wOut, deferMain);
            }
        }
    }
}

void runGetObjectsFromGridFast(ObjectManagerRaw* self, bool collision, const void* frustum,
                               VC71Vector<void*>* out, void* predicator,
                               uint32_t frustumTestEachObject, float unused, float fadeStep) {
    // Join any in-flight PSM::update before reading/mutating ObjectManager grids & objects
    // (e.g. when LightManager::shadowMaps calls getObjectsFromGrid before ObjectDrawer::enqueue).
    propti::joinOverlapPsm();
    if (!self || !frustum || !out || !g_mtCullPrep ||
        !g_ptrVecResize || !g_exeRendererPtr || !*g_exeRendererPtr) {
        ++g_statGridFallbackCalls;
        if (collision) g_origGetFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        else g_origGetNoCollFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        return;
    }

    bool predIsFlag = false;
    uint32_t predMask = 0;
    uint32_t predFlags = 0;
    decodeFlagPredicator(predicator, predIsFlag, predMask, &predFlags);

    void* cullerA = collision ? self->gridCuller : self->noCollisionGridCuller;
    void* cullerB = collision ? self->quadTreeCuller : self->noCollisionQuadTreeCuller;

    if (cullerA && (!g_binTreeHooksInstalled || !g_vtableBinTreeCuller || *reinterpret_cast<void**>(cullerA) != g_vtableBinTreeCuller)) {
        ++g_statGridFallbackCalls;
        if (collision) g_origGetFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        else g_origGetNoCollFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        return;
    }

    const FrustumSSE frustumSse = buildFrustumSSE(reinterpret_cast<const Plane3*>(frustum));

    const bool quadMirrorEligible =
        cullerB != nullptr &&
        g_quadTreeHooksInstalled &&
        g_vtableQuadTreeCuller &&
        *reinterpret_cast<void**>(cullerB) == g_vtableQuadTreeCuller &&
        (!predicator || predIsFlag);

    // Fast root-only no-distance-cull path (predFlags & 0x01000000: BF2FrameInterpolator, shadows, etc.).
    if ((predFlags & 0x01000000u) != 0) {
        const int64_t tr0 = g_logEnabled ? qpcNow() : 0;
        const bool testEach = (frustumTestEachObject & 0xFFu) != 0;
        const bool skipBinTree = predIsFlag && ((predMask & 0x00000008u) != 0);
        if (skipBinTree) ++g_statGridRootMobileCalls;
        else ++g_statGridRootFullCalls;

        std::vector<void*>& tmpOut = g_gridVecOut[0].v;
        tmpOut.clear();
        uint32_t partialCount = 0;

        if (!skipBinTree && cullerA) {
            FlatBinCache* cache = ensureFlatBinTree(cullerA);
            if (!cache) {
                ++g_statGridFallbackCalls;
                if (collision) g_origGetFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
                else g_origGetNoCollFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
                return;
            }
            traverseFlatBinRootOnly(*cache, frustumSse, predicator, predIsFlag, predMask, testEach, tmpOut, partialCount);
        }

        if (cullerB) {
            bool quadMirrorUsed = false;
            if (quadMirrorEligible) {
                const uint32_t expectedCount = *reinterpret_cast<const uint32_t*>(
                    static_cast<const uint8_t*>(cullerB) + proffsets::exe::kQuadTree_ObjectCountOff);
                // Snapshot entries under shared SRWLOCK and release BEFORE calling virtual
                // object getters (non-recursive SRWLOCK would self-deadlock if a virtual getter
                // lazily updates QuadTreeCuller).
                {
                    SharedSRWGuard lockGuard(&g_quadMirrorLock);
                    if (QuadMirror* m = findQuadMirrorLocked(cullerB)) {
                        if (m->entries.size() == expectedCount) {
                            g_quadMirrorScratch.assign(m->entries.begin(), m->entries.end());
                            quadMirrorUsed = true;
                        }
                    }
                }
                if (quadMirrorUsed) {
                    const QuadMirrorEntry* quadEntries = g_quadMirrorScratch.data();
                    for (uint32_t i = 0; i < expectedCount; ++i) {
                        if (i + 4u < expectedCount && quadEntries[i + 4u].obj) {
                            _mm_prefetch(static_cast<const char*>(quadEntries[i + 4u].obj), _MM_HINT_T0);
                        }
                        void* obj = quadEntries[i].obj;
                        if (!obj) continue;
                        const uint32_t flags = objectFlags(obj);
                        if (predIsFlag && (flags & predMask) != predMask) continue;
                        const float visRad = fastObjectVisualBoundingRadius(obj, flags);
                        const Vec3& pos = fastObjectAbsolutePosition(obj, flags);
                        if (!frustumTestSphereSSE<true>(frustumSse, pos.x, pos.y, pos.z, visRad)) continue;
                        ++partialCount;
                        tmpOut.push_back(obj);
                    }
                }
            }
            if (quadMirrorUsed) {
                ++g_statQuadFast;
            } else {
                ++g_statQuadFb;
                self->rendAllVisibleObjects.last = self->rendAllVisibleObjects.first;
                self->rendVisibleObjects.last = self->rendVisibleObjects.first;
                reinterpret_cast<FnCullerGetObjects>(vtblOf(cullerB)[0x34 / 4])(
                    cullerB, frustum, &self->rendVisibleObjects, &self->rendAllVisibleObjects, predicator);
                for (void** p = self->rendVisibleObjects.first; p != self->rendVisibleObjects.last; ++p) {
                    tmpOut.push_back(*p);
                }
                partialCount += static_cast<uint32_t>(self->rendAllVisibleObjects.size());
                for (void** p = self->rendAllVisibleObjects.first; p != self->rendAllVisibleObjects.last; ++p) {
                    void* obj = *p;
                    if (testEach) {
                        const uint32_t flags = objectFlags(obj);
                        const float visRad = fastObjectVisualBoundingRadius(obj, flags);
                        const Vec3& pos = fastObjectAbsolutePosition(obj, flags);
                        if (!frustumTestSphereSSE<true>(frustumSse, pos.x, pos.y, pos.z, visRad)) continue;
                    }
                    tmpOut.push_back(obj);
                }
            }
        }

        if (g_rendWhollyVisCount) *g_rendWhollyVisCount += partialCount;

        out->last = out->first;
        appendToVcVec(out, tmpOut);

        if (g_logEnabled) g_ticksGridRootOnly += (qpcNow() - tr0);
        return;
    }

    // For the worker-thread path, snapshot QuadMirror entries into persistent scratch under shared lock.
    const QuadMirrorEntry* quadEntries = nullptr;
    uint32_t quadEntryCount = 0;
    bool quadMirrorUsed = false;
    if (cullerB) {
        if (quadMirrorEligible) {
            const uint32_t expectedCount = *reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(cullerB) + proffsets::exe::kQuadTree_ObjectCountOff);
            SharedSRWGuard lockGuard(&g_quadMirrorLock);
            if (QuadMirror* m = findQuadMirrorLocked(cullerB)) {
                if (m->entries.size() == expectedCount) {
                    g_quadMirrorScratch.assign(m->entries.begin(), m->entries.end());
                    quadEntries = g_quadMirrorScratch.data();
                    quadEntryCount = expectedCount;
                    quadMirrorUsed = true;
                }
            }
        }
        if (quadMirrorUsed) ++g_statQuadFast;
        else ++g_statQuadFb;
    }

    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    ++g_statGridFusedCalls;

    const bool poolActive = (g_pool != nullptr && g_pool->active());
    const uint32_t numSlots = poolActive
        ? std::min<uint32_t>(kMaxWorkers, g_pool->workerCount() + 1u)
        : 1u;
    const uint32_t maxFlatTasks = std::max(16u, numSlots * 4u);

    // 1. Ensure FlatBinTree is up to date & split largest visible subtrees into balanced tasks.
    g_flatTasks.clear();
    FlatBinCache* flatCache = cullerA ? ensureFlatBinTree(cullerA) : nullptr;
    if (cullerA && !flatCache) {
        ++g_statGridFallbackCalls;
        if (collision) g_origGetFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        else g_origGetNoCollFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        return;
    }
    if (flatCache && !flatCache->nodes.empty()) {
        const FlatBinNode* nodes = flatCache->nodes.data();
        bool rootIn = false;
        if (frustumTestNodeSSE<true>(frustumSse, nodes[0].position.x, nodes[0].position.y, nodes[0].position.z, nodes[0].radius, rootIn)) {
            g_flatTasks.push_back(FlatGridTask{0u, nodes[0].leafBegin, nodes[0].leafEnd, rootIn});
            while (g_flatTasks.size() < maxFlatTasks) {
                int bestIdx = -1;
                uint32_t bestCount = 128u;
                for (size_t i = 0; i < g_flatTasks.size(); ++i) {
                    const FlatGridTask& ft = g_flatTasks[i];
                    const uint32_t cnt = ft.leafEnd - ft.leafBegin;
                    if (cnt > bestCount) {
                        if (ft.isLeafSlice || nodes[ft.nodeIdx].rightIdx != 0xFFFFFFFFu) {
                            bestCount = cnt;
                            bestIdx = static_cast<int>(i);
                        }
                    }
                }
                if (bestIdx < 0) break;
                const FlatGridTask ft = g_flatTasks[bestIdx];
                g_flatTasks[bestIdx] = g_flatTasks.back();
                g_flatTasks.pop_back();
                if (ft.isLeafSlice) {
                    const uint32_t mid = ft.leafBegin + ((ft.leafEnd - ft.leafBegin) >> 1);
                    g_flatTasks.push_back(FlatGridTask{0u, ft.leafBegin, mid, true});
                    g_flatTasks.push_back(FlatGridTask{0u, mid, ft.leafEnd, true});
                } else {
                    const uint32_t leftIdx = ft.nodeIdx + 1u;
                    const uint32_t rightIdx = nodes[ft.nodeIdx].rightIdx;
                    bool inL = false;
                    if (frustumTestNodeSSE<true>(frustumSse, nodes[leftIdx].position.x, nodes[leftIdx].position.y, nodes[leftIdx].position.z, nodes[leftIdx].radius, inL)) {
                        g_flatTasks.push_back(FlatGridTask{leftIdx, nodes[leftIdx].leafBegin, nodes[leftIdx].leafEnd, inL});
                    }
                    bool inR = false;
                    if (frustumTestNodeSSE<true>(frustumSse, nodes[rightIdx].position.x, nodes[rightIdx].position.y, nodes[rightIdx].position.z, nodes[rightIdx].radius, inR)) {
                        g_flatTasks.push_back(FlatGridTask{rightIdx, nodes[rightIdx].leafBegin, nodes[rightIdx].leafEnd, inR});
                    }
                }
            }
        }
    }

    const int64_t t1 = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksGridCuller += (t1 - t0);

    const uint32_t btCount = static_cast<uint32_t>(g_flatTasks.size());
    const uint32_t extraCount = (flatCache != nullptr) ? static_cast<uint32_t>(flatCache->extraLeaves.size()) : 0u;
    const bool hasQuadFallback = (cullerB != nullptr && !quadMirrorUsed);
    const bool hasQuadMirrorTask = (cullerB != nullptr && quadMirrorUsed && quadEntryCount > 0u);
    const uint32_t quadTaskCount = hasQuadMirrorTask
        ? ((quadEntryCount + kQuadChunkSize - 1u) / kQuadChunkSize)
        : 0u;
    const uint32_t totalTasks = btCount + quadTaskCount;
    if (totalTasks == 0u && extraCount == 0u && !hasQuadFallback) {
        out->last = out->first;
        return;
    }

    // 2. Build CullConsts + precomputed distanceCullConst terms once.
    using FnGetView = void* (__attribute__((thiscall)) *)(void*);
    using FnGetFloat = float (__attribute__((thiscall)) *)(void*);
    void* renderer = *g_exeRendererPtr;
    void* view = reinterpret_cast<FnGetView>(vtblOf(renderer)[0x48 / 4])(renderer);
    if (!view) {
        ++g_statGridFallbackCalls;
        if (collision) g_origGetFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        else g_origGetNoCollFromGrid(self, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
        return;
    }
    const float zoom = reinterpret_cast<FnGetFloat>(vtblOf(view)[0x28 / 4])(view);
    const float farPlane = reinterpret_cast<FnGetFloat>(vtblOf(view)[0x3C / 4])(view);
    const float minCull = self->minCullDistance;

    const auto* frBytes = static_cast<const uint8_t*>(frustum);
    CullConstsRaw baseConsts{};
    baseConsts.minCullDistance = zoom * minCull * minCull;
    baseConsts.radiusBias      = farPlane;
    baseConsts.cullConstScale  = zoom * 10.0f;
    baseConsts.cameraX         = *reinterpret_cast<const float*>(frBytes + 0x1A4);
    baseConsts.cameraY         = *reinterpret_cast<const float*>(frBytes + 0x1A8);
    baseConsts.cameraZ         = *reinterpret_cast<const float*>(frBytes + 0x1AC);
    baseConsts.fadeStep        = fadeStep;

    const float dc = self->distanceCullConst;
    const float dcPco = self->distanceCullConstPCO;
    const float cullConstVal = dc * dc * baseConsts.cullConstScale;
    const float cullConstPcoVal = dcPco * dcPco * baseConsts.cullConstScale;
    baseConsts.distanceCullConst = cullConstVal;

    CullConstsRaw pcoConsts = baseConsts;
    pcoConsts.distanceCullConst = cullConstPcoVal;

    CullConstsRaw subConsts = baseConsts;
    subConsts.distanceCullConst = cullConstVal * 0.5f;
    subConsts.minCullDistance = baseConsts.minCullDistance * 0.25f;

    for (uint32_t w = 0; w < numSlots; ++w) {
        g_gridVecOut[w].v.clear();
        g_gridDeferMain[w].v.clear();
    }

    const bool runParallel = poolActive && (totalTasks >= 2u) && (!predicator || predIsFlag);

    FusedGridCullCtx ctx{};
    ctx.frustumSse = frustumSse;
    ctx.self = self;
    ctx.frustum = frustum;
    ctx.predicator = predicator;
    ctx.predIsFlag = predIsFlag;
    ctx.predMask = predMask;
    ctx.frustumTestEachObject = (frustumTestEachObject & 0xFFu) != 0;
    ctx.baseConsts = baseConsts;
    ctx.pcoConsts = pcoConsts;
    ctx.subConsts = subConsts;
    ctx.cullConstVal = cullConstVal;
    ctx.cullConstPcoVal = cullConstPcoVal;
    ctx.subCullConstVal = subConsts.distanceCullConst;
    ctx.subMinCullVal = subConsts.minCullDistance;
    ctx.flatNodes = flatCache ? flatCache->nodes.data() : nullptr;
    ctx.flatLeaves = flatCache ? flatCache->leaves.data() : nullptr;
    ctx.flatTasks = g_flatTasks.data();
    ctx.cullerB = hasQuadMirrorTask ? cullerB : nullptr;
    ctx.quadEntries = quadEntries;
    ctx.quadEntryCount = quadEntryCount;
    ctx.quadTaskCount = quadTaskCount;
    ctx.useQuadMirror = quadMirrorUsed;
    ctx.isParallel = runParallel;

    if (runParallel) {
        ++g_statGridParDispatches;
        // totalTasks is already pre-chunked into subtree + quad slices; minGrain=1 balances uneven subtrees.
        g_pool->parallelFor(totalTasks, 1u, &fusedGridWorkerSlice, &ctx);
        std::vector<void*>& out0 = g_gridVecOut[0].v;
        for (uint32_t w = 0; w < numSlots; ++w) {
            for (void* raw : g_gridDeferMain[w].v) {
                const uintptr_t bits = reinterpret_cast<uintptr_t>(raw);
                void* obj = reinterpret_cast<void*>(bits & ~static_cast<uintptr_t>(1u));
                const bool whollyInside = (bits & static_cast<uintptr_t>(1u)) != 0u;
                fastCullRoot(obj, whollyInside, &ctx, out0);
            }
        }
    } else if (totalTasks > 0u) {
        fusedGridWorkerSlice(0, totalTasks, 0, &ctx);
    }

    // Run non-mirrored cullerB fallback strictly on the main thread so workers never mutate
    // self->rendVisibleObjects / self->rendAllVisibleObjects concurrently.
    if (hasQuadFallback) {
        std::vector<void*>& out0 = g_gridVecOut[0].v;
        self->rendAllVisibleObjects.last = self->rendAllVisibleObjects.first;
        self->rendVisibleObjects.last = self->rendVisibleObjects.first;
        reinterpret_cast<FnCullerGetObjects>(vtblOf(cullerB)[0x34 / 4])(
            cullerB, frustum, &self->rendVisibleObjects, &self->rendAllVisibleObjects, predicator);
        for (void** p = self->rendVisibleObjects.first; p != self->rendVisibleObjects.last; ++p) {
            fastCullRoot(*p, true, &ctx, out0);
        }
        for (void** p = self->rendAllVisibleObjects.first; p != self->rendAllVisibleObjects.last; ++p) {
            fastCullRoot(*p, false, &ctx, out0);
        }
    }

    if (extraCount > 0u) {
        const FlatBinLeaf* extraLeaves = flatCache->extraLeaves.data();
        std::vector<void*>& out0 = g_gridVecOut[0].v;
        for (uint32_t i = 0; i < extraCount; ++i) {
            if (i + 4u < extraCount && extraLeaves[i + 4u].obj) {
                _mm_prefetch(static_cast<const char*>(extraLeaves[i + 4u].obj), _MM_HINT_T0);
            }
            fastCullFlatLeaf(extraLeaves[i], false, &ctx, out0, nullptr);
        }
    }

    // 3. Deterministic concatenation into `out` (zero alloc once capacity warms up).
    uint32_t totalOut = 0;
    for (uint32_t w = 0; w < numSlots; ++w) {
        totalOut += static_cast<uint32_t>(g_gridVecOut[w].v.size());
    }

    const size_t outCap = out->first ? static_cast<size_t>(out->end - out->first) : 0u;
    if (totalOut > outCap) {
        g_ptrVecResize(out, totalOut, nullptr);
    } else {
        out->last = out->first + totalOut;
    }

    void** dst = out->first;
    for (uint32_t w = 0; w < numSlots; ++w) {
        const size_t cnt = g_gridVecOut[w].v.size();
        if (cnt > 0) {
            std::memcpy(dst, g_gridVecOut[w].v.data(), cnt * sizeof(void*));
            dst += cnt;
        }
    }

    if (g_rendCulledObjCount) *g_rendCulledObjCount += totalOut;
    if (g_logEnabled) g_ticksGridPar += (qpcNow() - t1);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookGetObjectsFromGrid(ObjectManagerRaw* self, const void* frustum,
                                                                    VC71Vector<void*>* out, void* predicator,
                                                                    uint32_t frustumTestEachObject,
                                                                    float unused, float fadeStep) {
    runGetObjectsFromGridFast(self, true, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookGetNoCollisionObjectsFromGrid(ObjectManagerRaw* self, const void* frustum,
                                                                               VC71Vector<void*>* out, void* predicator,
                                                                               uint32_t frustumTestEachObject,
                                                                               float unused, float fadeStep) {
    runGetObjectsFromGridFast(self, false, frustum, out, predicator, frustumTestEachObject, unused, fadeStep);
}

} // namespace

void reserveGridCullArenas() {
    g_flatTasks.reserve(std::max<size_t>(64u, static_cast<size_t>(kMaxWorkers) * 4u));
    for (uint32_t w = 0; w < kMaxWorkers; ++w) {
        g_gridVecOut[w].v.reserve(2048);
        g_gridDeferMain[w].v.reserve(256);
    }
}

int installGridCullHooks(uint8_t* exeBase, LogFn logFn) {
    using namespace proffsets::exe;
    int okGrid = 0;
    void* origG1 = nullptr;
    void* origG2 = nullptr;
    if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_ObjectManager), kSlot_ObjMgr_GetFromGrid,
                           exeBase, kFn_ObjMgr_GetFromGrid,
                           reinterpret_cast<void*>(&hookGetObjectsFromGrid), &origG1,
                           logFn, "ObjMgr::getFromGrid")) {
        g_origGetFromGrid = reinterpret_cast<FnGetFromGrid>(origG1);
        ++okGrid;
    }
    if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_ObjectManager), kSlot_ObjMgr_GetNoCollFromGrid,
                           exeBase, kFn_ObjMgr_GetNoCollFromGrid,
                           reinterpret_cast<void*>(&hookGetNoCollisionObjectsFromGrid), &origG2,
                           logFn, "ObjMgr::getNoCollFromGrid")) {
        g_origGetNoCollFromGrid = reinterpret_cast<FnGetFromGrid>(origG2);
        ++okGrid;
    }
    return okGrid;
}

} // namespace propti::od
