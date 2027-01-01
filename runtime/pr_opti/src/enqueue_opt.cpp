#include "enqueue_internal.h"

#include <algorithm>

#include "lod_fade_opt.h"
#include "overlap_opt.h"

namespace propti::enq {

uint8_t* g_rendBase = nullptr;
uint8_t* g_exeBase = nullptr;
ThreadPool* g_pool = nullptr;
bool g_mtEnqueue = false;
bool g_logEnabled = false;

FnEnqueueOrig         g_origEnqueue = nullptr;
FnPoolAcquire         g_poolAcquire = nullptr;
FnRenderQueueAdd      g_renderQueueAdd = nullptr;
FnFindShaderBits      g_findShaderBits = nullptr;
FnFindShaderBits      g_skinnedFindShaderBits = nullptr;
FnMat4FullInvert      g_mat4FullInvert = nullptr;
FnMeshBoundsFinalize  g_meshBoundsFinalize = nullptr;
FnSkinnedUpdateHeight g_skinnedUpdateHeight = nullptr;
FnSkinnedUpdateLod    g_skinnedUpdateLod = nullptr;
FnSkinnedUpdateBones  g_skinnedUpdateBones = nullptr;
FnSkinnedMode         g_skinnedMode = nullptr;
FnRendererPostTime    g_rendererPostTime = nullptr;
FnLightMgrFadeSecs    g_lightMgrFadeSecs = nullptr;
FnBmUpdate            g_bmUpdateHeight = nullptr;
FnBmAnimIndex         g_bmAnimIndex = nullptr;
FnBmUpdate            g_bmUpdateLod = nullptr;
FnBmTmplGetShader     g_bmTmplGetShader = nullptr;
FnGetZeroMat          g_fnGetZeroMat = nullptr;
void**                g_bmStateMgrPtr = nullptr;
const VC71Vector<uint32_t>* g_bmQualityMasks = nullptr;
uint8_t**             g_bmEnvTexOwnerPtr = nullptr;
const Mat4*           g_bmZeroMatCached = nullptr;

void* g_vtableStaticMesh = nullptr;
void* g_vtableBundledMesh = nullptr;
void* g_vtableSkinnedMesh = nullptr;

void** g_rendererBasePtr = nullptr;
void** g_rendererPtr = nullptr;
RenderEntryPoolRaw** g_renderEntryPoolPtr = nullptr;
RenderQueueTableRaw** g_renderQueuesPtr = nullptr;
uint8_t** g_staticMeshRendererPtr = nullptr;
uint8_t** g_skinnedMeshRendererPtr = nullptr;
uint8_t** g_lightManagerPtr = nullptr;
void** g_playerManagerPtr = nullptr;
void** g_windManagerPtr = nullptr;

const uint32_t* g_shaderComboFlags = nullptr;
VC71Vector<uint32_t>* g_staticMeshQualityMasks = nullptr;
VC71Vector<uint32_t>* g_skinnedMeshQualityMasks = nullptr;

uint64_t g_statDynLightKeptFast = 0;
uint64_t g_statDynLightHitFb = 0;

WorkerScratch g_workerScratch[kMaxWorkers];
std::vector<uint8_t*> g_staticBatch;
std::vector<SkinnedWorkItem> g_skinnedBatch;

namespace {

FrameSnapshot g_cachedSnap{};
std::vector<FallbackItem> g_mainFallback;

uint64_t g_statCalls = 0;
uint64_t g_statStaticFast = 0;
uint64_t g_statStaticEntries = 0;
uint64_t g_statStaticFallback = 0;
uint64_t g_statSkinnedPrepped = 0;
uint64_t g_statBundledCount = 0;
uint64_t g_statBmFast = 0;
uint64_t g_statBmFallback = 0;
uint64_t g_statSkinnedCount = 0;
uint64_t g_statOtherCount = 0;
uint64_t g_statHeightProbesRun = 0;
uint64_t g_statHeightProbesSkipped = 0;
uint64_t g_statHpNew = 0;
uint64_t g_statHpMiss = 0;
uint64_t g_statHpUrgent = 0;
uint64_t g_statHpAged = 0;
uint64_t g_statExtFast = 0;
uint64_t g_statExtFallback = 0;
uint64_t g_statExtFbWind = 0;
uint64_t g_statExtFbLm = 0;
uint64_t g_statExtFbLod = 0;
uint64_t g_statDynLightFrames = 0;
uint32_t g_statDynLightMaxCount = 0;
bool     g_statDynLightSampleSet = false;
DynamicLightSphere g_statDynLightSample{};

int64_t g_ticksTotal = 0;
int64_t g_ticksClassify = 0;
int64_t g_ticksHeightProbe = 0;
int64_t g_ticksParallel = 0;
int64_t g_ticksMerge = 0;
int64_t g_ticksFallbackStatic = 0;
int64_t g_ticksFallbackLoop = 0;

// Spatial-temporal height-probe cache for SkinnedMesh & BundledMesh.
// Zero-initialized (.bss) per Phase A.
struct HeightProbeSlot {
    void* ptr = nullptr;
    uint32_t lastSeenFrame = 0;
    double lastTime = 0.0;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

constexpr uint32_t kHeightSetMask = 1023u; // 1024 sets x 4 ways = 4096 slots (~128 KB)
constexpr uint32_t kHeightWays = 4u;
HeightProbeSlot g_heightCache[(kHeightSetMask + 1u) * kHeightWays];

namespace {

// Generation-stamped pointer set prevents the same StaticMesh*/SkinnedMesh* from being
// pushed twice across visibleSet + drawSet or external batches (which would let two
// workers mutate the same geometry concurrently).
struct SeenBatchSlot {
    void* ptr = nullptr;
    uint32_t gen = 0;
};
std::vector<SeenBatchSlot> g_seenBatch;
uint32_t g_seenBatchGen = 0u;

uint32_t beginSeenBatch() {
    if (g_seenBatch.empty()) {
        g_seenBatch.resize(16384u);
    }
    if (++g_seenBatchGen == 0u) {
        std::fill(g_seenBatch.begin(), g_seenBatch.end(), SeenBatchSlot{});
        g_seenBatchGen = 1u;
    }
    return g_seenBatchGen;
}

inline bool markBatchGeomUnique(void* g, uint32_t seenGen, size_t activeCount) {
    if (activeCount + 1u >= (g_seenBatch.size() >> 1)) {
        return false; // table nearly full -> send to main-thread fallback safely
    }
    const size_t mask = g_seenBatch.size() - 1u;
    size_t h = (reinterpret_cast<uintptr_t>(g) * 2654435761u >> 4) & mask;
    for (;;) {
        SeenBatchSlot& sl = g_seenBatch[h];
        if (sl.gen != seenGen) {
            sl.ptr = g;
            sl.gen = seenGen;
            return true;
        }
        if (sl.ptr == g) return false;
        h = (h + 1u) & mask;
    }
}

struct ScopedLodScaleOverride {
    uint8_t* renderer = nullptr;
    float origSm = 1.0f;
    float origBm = 1.0f;
    bool active = false;

    explicit ScopedLodScaleOverride(uint8_t* r) noexcept {
        const float s = lodfade::getLodScale();
        if (r && std::fabs(s - 1.0f) > 1e-4f) {
            renderer = r;
            origSm = cfieldAt<float>(r, 0x8B0);
            origBm = cfieldAt<float>(r, 0x8B4);
            fieldAt<float>(r, 0x8B0) = origSm * s;
            fieldAt<float>(r, 0x8B4) = origBm * s;
            active = true;
        }
    }

    ~ScopedLodScaleOverride() noexcept {
        if (active) {
            fieldAt<float>(renderer, 0x8B0) = origSm;
            fieldAt<float>(renderer, 0x8B4) = origBm;
        }
    }
};

inline VC71Vector<void*>* getTransQueueVec(void* transQueue) noexcept {
    if (!transQueue) return nullptr;
    return reinterpret_cast<VC71Vector<void*>*>(
        static_cast<uint8_t*>(transQueue) + proffsets::renddx9::kRenderQueue_EntriesOff);
}

inline bool isEntryInTransSlice(const void* entry, const VC71Vector<void*>* tvec,
                                size_t beginIdx, size_t endIdx) noexcept {
    if (!tvec || !tvec->first || endIdx <= beginIdx) return false;
    for (size_t i = beginIdx; i < endIdx; ++i) {
        if (tvec->first[i] == entry) return true;
    }
    return false;
}

inline void trimTransQueue(VC71Vector<void*>* tvec, size_t targetSize) noexcept {
    if (!tvec || !tvec->first) return;
    if (tvec->size() > targetSize) {
        tvec->last = tvec->first + targetSize;
    }
}

bool tryDrawSmoothStaticMesh(uint8_t* sm, void* renderView, void* occluder,
                             const FrameSnapshot& snap, RenderEntryPoolRaw* pool) {
    if (!lodfade::isEnabled() || !sm || !pool) return false;
    if (snap.smrForceLod0) return false;
    if (cfieldAt<uint8_t>(sm, 0x357) != 0) return false; // explicit LOD
    if (cfieldAt<float>(sm, 0x1E8) < 1.0f) return false; // already transparent

    const uint8_t* tmpl = cfieldAt<const uint8_t*>(sm, 0x280);
    if (!tmpl || !cfieldAt<void*>(tmpl, 0x154)) return false;
    // Skip roads (+0x29C), water (+0x2A4), glowing (+0x2A5).
    // Note: StaticObjects.con trees/bushes (m_isVegetation +0x29E) ARE allowed here because
    // Overgrowth trees never pass through ObjectDrawer::enqueue (OverGrowth::render draws them).
    if (cfieldAt<uint8_t>(tmpl, 0x29C) != 0 ||
        cfieldAt<uint8_t>(tmpl, 0x2A4) != 0 ||
        cfieldAt<uint8_t>(tmpl, 0x2A5) != 0) {
        return false;
    }

    const Mat4* transform = cfieldAt<const Mat4*>(sm, 0x284);
    const float* radii = cfieldAt<const float*>(sm, 0x360);
    if (!transform || !radii) return false;

    const uint32_t geomIdx = cfieldAt<uint32_t>(sm, 0x314);
    const uint32_t curLod  = cfieldAt<uint32_t>(sm, 0x318);
    const uint32_t lastFrameDrawn = cfieldAt<uint32_t>(sm, 0x20);

    const float worldPos[3] = { transform->m[12], transform->m[13], transform->m[14] };
    const float dx = snap.camMat.m[12] - worldPos[0];
    const float dy = snap.camMat.m[13] - worldPos[1];
    const float dz = snap.camMat.m[14] - worldPos[2];
    const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
    const float lodDistance = snap.invZoom * distance - radii[geomIdx];

    const bool isActive = lodfade::isMeshTransitionActive(sm);
    uint32_t desiredLod = curLod;
    if (!lodfade::computeStaticMeshDesiredLod(sm, tmpl, lodDistance, snap.lodScale,
                                              geomIdx, curLod, isActive, desiredLod)) {
        return false;
    }

    using FnGetLodCount = int (__attribute__((thiscall)) *)(void*);
    const int rawLodCount = reinterpret_cast<FnGetLodCount>(vtblOf(sm)[0x80 / 4])(sm);
    if (rawLodCount <= 0) return false;
    const uint32_t lodCount = static_cast<uint32_t>(rawLodCount);

    uint32_t fromLod = 0;
    uint32_t toLod = 0;
    float progress = 0.0f;
    if (!lodfade::evaluateTransition(sm, tmpl, geomIdx, lodCount, curLod, desiredLod, lastFrameDrawn,
                                     /*isBundledMesh=*/false, distance, worldPos, snap.viewProj.m,
                                     fromLod, toLod, progress)) {
        return false;
    }

    using FnSetLod = void (__attribute__((thiscall)) *)(void*, int);
    auto fnSetLod = reinterpret_cast<FnSetLod>(vtblOf(sm)[0x78 / 4]);
    auto fnDraw   = reinterpret_cast<FnGeomDraw>(vtblOf(sm)[0x18 / 4]);
    VC71Vector<void*>* tvec = getTransQueueVec(snap.transparencyQueue);

    if (fromLod == lodfade::kCullFadeInLod) {
        // Single-pass 0% -> 100% cull-distance fade-in (e.g. StaticObjects.con trees/props/buildings)
        const uint32_t poolBefore = pool->next;
        const size_t transBefore = tvec ? tvec->size() : 0u;
        fnSetLod(sm, static_cast<int>(toLod));
        fnDraw(sm, renderView, occluder, 1);
        const uint32_t poolAfter = pool->next;
        const size_t transAfter = tvec ? tvec->size() : 0u;

        if (pool->entries.first) {
            for (uint32_t s = poolBefore; s < poolAfter; ++s) {
                uint8_t* entry = pool->entries.first[s];
                if (!entry) continue;
                if (isEntryInTransSlice(entry, tvec, transBefore, transAfter)) continue;
                if (cfieldAt<void*>(entry, 0x000) && cfieldAt<void*>(entry, 0x138) &&
                    cfieldAt<uint32_t>(entry, 0x13C) == 0u) {
                    lodfade::tagEntryFade(entry, progress);
                }
            }
        }
        fieldAt<uint8_t>(sm, 0x357) = 0u;
        return true;
    }

    // Pass 1: Outgoing LOD (fromLod) -> signedFade = -progress
    const uint32_t poolBefore1 = pool->next;
    const size_t transBefore1 = tvec ? tvec->size() : 0u;
    fnSetLod(sm, static_cast<int>(fromLod));
    fnDraw(sm, renderView, occluder, 1);
    const uint32_t poolAfter1 = pool->next;
    const size_t transAfter1 = tvec ? tvec->size() : 0u;

    if (pool->entries.first) {
        for (uint32_t s = poolBefore1; s < poolAfter1; ++s) {
            uint8_t* entry = pool->entries.first[s];
            if (!entry) continue;
            if (isEntryInTransSlice(entry, tvec, transBefore1, transAfter1)) continue;
            if (cfieldAt<void*>(entry, 0x000) && cfieldAt<void*>(entry, 0x138) &&
                cfieldAt<uint32_t>(entry, 0x13C) == 0u) {
                lodfade::tagEntryFade(entry, -progress);
            }
        }
    }
    if (progress >= 0.5f && transAfter1 > transBefore1) {
        trimTransQueue(tvec, transBefore1);
    }

    // Pass 2: Incoming LOD (toLod) -> signedFade = +progress
    const uint32_t poolBefore2 = pool->next;
    const size_t transBefore2 = tvec ? tvec->size() : 0u;
    fnSetLod(sm, static_cast<int>(toLod));
    fnDraw(sm, renderView, occluder, 1);
    const uint32_t poolAfter2 = pool->next;
    const size_t transAfter2 = tvec ? tvec->size() : 0u;

    if (pool->entries.first) {
        for (uint32_t s = poolBefore2; s < poolAfter2; ++s) {
            uint8_t* entry = pool->entries.first[s];
            if (!entry) continue;
            if (isEntryInTransSlice(entry, tvec, transBefore2, transAfter2)) continue;
            if (cfieldAt<void*>(entry, 0x000) && cfieldAt<void*>(entry, 0x138) &&
                cfieldAt<uint32_t>(entry, 0x13C) == 0u) {
                lodfade::tagEntryFade(entry, progress);
            }
        }
    }
    if (progress < 0.5f && transAfter2 > transBefore2) {
        trimTransQueue(tvec, transBefore2);
    }

    // Restore automatic LOD selection (mesh remains cleanly at toLod)
    fieldAt<uint8_t>(sm, 0x357) = 0u;
    return true;
}

bool tryDrawSmoothBundledMesh(uint8_t* bm, void* renderView, void* occluder,
                              uint8_t* renderer, const FrameSnapshot& snap, RenderEntryPoolRaw* pool) {
    if (!lodfade::isEnabled() || !bm || !renderer || !pool) return false;
    if (cfieldAt<uint8_t>(bm, 0x2DE) != 0) return false;       // explicit LOD
    if (cfieldAt<float>(bm, 0x1E4) < 1.0f) return false;       // mesh-wide transparent
    if (cfieldAt<uint32_t>(bm, 0x268) != 0xBF800000u) return false; // 1P custom FOV

    const uint8_t* tmpl = cfieldAt<const uint8_t*>(bm, 0x258);
    if (!tmpl || cfieldAt<uint8_t>(tmpl, 0x4C) == 0) return false;
    const Mat4* const* parts = cfieldAt<const Mat4* const*>(bm, 0x25C);
    if (!parts || !parts[0]) return false;

    // Exclude local player's 1P vehicle/weapon root
    if (snap.localPlayer1PRoot) {
        void* owner = cfieldAt<void*>(bm, 0x2AC);
        if (owner) {
            void* root = ((cfieldAt<uint8_t>(owner, 0x07) & 1u) != 0)
                ? owner
                : (cfieldAt<void*>(owner, 0x0C) ? cfieldAt<void*>(owner, 0x0C) : walkRootParent(owner));
            if (root == snap.localPlayer1PRoot) return false;
        }
    }

    const Mat4* rootMat = parts[0];
    const float dx = snap.camMat.m[12] - rootMat->m[12];
    const float dy = snap.camMat.m[13] - rootMat->m[13];
    const float dz = snap.camMat.m[14] - rootMat->m[14];
    const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);

    const float bmLodScale = cfieldAt<float>(renderer, 0x84C) * cfieldAt<float>(renderer, 0x8B4);
    const uint32_t geomIdx = cfieldAt<uint32_t>(bm, 0x28C);
    const uint32_t curLod  = cfieldAt<uint32_t>(bm, 0x290);
    const uint32_t lastFrameDrawn = cfieldAt<uint32_t>(bm, 0x20);

    const bool isActive = lodfade::isMeshTransitionActive(bm);
    uint32_t desiredLod = curLod;
    if (!lodfade::computeBundledMeshDesiredLod(bm, tmpl, distance, snap.invZoom, bmLodScale,
                                               geomIdx, curLod, isActive, desiredLod)) {
        return false;
    }

    using FnGetLodCount = int (__attribute__((thiscall)) *)(void*);
    const int rawLodCount = reinterpret_cast<FnGetLodCount>(vtblOf(bm)[0x80 / 4])(bm);
    if (rawLodCount <= 0) return false;
    const uint32_t lodCount = static_cast<uint32_t>(rawLodCount);

    const float bmWorldPos[3] = { rootMat->m[12], rootMat->m[13], rootMat->m[14] };
    uint32_t fromLod = 0;
    uint32_t toLod = 0;
    float progress = 0.0f;
    if (!lodfade::evaluateTransition(bm, tmpl, geomIdx, lodCount, curLod, desiredLod, lastFrameDrawn,
                                     /*isBundledMesh=*/true, distance, bmWorldPos, snap.viewProj.m,
                                     fromLod, toLod, progress)) {
        return false;
    }

    using FnSetLod = void (__attribute__((thiscall)) *)(void*, int);
    auto fnSetLod = reinterpret_cast<FnSetLod>(vtblOf(bm)[0x78 / 4]);
    auto fnDraw   = reinterpret_cast<FnGeomDraw>(vtblOf(bm)[0x18 / 4]);
    VC71Vector<void*>* tvec = getTransQueueVec(snap.transparencyQueue);

    // Pass 1: Outgoing LOD (fromLod) -> signedFade = -progress
    const uint32_t poolBefore1 = pool->next;
    const size_t transBefore1 = tvec ? tvec->size() : 0u;
    fnSetLod(bm, static_cast<int>(fromLod));
    fnDraw(bm, renderView, occluder, 1);
    const uint32_t poolAfter1 = pool->next;
    const size_t transAfter1 = tvec ? tvec->size() : 0u;

    // Preserve Pass 1's RaObjectParameters (+0x34, including geomBones.b = fromLod partCount)
    void* objCopy = lodfade::allocBundledObjParamCopy(bm + 0x34);
    if (!objCopy) {
        fieldAt<uint8_t>(bm, 0x2DE) = 0u;
        fieldAt<uint32_t>(bm, 0x2E0) = snap.frameOrdinal;
        return true; // Pass 1 already rendered cleanly without dither
    }

    if (pool->entries.first) {
        for (uint32_t s = poolBefore1; s < poolAfter1; ++s) {
            uint8_t* entry = pool->entries.first[s];
            if (!entry) continue;
            if (cfieldAt<void*>(entry, 0x118) == bm + 0x34) {
                fieldAt<void*>(entry, 0x118) = objCopy;
            }
            if (isEntryInTransSlice(entry, tvec, transBefore1, transAfter1)) continue;
            void* mat = cfieldAt<void*>(entry, 0x000);
            if (mat && cfieldAt<void*>(entry, 0x138) &&
                cfieldAt<uint32_t>(entry, 0x13C) == 0u &&
                cfieldAt<uint32_t>(mat, 0x160) != 1u) {
                lodfade::tagEntryFade(entry, -progress);
            }
        }
    }
    if (progress >= 0.5f && transAfter1 > transBefore1) {
        trimTransQueue(tvec, transBefore1);
    }

    // Pass 2: Incoming LOD (toLod) -> signedFade = +progress
    const uint32_t poolBefore2 = pool->next;
    const size_t transBefore2 = tvec ? tvec->size() : 0u;
    fnSetLod(bm, static_cast<int>(toLod));
    fnDraw(bm, renderView, occluder, 1);
    const uint32_t poolAfter2 = pool->next;
    const size_t transAfter2 = tvec ? tvec->size() : 0u;

    if (pool->entries.first) {
        for (uint32_t s = poolBefore2; s < poolAfter2; ++s) {
            uint8_t* entry = pool->entries.first[s];
            if (!entry) continue;
            if (isEntryInTransSlice(entry, tvec, transBefore2, transAfter2)) continue;
            void* mat = cfieldAt<void*>(entry, 0x000);
            if (mat && cfieldAt<void*>(entry, 0x138) &&
                cfieldAt<uint32_t>(entry, 0x13C) == 0u &&
                cfieldAt<uint32_t>(mat, 0x160) != 1u) {
                lodfade::tagEntryFade(entry, progress);
            }
        }
    }
    if (progress < 0.5f && transAfter2 > transBefore2) {
        trimTransQueue(tvec, transBefore2);
    }

    // Restore automatic LOD selection (mesh remains cleanly at toLod)
    fieldAt<uint8_t>(bm, 0x2DE) = 0u;
    fieldAt<uint32_t>(bm, 0x2E0) = snap.frameOrdinal;
    return true;
}

} // namespace

PR_HOOK_ALIGN void __attribute__((thiscall)) hookObjectDrawerEnqueue(ObjectDrawerRaw* self, float time) {
    onEnqueueBeginOverlapHook();
    if (!self || !self->updateVisibleHasRun || !self->byte0E) {
        g_origEnqueue(self, time);
        onEnqueueEndOverlapHook();
        return;
    }

    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    ++g_statCalls;

    void* rendererBase = g_rendererBasePtr ? *g_rendererBasePtr : nullptr;
    uint8_t* renderer  = g_rendererPtr ? static_cast<uint8_t*>(*g_rendererPtr) : nullptr;
    RenderEntryPoolRaw* pool = g_renderEntryPoolPtr ? *g_renderEntryPoolPtr : nullptr;
    RenderQueueTableRaw* rqTable = g_renderQueuesPtr ? *g_renderQueuesPtr : nullptr;
    uint8_t* smr = g_staticMeshRendererPtr ? *g_staticMeshRendererPtr : nullptr;
    uint8_t* lightMgr = g_lightManagerPtr ? *g_lightManagerPtr : nullptr;

    if (!rendererBase || !renderer || !pool || !rqTable || !smr || !lightMgr) {
        g_origEnqueue(self, time);
        onEnqueueEndOverlapHook();
        return;
    }

    using FnGetUint = uint32_t (__attribute__((thiscall)) *)(void*);
    const uint32_t curFrameOrd = reinterpret_cast<FnGetUint>(vtblOf(rendererBase)[0x54 / 4])(rendererBase);
    const bool isSameFrameAsCached = (g_cachedSnap.valid && g_cachedSnap.frameOrdinal == curFrameOrd);
    if (isSameFrameAsCached &&
        self->renderView != g_cachedSnap.mainView && self->renderView != g_cachedSnap.viewDup) {
        g_origEnqueue(self, time);
        onEnqueueEndOverlapHook();
        return;
    }

    // Optional StaticMesh/BundledMesh LOD distance multiplier (RAII-restored on exit)
    ScopedLodScaleOverride lodScaleGuard(renderer);

    FrameSnapshot& snap = g_cachedSnap;
    bool noDynamicLights = false;
    if (!captureFrameSnapshot(snap, rendererBase, renderer, rqTable, smr, lightMgr, noDynamicLights)) {
        snap.valid = false;
        g_origEnqueue(self, time);
        onEnqueueEndOverlapHook();
        return;
    }

    if (lodfade::isEnabled() && !isSameFrameAsCached) {
        lodfade::beginFrame(snap.frameOrdinal, snap.invZoom, time,
                            snap.camMat.m[8], snap.camMat.m[9], snap.camMat.m[10]);
    }

    // Consume completion flags exactly as retail slot_0x18 does.
    self->updateVisibleHasRun = 0;
    self->byte0E = 0;

    using FnGetBool = uint8_t (__attribute__((thiscall)) *)(void*);
    using FnGetPtr  = void* (__attribute__((thiscall)) *)(void*);
    const uint32_t skmLightDebugMode = *reinterpret_cast<const uint32_t*>(
        g_rendBase + proffsets::renddx9::kGlobal_SkmLightDebugMode);
    if (!noDynamicLights) {
        ++g_statDynLightFrames;
        if (g_logEnabled) {
            if (snap.dynLightCount > g_statDynLightMaxCount) {
                g_statDynLightMaxCount = snap.dynLightCount;
            }
            if (!g_statDynLightSampleSet && snap.dynLightCount > 0u) {
                g_statDynLightSample = snap.dynLights[0];
                g_statDynLightSampleSet = true;
            }
        }
    }
    const bool allowSkinnedFast =
        (snap.frameOrdinal > 5) && snap.skmEnabled && snap.skmLitPath &&
        !snap.skmFlag69C && skmLightDebugMode == 0 &&
        snap.skmQualityMasksFirst != nullptr && g_skinnedFindShaderBits != nullptr &&
        snap.fnSampleShadow != nullptr && snap.fnSampleShadowIO != nullptr;

    g_staticBatch.clear();
    g_skinnedBatch.clear();
    g_mainFallback.clear();

    const uint32_t seenGen = beginSeenBatch();

    uint32_t probesThisFrame = 0;

    auto classifySet = [&](const VC71Vector<void*>& set) {
        if (set.empty()) return;
        void* const* cur = set.first;
        void* const* end = set.last;
        for (; cur != end; ++cur) {
            if (cur + 8 < end && cur[8]) {
                _mm_prefetch(static_cast<const char*>(cur[8]), _MM_HINT_T0);
            }
            if (cur + 4 < end && cur[4]) {
                void* pgeom = cfieldAt<void*>(cur[4], 0x38);
                if (pgeom) {
                    _mm_prefetch(static_cast<const char*>(pgeom), _MM_HINT_T0);
                }
            }
            void* obj = *cur;
            if (!obj) continue;
            const uint32_t flags = cfieldAt<uint32_t>(obj, 0x04);
            if ((flags & 1u) != 0 || (flags & 2u) == 0) continue;

            void* geom = cfieldAt<void*>(obj, 0x38);
            while (geom) {
                void* vptr = *reinterpret_cast<void**>(geom);
                void* nextGeom = nullptr;

                if (vptr == g_vtableStaticMesh) {
                    uint8_t* sm = static_cast<uint8_t*>(geom);
                    if (lodfade::hasActiveMeshTransitions() && lodfade::isMeshTransitionActive(sm)) {
                        if (markBatchGeomUnique(sm, seenGen, g_staticBatch.size() + g_skinnedBatch.size())) {
                            g_mainFallback.push_back(FallbackItem{geom, 1});
                        }
                    } else if (markBatchGeomUnique(sm, seenGen, g_staticBatch.size() + g_skinnedBatch.size())) {
                        g_staticBatch.push_back(sm);
                    } else {
                        g_mainFallback.push_back(FallbackItem{geom, 1});
                    }
                } else if (vptr == g_vtableSkinnedMesh) {
                    uint8_t* skm = static_cast<uint8_t*>(geom);
                    bool queuedFastSkinned = false;
                    if (allowSkinnedFast &&
                        markBatchGeomUnique(skm, seenGen, g_staticBatch.size() + g_skinnedBatch.size())) {
                        const Mat4* xform = cfieldAt<const Mat4*>(skm, 0x5C);
                        const auto* skMatVec = cfieldAt<const VC71Vector<uint8_t>*>(skm, 0x38);
                        if (cfieldAt<float>(skm, 0x510) >= 0.0000099999997f &&
                            cfieldAt<uint32_t>(skm, 0x340) == 0xBF800000u &&
                            xform != nullptr && skMatVec != nullptr && !skMatVec->empty()) {
                            bool isLocal1P = false;
                            if (snap.localPlayer1PRoot) {
                                isLocal1P = (walkRootParent(cfieldAt<void*>(skm, 0x330)) == snap.localPlayer1PRoot);
                            }
                            if (!isLocal1P) {
                                bool hitDynLight = false;
                                if (snap.forceAllDynamicLights || snap.dynLightCount > 0u) {
                                    if (geometryIntersectsDynamicLight(snap, skm, xform)) {
                                        ++g_statDynLightHitFb;
                                        hitDynLight = true;
                                    } else {
                                        ++g_statDynLightKeptFast;
                                    }
                                }
                                if (!hitDynLight) {
                                    uint8_t* skTmpl = cfieldAt<uint8_t*>(skm, 0x58);
                                    if (skTmpl && g_meshBoundsFinalize) {
                                        const uint32_t gIdx = cfieldAt<uint32_t>(skm, 0x3C);
                                        uint8_t* geomsBase = cfieldAt<uint8_t*>(skTmpl, 0xE0);
                                        uint8_t* geomsLast = cfieldAt<uint8_t*>(skTmpl, 0xE4);
                                        const size_t geomCount = (geomsBase && geomsLast > geomsBase)
                                            ? static_cast<size_t>(geomsLast - geomsBase) / 32u : 0u;
                                        if (gIdx < geomCount) {
                                            uint8_t* gEntry = geomsBase + (gIdx << 5);
                                            uint8_t* lod0 = cfieldAt<uint8_t*>(gEntry, 0x04);
                                            uint8_t* lodsEnd = cfieldAt<uint8_t*>(gEntry, 0x08);
                                            // Guard empty LOD vectors before dereferencing lod0 (matches RendDX9 0x101A76C4).
                                            if (lod0 && lodsEnd > lod0 && cfieldAt<uint8_t>(lod0, 0x20) != 0) {
                                                g_meshBoundsFinalize(reinterpret_cast<LocalBoundingBoxRaw*>(lod0));
                                            }
                                        }
                                    }
                                    const bool isNew = (cfieldAt<uint32_t>(skm, 0x20) == 0);
                                    if (shouldRunHeightProbe(skm, snap.frameOrdinal, snap.skmPostTime,
                                                             xform->m[12], xform->m[13], xform->m[14],
                                                             isNew, probesThisFrame)) {
                                        if (g_skinnedUpdateHeight) {
                                            const int64_t th0 = g_logEnabled ? qpcNow() : 0;
                                            g_skinnedUpdateHeight(skm);
                                            if (g_logEnabled) g_ticksHeightProbe += (qpcNow() - th0);
                                        }
                                    }
                                    uint8_t isCaster = 0;
                                    if (reinterpret_cast<FnGetBool>(vtblOf(skm)[0xA8 / 4])(skm) != 0) {
                                        const uint32_t casterFrame = static_cast<uint32_t>(
                                            reinterpret_cast<uintptr_t>(reinterpret_cast<FnGetPtr>(vtblOf(skm)[0xB0 / 4])(skm)));
                                        if (casterFrame == snap.frameOrdinal) {
                                            isCaster = 1;
                                        }
                                    }
                                    g_skinnedBatch.push_back(SkinnedWorkItem{skm, isCaster});
                                    queuedFastSkinned = true;
                                }
                            }
                        }
                    }
                    if (!queuedFastSkinned) {
                        g_mainFallback.push_back(FallbackItem{geom, 3});
                    }
                } else if (vptr == g_vtableBundledMesh) {
                    nextGeom = cfieldAt<void*>(geom, 0x2B8);
                    g_mainFallback.push_back(FallbackItem{geom, 2});
                } else {
                    nextGeom = reinterpret_cast<FnGeomNext>(vtblOf(geom)[0xCC / 4])(geom);
                    g_mainFallback.push_back(FallbackItem{geom, 0});
                }

                geom = nextGeom;
            }
        }
    };

    classifySet(self->visibleSet);
    classifySet(self->drawSet);

    const int64_t tClassify = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksClassify += (tClassify - t0);

    const uint32_t numSlots = std::min<uint32_t>(kMaxWorkers, (g_pool ? g_pool->workerCount() : 0) + 1u);
    uint32_t staticCount = static_cast<uint32_t>(g_staticBatch.size());
    uint32_t skinnedCount = static_cast<uint32_t>(g_skinnedBatch.size());
    uint64_t mergedEntries = 0;
    int64_t tParallel = tClassify;
    int64_t tMerge = tClassify;

    if (!dispatchStaticAndSkinnedBatch(snap, pool, smr, /*staticSlotsPerMesh=*/2u,
                                       staticCount, skinnedCount, numSlots,
                                       /*minParallelJobs=*/64u, /*staticGrain=*/16u, /*staticGrainDiv=*/6u,
                                       /*capSkinnedGrain=*/true,
                                       &mergedEntries, &tParallel, &tMerge)) {
        for (uint8_t* sm : g_staticBatch) {
            g_mainFallback.push_back(FallbackItem{sm, 1});
        }
        for (const SkinnedWorkItem& job : g_skinnedBatch) {
            g_mainFallback.push_back(FallbackItem{job.skm, 3});
        }
        g_staticBatch.clear();
        g_skinnedBatch.clear();
        staticCount = 0;
        skinnedCount = 0;
        if (g_logEnabled) {
            tParallel = qpcNow();
            tMerge = tParallel;
        }
    }

    if (g_logEnabled) g_ticksParallel += (tParallel - tClassify);
    g_statStaticFast += staticCount;
    g_statSkinnedPrepped += skinnedCount;
    g_statStaticEntries += mergedEntries;
    if (g_logEnabled) g_ticksMerge += (tMerge - tParallel);

    void* renderView = self->renderView;
    void* occluder = self->occluder;

    const int64_t tFb0 = tMerge;
    for (uint32_t w = 0; w < numSlots; ++w) {
        for (uint8_t* fb : g_workerScratch[w].fallbackStatic) {
            if (vtblOf(fb) != g_vtableStaticMesh ||
                !tryDrawSmoothStaticMesh(fb, renderView, occluder, snap, pool)) {
                reinterpret_cast<FnGeomDraw>(vtblOf(fb)[0x18 / 4])(fb, renderView, occluder, 1);
            }
            ++g_statStaticFallback;
        }
        for (uint8_t* fb : g_workerScratch[w].fallbackSkinned) {
            reinterpret_cast<FnGeomDraw>(vtblOf(fb)[0x18 / 4])(fb, renderView, occluder, 1);
            ++g_statStaticFallback;
        }
    }
    const int64_t tFb1 = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksFallbackStatic += (tFb1 - tFb0);

    for (const FallbackItem& fbItem : g_mainFallback) {
        void* geom = fbItem.geom;
        const uint8_t kind = fbItem.kind;
        if (kind == 2) {
            auto* bm = static_cast<uint8_t*>(geom);
            if (tryDrawSmoothBundledMesh(bm, renderView, occluder, renderer, snap, pool)) {
                ++g_statBmFallback;
            } else if (tryFastBundledMeshDraw(bm, snap, pool, probesThisFrame)) {
                ++g_statBmFast;
            } else {
                const Mat4* const* parts = cfieldAt<const Mat4* const*>(bm, 0x25C);
                if (parts && parts[0]) {
                    const bool isNew = (cfieldAt<uint32_t>(bm, 0x20) == 0);
                    const float x = parts[0]->m[12];
                    const float y = parts[0]->m[13];
                    const float z = parts[0]->m[14];
                    if (shouldRunHeightProbe(bm, snap.frameOrdinal, snap.skmPostTime, x, y, z, isNew, probesThisFrame)) {
                        fieldAt<uint32_t>(bm, 0x2E4) = (snap.frameOrdinal >= 2u) ? (snap.frameOrdinal - 2u) : 0u;
                    } else {
                        fieldAt<uint32_t>(bm, 0x2E4) = snap.frameOrdinal;
                    }
                }
                reinterpret_cast<FnGeomDraw>(vtblOf(geom)[0x18 / 4])(geom, renderView, occluder, 1);
                ++g_statBmFallback;
            }
            ++g_statBundledCount;
        } else if (kind == 3) {
            auto* skm = static_cast<uint8_t*>(geom);
            const Mat4* xform = cfieldAt<const Mat4*>(skm, 0x5C);
            const bool isFirstPerson = (cfieldAt<uint32_t>(skm, 0x340) != 0xBF800000u);
            if (xform && !isFirstPerson) {
                const bool isNew = (cfieldAt<uint32_t>(skm, 0x20) == 0);
                if (!shouldRunHeightProbe(skm, snap.frameOrdinal, snap.skmPostTime,
                                          xform->m[12], xform->m[13], xform->m[14],
                                          isNew, probesThisFrame)) {
                    void* savedCluster = fieldAt<void*>(skm, 0x54);
                    fieldAt<void*>(skm, 0x54) = nullptr;
                    reinterpret_cast<FnGeomDraw>(vtblOf(geom)[0x18 / 4])(geom, renderView, occluder, 1);
                    fieldAt<void*>(skm, 0x54) = savedCluster;
                } else {
                    reinterpret_cast<FnGeomDraw>(vtblOf(geom)[0x18 / 4])(geom, renderView, occluder, 1);
                }
            } else {
                reinterpret_cast<FnGeomDraw>(vtblOf(geom)[0x18 / 4])(geom, renderView, occluder, 1);
            }
            ++g_statSkinnedCount;
        } else {
            if (kind == 1) {
                auto* sm = static_cast<uint8_t*>(geom);
                if (!tryDrawSmoothStaticMesh(sm, renderView, occluder, snap, pool)) {
                    reinterpret_cast<FnGeomDraw>(vtblOf(geom)[0x18 / 4])(geom, renderView, occluder, 1);
                }
                ++g_statStaticFallback;
            } else {
                reinterpret_cast<FnGeomDraw>(vtblOf(geom)[0x18 / 4])(geom, renderView, occluder, 1);
                ++g_statOtherCount;
            }
        }
    }
    if (g_logEnabled) {
        const int64_t tEnd = qpcNow();
        g_ticksFallbackLoop += (tEnd - tFb1);
        g_ticksTotal += (tEnd - t0);
    }

    onEnqueueEndOverlapHook();
}

bool installEnqueueHooksImpl(HMODULE exeMod, HMODULE rendMod, const Config& cfg, ThreadPool* pool, LogFn logFn) {
    if (!rendMod || !cfg.mtEnqueue) return false;

    g_logEnabled = cfg.logEnabled;
    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_exeBase  = reinterpret_cast<uint8_t*>(exeMod);
    g_pool = pool;
    g_mtEnqueue = cfg.mtEnqueue;

    using namespace proffsets::renddx9;
    g_poolAcquire           = reinterpret_cast<FnPoolAcquire>(g_rendBase + kFn_RenderEntryPool_Acquire);
    g_renderQueueAdd        = reinterpret_cast<FnRenderQueueAdd>(g_rendBase + kFn_RenderQueue_Add);
    g_findShaderBits        = reinterpret_cast<FnFindShaderBits>(g_rendBase + kFn_StaticMesh_FindShaderBits);
    g_skinnedFindShaderBits = reinterpret_cast<FnFindShaderBits>(g_rendBase + kFn_SkinnedMesh_FindShaderBits);
    g_mat4FullInvert        = reinterpret_cast<FnMat4FullInvert>(g_rendBase + kFn_Mat4_FullInvert);
    g_meshBoundsFinalize    = reinterpret_cast<FnMeshBoundsFinalize>(g_rendBase + kFn_MeshBoundsFinalize);
    g_skinnedUpdateHeight   = reinterpret_cast<FnSkinnedUpdateHeight>(g_rendBase + kFn_SkinnedMesh_UpdateHeight);
    g_skinnedUpdateLod      = reinterpret_cast<FnSkinnedUpdateLod>(g_rendBase + kFn_SkinnedMesh_UpdateLod);
    g_skinnedUpdateBones    = reinterpret_cast<FnSkinnedUpdateBones>(g_rendBase + kFn_SkinnedMesh_UpdateBones);
    g_skinnedMode           = reinterpret_cast<FnSkinnedMode>(g_rendBase + kFn_SkinnedMeshRenderer_Mode);
    g_rendererPostTime      = reinterpret_cast<FnRendererPostTime>(g_rendBase + kFn_Renderer_PostTime);
    g_lightMgrFadeSecs      = reinterpret_cast<FnLightMgrFadeSecs>(g_rendBase + kFn_LightMgr_FadeSeconds);
    g_bmUpdateHeight        = reinterpret_cast<FnBmUpdate>(g_rendBase + kFn_Bm_UpdateHeight);
    g_bmAnimIndex           = reinterpret_cast<FnBmAnimIndex>(g_rendBase + kFn_Bm_AnimIndex);
    g_bmUpdateLod           = reinterpret_cast<FnBmUpdate>(g_rendBase + kFn_Bm_UpdateLod);
    g_bmTmplGetShader       = reinterpret_cast<FnBmTmplGetShader>(g_rendBase + kFn_BmTmpl_GetShader);
    g_fnGetZeroMat          = reinterpret_cast<FnGetZeroMat>(g_rendBase + kFn_Rend_ZeroMat);
    g_bmStateMgrPtr         = reinterpret_cast<void**>(g_rendBase + kGlobal_BmStateMgr);
    g_bmQualityMasks = reinterpret_cast<const VC71Vector<uint32_t>*>(
        g_rendBase + kGlobal_BmQualityMasksFirst - offsetof(VC71Vector<uint32_t>, first));
    g_bmEnvTexOwnerPtr      = reinterpret_cast<uint8_t**>(g_rendBase + kGlobal_BmEnvTexOwner);

    g_vtableStaticMesh   = g_rendBase + kVtable_StaticMesh;
    g_vtableBundledMesh  = g_rendBase + kVtable_BundledMesh;
    g_vtableSkinnedMesh  = g_rendBase + kVtable_SkinnedMesh;

    g_rendererBasePtr        = reinterpret_cast<void**>(g_rendBase + kGlobal_RendererBase);
    g_rendererPtr            = reinterpret_cast<void**>(g_rendBase + kGlobal_Renderer);
    g_renderEntryPoolPtr     = reinterpret_cast<RenderEntryPoolRaw**>(g_rendBase + kGlobal_RenderEntryPool);
    g_renderQueuesPtr        = reinterpret_cast<RenderQueueTableRaw**>(g_rendBase + kGlobal_RenderQueues);
    g_staticMeshRendererPtr  = reinterpret_cast<uint8_t**>(g_rendBase + kGlobal_StaticMeshRenderer);
    g_skinnedMeshRendererPtr = reinterpret_cast<uint8_t**>(g_rendBase + kGlobal_SkinnedMeshRenderer);
    g_lightManagerPtr        = reinterpret_cast<uint8_t**>(g_rendBase + kGlobal_LightManager);
    g_playerManagerPtr       = reinterpret_cast<void**>(g_rendBase + kGlobal_PlayerManager);
    g_windManagerPtr         = g_exeBase ? reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_WindManager) : nullptr;

    g_shaderComboFlags        = reinterpret_cast<const uint32_t*>(g_rendBase + kGlobal_ShaderComboFlags);
    g_staticMeshQualityMasks  = reinterpret_cast<VC71Vector<uint32_t>*>(g_rendBase + kGlobal_StaticMeshQualityMasks);
    g_skinnedMeshQualityMasks = reinterpret_cast<VC71Vector<uint32_t>*>(g_rendBase + kGlobal_SkinnedMeshQualityMasks);

    g_staticBatch.reserve(4096);
    g_skinnedBatch.reserve(256);
    g_mainFallback.reserve(512);
    for (uint32_t w = 0; w < kMaxWorkers; ++w) {
        g_workerScratch[w].items.reserve(1024);
        g_workerScratch[w].fallbackStatic.reserve(64);
        g_workerScratch[w].fallbackSkinned.reserve(64);
    }

    void* orig = nullptr;
    bool ok = patchVtableSlotRva(reinterpret_cast<void**>(g_rendBase + kVtable_ObjectDrawer),
                                 kSlot_ObjectDrawer_Enqueue, g_rendBase, kFn_ObjectDrawer_Enqueue,
                                 reinterpret_cast<void*>(&hookObjectDrawerEnqueue),
                                 &orig, logFn, "ObjectDrawer::enqueue");
    if (ok) {
        g_origEnqueue = reinterpret_cast<FnEnqueueOrig>(orig);
        setEnqueueBarrierActive(true);
        logFn("enqueue hooks installed (mt=%d workers=%u)",
              g_mtEnqueue ? 1 : 0, g_pool ? g_pool->workerCount() : 0u);
    }
    return ok;
}

bool enqueueStaticMeshBatchImpl(void* const* geometries, uint32_t count, void* renderView) {
    if (!geometries || count == 0) return true;
    if (!g_rendBase || !g_poolAcquire || !g_renderQueueAdd || !g_findShaderBits || !g_vtableStaticMesh) {
        return false;
    }

    void* rendererBase = g_rendererBasePtr ? *g_rendererBasePtr : nullptr;
    uint8_t* renderer  = g_rendererPtr ? static_cast<uint8_t*>(*g_rendererPtr) : nullptr;
    RenderEntryPoolRaw* pool = g_renderEntryPoolPtr ? *g_renderEntryPoolPtr : nullptr;
    RenderQueueTableRaw* rqTable = g_renderQueuesPtr ? *g_renderQueuesPtr : nullptr;
    uint8_t* smr = g_staticMeshRendererPtr ? *g_staticMeshRendererPtr : nullptr;
    uint8_t* lightMgr = g_lightManagerPtr ? *g_lightManagerPtr : nullptr;
    if (!rendererBase || !renderer || !pool || !rqTable || !smr || !lightMgr) {
        return false;
    }

    using FnGetUint = uint32_t (__attribute__((thiscall)) *)(void*);
    const uint32_t curFrameOrd = reinterpret_cast<FnGetUint>(vtblOf(rendererBase)[0x54 / 4])(rendererBase);

    FrameSnapshot& snap = g_cachedSnap;
    bool noDynamicLights = false;
    if (snap.valid && snap.frameOrdinal == curFrameOrd &&
        snap.lightMgr == lightMgr && snap.transparencyQueue == rqTable->slots[1] &&
        renderView != nullptr && (renderView == snap.mainView || renderView == snap.viewDup)) {
        const auto& visibleLights = cfieldAt<VC71Vector<void*>>(lightMgr, proffsets::renddx9::kLightMgr_VisibleLightsOff);
        if (visibleLights.empty()) {
            snap.dynLightCount = 0u;
            snap.forceAllDynamicLights = false;
        } else {
            snapshotDynamicLights(snap, lightMgr, noDynamicLights);
        }
    } else {
        if (!captureFrameSnapshot(snap, rendererBase, renderer, rqTable, smr, lightMgr, noDynamicLights)) {
            snap.valid = false;
            return false;
        }
    }

    if (!renderView || (renderView != snap.mainView && renderView != snap.viewDup)) {
        return false;
    }

    g_staticBatch.clear();
    g_mainFallback.clear();
    const uint32_t seenGen = beginSeenBatch();

    for (uint32_t i = 0; i < count; ++i) {
        if (i + 4u < count && geometries[i + 4u]) {
            _mm_prefetch(static_cast<const char*>(geometries[i + 4u]), _MM_HINT_T0);
        }
        void* geom = geometries[i];
        if (!geom) continue;
        void* vptr = *reinterpret_cast<void**>(geom);
        if (vptr == g_vtableStaticMesh) {
            uint8_t* sm = static_cast<uint8_t*>(geom);
            if (markBatchGeomUnique(sm, seenGen, g_staticBatch.size())) {
                g_staticBatch.push_back(sm);
            } else {
                g_mainFallback.push_back(FallbackItem{geom, 0});
            }
        } else {
            g_mainFallback.push_back(FallbackItem{geom, 0});
        }
    }

    const uint32_t staticCount = static_cast<uint32_t>(g_staticBatch.size());
    if (staticCount > 0) {
        const uint32_t numSlots = std::min<uint32_t>(kMaxWorkers, (g_pool ? g_pool->workerCount() : 0) + 1u);
        if (!dispatchStaticAndSkinnedBatch(snap, pool, smr, /*staticSlotsPerMesh=*/2u,
                                           staticCount, /*skinnedCount=*/0u, numSlots,
                                           /*minParallelJobs=*/64u, /*staticGrain=*/32u, /*staticGrainDiv=*/4u,
                                           /*capSkinnedGrain=*/false,
                                           nullptr, nullptr, nullptr)) {
            return false;
        }

        g_statExtFast += staticCount;
        for (uint32_t w = 0; w < numSlots; ++w) {
            for (uint8_t* fb : g_workerScratch[w].fallbackStatic) {
                reinterpret_cast<FnGeomDraw>(vtblOf(fb)[0x18 / 4])(fb, renderView, nullptr, 1);
                ++g_statExtFbLod;
            }
        }
    }

    g_statExtFallback += g_mainFallback.size();
    for (const FallbackItem& fbItem : g_mainFallback) {
        reinterpret_cast<FnGeomDraw>(vtblOf(fbItem.geom)[0x18 / 4])(fbItem.geom, renderView, nullptr, 1);
    }
    return true;
}

void resetEnqueueCachesImpl() {
    resetBundledMeshShaderCache();
    g_knownStaticShaders.clear();
    g_knownSkinnedShaders.clear();
    for (uint32_t w = 0; w < kMaxWorkers; ++w) {
        for (auto& set : g_workerScratch[w].staticShaderCache) {
            set[0] = ShaderLookupEntry{};
            set[1] = ShaderLookupEntry{};
        }
        for (auto& set : g_workerScratch[w].skinnedShaderCache) {
            set[0] = ShaderLookupEntry{};
            set[1] = ShaderLookupEntry{};
        }
    }
    for (auto& s : g_heightCache) {
        s = HeightProbeSlot{};
    }
    g_cachedSnap.valid = false;
    g_bmZeroMatCached = nullptr;
}

void logEnqueueStatsImpl(LogFn logFn) {
    if (!logFn || g_statCalls == 0) return;
    const double toMs = 1000.0 / static_cast<double>(qpcFreq());
    const double invCalls = 1.0 / static_cast<double>(g_statCalls);
    logFn("enqueue stats: calls=%llu avgTotal=%.3fms (classify=%.3f heightProbe=%.3f par=%.3f merge=%.3f staticFb=%.3f fbLoop=%.3f)",
          static_cast<unsigned long long>(g_statCalls),
          g_ticksTotal * toMs * invCalls,
          g_ticksClassify * toMs * invCalls,
          g_ticksHeightProbe * toMs * invCalls,
          g_ticksParallel * toMs * invCalls,
          g_ticksMerge * toMs * invCalls,
          g_ticksFallbackStatic * toMs * invCalls,
          g_ticksFallbackLoop * toMs * invCalls);
    logFn("enqueue counts/f: staticFast=%.1f (entries=%.1f) staticFb=%.1f bundled=%.1f(fast=%.1f fb=%.1f) skinnedFast=%.1f skinnedFb=%.1f other=%.1f heightProbes(run=%.1f skip=%.1f new=%llu miss=%llu urg=%llu age=%llu)",
          g_statStaticFast * invCalls,
          g_statStaticEntries * invCalls,
          g_statStaticFallback * invCalls,
          g_statBundledCount * invCalls,
          g_statBmFast * invCalls,
          g_statBmFallback * invCalls,
          g_statSkinnedPrepped * invCalls,
          g_statSkinnedCount * invCalls,
          g_statOtherCount * invCalls,
          g_statHeightProbesRun * invCalls,
          g_statHeightProbesSkipped * invCalls,
          static_cast<unsigned long long>(g_statHpNew),
          static_cast<unsigned long long>(g_statHpMiss),
          static_cast<unsigned long long>(g_statHpUrgent),
          static_cast<unsigned long long>(g_statHpAged));
    if (g_statExtFast + g_statExtFallback > 0) {
        logFn("enqueue extBatch: fast=%llu fb=%llu (wind=%llu lm=%llu lod=%llu)",
              static_cast<unsigned long long>(g_statExtFast),
              static_cast<unsigned long long>(g_statExtFallback),
              static_cast<unsigned long long>(g_statExtFbWind),
              static_cast<unsigned long long>(g_statExtFbLm),
              static_cast<unsigned long long>(g_statExtFbLod));
    }
    if (g_statDynLightFrames > 0) {
        if (g_statDynLightSampleSet) {
            logFn("enqueue dynLights: frames=%llu maxN=%u keptFast=%llu hitFb=%llu sample=(%.1f,%.1f,%.1f r=%.1f)",
                  static_cast<unsigned long long>(g_statDynLightFrames),
                  g_statDynLightMaxCount,
                  static_cast<unsigned long long>(g_statDynLightKeptFast),
                  static_cast<unsigned long long>(g_statDynLightHitFb),
                  g_statDynLightSample.x, g_statDynLightSample.y, g_statDynLightSample.z,
                  g_statDynLightSample.radius);
        } else {
            logFn("enqueue dynLights: frames=%llu maxN=%u keptFast=%llu hitFb=%llu",
                  static_cast<unsigned long long>(g_statDynLightFrames),
                  g_statDynLightMaxCount,
                  static_cast<unsigned long long>(g_statDynLightKeptFast),
                  static_cast<unsigned long long>(g_statDynLightHitFb));
        }
    }
}

} // namespace

bool shouldRunHeightProbe(void* mesh, uint32_t frame, double nowSec, float x, float y, float z,
                          bool isBrandNew, uint32_t& probesThisFrame) {
    const uintptr_t h = (reinterpret_cast<uintptr_t>(mesh) * 2654435761u) >> 16;
    HeightProbeSlot* setBase = &g_heightCache[(h & kHeightSetMask) * kHeightWays];

    HeightProbeSlot* found = nullptr;
    HeightProbeSlot* lru = &setBase[0];
    for (uint32_t w = 0; w < kHeightWays; ++w) {
        if (setBase[w].ptr == mesh) {
            found = &setBase[w];
            break;
        }
        if (setBase[w].ptr == nullptr) {
            lru = &setBase[w];
        } else if (lru->ptr != nullptr && (frame - setBase[w].lastSeenFrame) > (frame - lru->lastSeenFrame)) {
            lru = &setBase[w];
        }
    }

    if (!found || isBrandNew || nowSec < found->lastTime) {
        if (!found && probesThisFrame >= 6u) {
            ++g_statHeightProbesSkipped;
            return false;
        }
        HeightProbeSlot& s = found ? *found : *lru;
        s.ptr = mesh;
        s.lastSeenFrame = frame;
        s.lastTime = nowSec;
        s.x = x;
        s.y = y;
        s.z = z;
        ++g_statHeightProbesRun;
        if (isBrandNew) ++g_statHpNew;
        else ++g_statHpMiss;
        ++probesThisFrame;
        return true;
    }

    HeightProbeSlot& s = *found;
    s.lastSeenFrame = frame;

    const double ageSec = nowSec - s.lastTime;
    const float dx = x - s.x;
    const float dy = y - s.y;
    const float dz = z - s.z;
    const float distSq = dx * dx + dy * dy + dz * dz;
    const double stagger = static_cast<double>((reinterpret_cast<uintptr_t>(mesh) >> 6) & 7u) * 0.02;

    const float cdx = x - g_cachedSnap.dupCamMat.m[12];
    const float cdy = y - g_cachedSnap.dupCamMat.m[13];
    const float cdz = z - g_cachedSnap.dupCamMat.m[14];
    const float camDistSq = cdx * cdx + cdy * cdy + cdz * cdz;
    const bool farAway = (camDistSq > 6400.0f); // > 80m

    const bool teleport = (distSq >= 100.0f);
    const bool urgent = teleport || ((probesThisFrame < 2u) &&
                        ((distSq >= 25.0f) || (!farAway && distSq >= 9.0f && ageSec >= 0.15)));
    bool need = urgent;
    if (!need) {
        if (probesThisFrame < 1u) {
            if (farAway) {
                need = (ageSec >= 1.00 + stagger);
            } else if (distSq >= 0.09f) {
                need = (ageSec >= 0.16 + stagger);
            } else {
                need = (ageSec >= 1.50 + stagger * 2.0);
            }
        }
    }

    if (need) {
        s.lastTime = nowSec;
        s.x = x;
        s.y = y;
        s.z = z;
        ++g_statHeightProbesRun;
        if (urgent) ++g_statHpUrgent;
        else ++g_statHpAged;
        ++probesThisFrame;
        return true;
    }

    ++g_statHeightProbesSkipped;
    return false;
}

} // namespace propti::enq

namespace propti {

bool installEnqueueHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, ThreadPool* pool, LogFn logFn) {
    return enq::installEnqueueHooksImpl(exeMod, rendMod, cfg, pool, logFn);
}

bool enqueueStaticMeshBatch(void* const* geometries, uint32_t count, void* renderView) {
    return enq::enqueueStaticMeshBatchImpl(geometries, count, renderView);
}

void resetEnqueueCaches() {
    enq::resetEnqueueCachesImpl();
}

void logEnqueueStats(LogFn logFn) {
    enq::logEnqueueStatsImpl(logFn);
}

} // namespace propti
