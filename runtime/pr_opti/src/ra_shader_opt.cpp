#include "ra_shader_opt.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "light_mgr_opt.h"
#include "pr_patch.h"
#include "ra_internal.h"

namespace propti {

namespace ra {

// ---------------------------------------------------------------------------
// Global state & originals (extern-declared in ra_internal.h)
// ---------------------------------------------------------------------------

void** g_raShaderConstantsPtr = nullptr;
void** g_stateManagerPtr = nullptr;
void** g_effectManagerPtr = nullptr;
FnStateMgrPreDraw g_stateMgrPreDraw = nullptr;
FnBeginPass g_raBeginPass = nullptr;
FnEndPass g_raEndPass = nullptr;
FnDrawWalkNear g_origDrawWalkNear = nullptr;
FnDrawWalkDefault g_origDrawWalkDefault = nullptr;
bool g_profileEnabled = false;

FnBegin g_origBegin = nullptr;
FnEnd g_origEnd = nullptr;
FnApplyInstance g_origApplyInstance = nullptr;
FnApplyTemplate g_origApplyTemplate = nullptr;
FnDraw g_origDraw = nullptr;

// Holder vtable pointers (resolved against RendDX9 base)
void* g_vtVec4 = nullptr;
void* g_vtTexture = nullptr;
void* g_vtFloat = nullptr;
void* g_vtVec3 = nullptr;
void* g_vtVec2 = nullptr;
void* g_vtInt = nullptr;
void* g_vtEngineTexture = nullptr;
void* g_vtBool = nullptr;
void* g_vtFloatSplat = nullptr;
void* g_vtMatrixPointerArray = nullptr;
void* g_vtMat4 = nullptr;
void* g_vtBytes = nullptr;
void* g_vtLightRecordPtr = nullptr;

PassPlanCache g_planCache;
const PassPlan* g_activePlan = nullptr;
RaShaderRaw* g_pendingShader = nullptr;

// Per-pass direct & dedup caches (reset on begin/end)
IDirect3DBaseTexture9* g_lastTex[16] = {};
uint32_t g_lastTexValidMask = 0;
uint32_t g_directTexTouchedMask = 0;

bool g_effectDirty = true;
bool g_materialStateDirty = true;
bool g_templateDirectDirty = true;
bool g_inWalkNearBucket = false;
CachedMaterialDip g_cachedMat{};

alignas(16) uint32_t g_dedupVal[32][4] = {};
uint32_t g_dedupValidMask = 0;
alignas(16) float g_lastDirectLights[15] = {};
uint8_t g_lastDirectLightsRegs = 0;

DWORD g_lastRsVal[4] = {};
bool g_lastRsValid[4] = {};

// Telemetry
uint64_t g_statPlansCompiled = 0;
uint64_t g_statPlansBypassed = 0;
uint64_t g_statPlansFallback = 0;
uint64_t g_statPlansStm = 0;
uint64_t g_statBypassTemplate = 0;
uint64_t g_statBypassInstance = 0;
uint64_t g_statConstWrites = 0;
uint64_t g_statConstSkipped = 0;
uint64_t g_statTexWrites = 0;
uint64_t g_statTexSkipped = 0;
uint64_t g_statEffectFallbackOps = 0;
uint64_t g_statDeadParamsSkipped = 0;
uint64_t g_statCommitSkipped = 0;
uint64_t g_statPreDrawSkipped = 0;
uint64_t g_statCommitRun = 0;
uint64_t g_statWalkNearCalls = 0;
uint64_t g_statWalkNearEntries = 0;
uint64_t g_statWalkNearGroups = 0;
int64_t  g_ticksWalkNear = 0;
uint64_t g_statWalkDefCalls = 0;
uint64_t g_statWalkDefEntries = 0;
uint64_t g_statWalkDefShaderSwitches = 0;
uint64_t g_statWalkDefTmplSkipped = 0;
int64_t  g_ticksWalkDef = 0;
std::vector<std::string> g_compiledPlanSummary;

// Local verified retail RendDX9.dll RVAs/offsets for RenderQueue::flushWithArg (Wave A2)
constexpr uintptr_t kRenderQueue_DrawModeOff      = 0x08;
constexpr uintptr_t kRenderQueue_SortModeOff      = 0x0C;
constexpr int       kSlot_Renderer_IsExpansionPack = 0xAC / 4;
constexpr uintptr_t kFn_QueueProfiler_Begin       = 0x0479F0; // mov [g_currentQueueProfiler], ecx; ret
constexpr uintptr_t kFn_QueueProfiler_End         = 0x047A00; // mov eax, [g_defaultQueueProfiler]; mov [g_currentQueueProfiler], eax; ret

using FnFlushWithArg       = void (__attribute__((thiscall)) *)(void*, uint8_t);
using FnQueueProfilerBegin = void (__attribute__((thiscall)) *)(void*);
using FnQueueProfilerEnd   = void (__attribute__((thiscall)) *)(void*);

static void** g_rendererPtr = nullptr;
static FnFlushWithArg g_origFlushWithArg = nullptr;
static FnQueueProfilerBegin g_queueProfilerBegin = nullptr;
static FnQueueProfilerEnd g_queueProfilerEnd = nullptr;
static uint8_t* g_flushStubPage = nullptr;
static size_t g_flushStubUsed = 0;

static uint64_t g_statFlushSkipSort = 0;
static uint64_t g_statFlushFastSort = 0;
static uint64_t g_statFlushFallback = 0;

struct FlushSortKey {
    float dist;
    RenderQueueEntryRaw* entry;
};
static std::vector<FlushSortKey> g_flushSortBuf;

static inline float safeEntryDist(const RenderQueueEntryRaw* e) noexcept {
    if (__builtin_expect(!e || !e->objectParameters, 0)) return 0.0f;
    const float d = *reinterpret_cast<const float*>(
        static_cast<const uint8_t*>(e->objectParameters) + proffsets::renddx9::kObjParams_DistanceOff);
    return (d == d) ? d : 0.0f; // sanitize NaN -> 0.0f for strict weak ordering
}

static inline void insertionSortAscending(RenderQueueEntryRaw** items, uint32_t count) noexcept {
    float dists[8];
    for (uint32_t i = 0; i < count; ++i) {
        dists[i] = safeEntryDist(items[i]);
    }
    for (uint32_t i = 1; i < count; ++i) {
        const float kd = dists[i];
        RenderQueueEntryRaw* const ke = items[i];
        uint32_t j = i;
        while (j > 0 && kd < dists[j - 1]) {
            dists[j] = dists[j - 1];
            items[j] = items[j - 1];
            --j;
        }
        dists[j] = kd;
        items[j] = ke;
    }
}

static inline void insertionSortDescending(RenderQueueEntryRaw** items, uint32_t count) noexcept {
    float dists[8];
    for (uint32_t i = 0; i < count; ++i) {
        dists[i] = safeEntryDist(items[i]);
    }
    for (uint32_t i = 1; i < count; ++i) {
        const float kd = dists[i];
        RenderQueueEntryRaw* const ke = items[i];
        uint32_t j = i;
        while (j > 0 && kd > dists[j - 1]) {
            dists[j] = dists[j - 1];
            items[j] = items[j - 1];
            --j;
        }
        dists[j] = kd;
        items[j] = ke;
    }
}

// Walk-near hash/bucket scratch buffers
struct MatHashSlot {
    void* material;
    uint32_t bucketIdx;
    uint32_t gen;
};

static constexpr uint32_t kWalkNearHashInitCap = 2048u;
static constexpr uint32_t kWalkNearHashMaxCap = 1u << 22; // 4M slots (48 MiB) safety ceiling
static std::vector<MatHashSlot> g_walkNearHash;
static uint32_t g_walkNearHashMask = 0;
static uint32_t g_walkNearHashShift = 0;
static uint32_t g_walkNearGen = 0;
std::vector<MatBucket> g_walkNearBuckets;
static std::vector<uint32_t> g_walkNearNext;

static inline uint32_t walkNearMatSlot(void* mat, uint32_t shift, uint32_t mask) noexcept {
    return (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mat) * 2654435761u) >> shift) & mask;
}

[[gnu::noinline]] static bool growWalkNearHash(uint32_t gen) {
    const uint32_t oldCap = static_cast<uint32_t>(g_walkNearHash.size());
    if (oldCap >= kWalkNearHashMaxCap) return false;
    const uint32_t newCap = (oldCap == 0u) ? kWalkNearHashInitCap : (oldCap * 2u);
    const uint32_t newMask = newCap - 1u;
    const uint32_t newShift = 32u - static_cast<uint32_t>(__builtin_ctz(newCap));

    std::vector<MatHashSlot> newTable(newCap);
    const uint32_t numBuckets = static_cast<uint32_t>(g_walkNearBuckets.size());
    for (uint32_t bIdx = 0; bIdx < numBuckets; ++bIdx) {
        void* mat = g_walkNearBuckets[bIdx].material;
        uint32_t slot = walkNearMatSlot(mat, newShift, newMask);
        while (newTable[slot].gen == gen) {
            slot = (slot + 1u) & newMask;
        }
        newTable[slot] = MatHashSlot{mat, bIdx, gen};
    }
    g_walkNearHash.swap(newTable);
    g_walkNearHashMask = newMask;
    g_walkNearHashShift = newShift;
    return true;
}

struct WalkDefSortKey {
    uint8_t rank;
    uintptr_t sh;
    uintptr_t mat;
    uint32_t origIdx;
    RenderQueueEntryRaw* e;
};
static std::vector<WalkDefSortKey> g_walkDefSortBuf;

// Lazy pr_qol fast-loop bridge resolution (re-checked once per RaShader::begin until resolved).
static bool s_qolBridgeResolved = false;
static bool s_qolRetryDue = true;
static void* s_qolApplyInst = nullptr;
static void* s_qolDraw = nullptr;
static const bool* s_qolBmActive = nullptr;
static const void* const* s_qolBmShader = nullptr;

// ---------------------------------------------------------------------------
// RaShader vtable hooks
// ---------------------------------------------------------------------------

static PR_HOOK_ALIGN uint32_t __attribute__((thiscall)) hookRaShaderBegin(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    if (__builtin_expect(!g_lightMgrAttached, 0)) tryAttachLightManagerHook();
    if (__builtin_expect(!s_qolBridgeResolved, 0)) s_qolRetryDue = true;
    g_activePlan = nullptr;
    g_pendingShader = nullptr;
    g_cachedMat.material = nullptr;
    resetAllPassCaches();

    uint32_t passes = g_origBegin(self, entry);
    if (passes == 1 && self && self->effect && self->activeTechnique && self->device) {
        const uint64_t key = makePlanKey(self, self->activeTechnique);
        if (const PassPlan* hit = g_planCache.find(key, self->effect)) {
            g_activePlan = hit;
        } else {
            // Compile on first applyTemplate/applyInstance (after BeginPass(0) binds VS/PS!)
            g_pendingShader = self;
        }
    }
    return passes;
}

static PR_HOOK_ALIGN void __attribute__((thiscall)) hookRaShaderEnd(RaShaderRaw* self) {
    using namespace proffsets::renddx9;
    // Restore any texture stages bypassed directly onto D3D9 so StateManager's mirror stays 100% in sync.
    if (g_directTexTouchedMask != 0 && self && self->device && g_stateManagerPtr && *g_stateManagerPtr) {
        auto* smBase = static_cast<uint8_t*>(*g_stateManagerPtr);
        uint32_t mask = g_directTexTouchedMask;
        while (mask != 0) {
            const uint32_t st = static_cast<uint32_t>(__builtin_ctz(mask));
            mask &= (mask - 1u);
            auto* smTex = *reinterpret_cast<IDirect3DBaseTexture9**>(
                smBase + kStateMgr_TexSlotsBaseOff + kStateMgr_TexSlotPtrOff + st * kStateMgr_TexSlotStride);
            if (!(g_lastTexValidMask & (1u << st)) || g_lastTex[st] != smTex) {
                self->device->SetTexture(static_cast<DWORD>(st), smTex);
            }
        }
    }
    g_activePlan = nullptr;
    g_pendingShader = nullptr;
    g_cachedMat.material = nullptr;
    resetAllPassCaches();
    g_origEnd(self);
}

static PR_HOOK_ALIGN void __attribute__((thiscall)) hookRaShaderApplyTemplate(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    if (g_pendingShader == self && entry) {
        g_pendingShader = nullptr;
        g_activePlan = getOrCompilePlan(self, entry);
    }
    g_materialStateDirty = true;
    g_templateDirectDirty = true;
    if (g_activePlan && g_activePlan->canBypass && g_activePlan->shader == self && entry) {
        if (g_profileEnabled) ++g_statBypassTemplate;
        if (!g_activePlan->templateFallbackOps.empty()) {
            executeDirectOps(self->device, self->effect, entry,
                             g_activePlan->templateFallbackOps.data(),
                             static_cast<uint32_t>(g_activePlan->templateFallbackOps.size()),
                             g_activePlan->templateFallbackMetas.data(),
                             getGlobalConstBlock(g_raShaderConstantsPtr), false);
        }
        return;
    }
    g_effectDirty = true;
    g_origApplyTemplate(self, entry);
}

static PR_HOOK_ALIGN void __attribute__((thiscall)) hookRaShaderApplyInstance(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    if (g_pendingShader == self && entry) {
        g_pendingShader = nullptr;
        g_activePlan = getOrCompilePlan(self, entry);
    }
    if (g_activePlan && g_activePlan->canBypass && g_activePlan->shader == self && entry) {
        if (g_profileEnabled) ++g_statBypassInstance;
        if (!g_activePlan->instanceFallbackOps.empty()) {
            executeDirectOps(self->device, self->effect, entry,
                             g_activePlan->instanceFallbackOps.data(),
                             static_cast<uint32_t>(g_activePlan->instanceFallbackOps.size()),
                             g_activePlan->instanceFallbackMetas.data(),
                             getGlobalConstBlock(g_raShaderConstantsPtr), false);
        }
        applyClipPlanes(self->device, entry);
        return;
    }
    g_origApplyInstance(self, entry);
}

static inline void reapplyTemplateDirectOps(IDirect3DDevice9* dev,
                                            ID3DXEffect* eff,
                                            const PassPlan* plan,
                                            RenderQueueEntryRaw* entry,
                                            uint8_t* globalConstBlk) {
    if (!plan->directTemplateOps.empty()) {
        // hasBytesOp=false: unaligned template Bytes fallbacks (if any) were already committed
        // by flushTemplateDirectOps(); skipping the pre-pass avoids a second CommitChanges()
        // that would clobber the directConstOps uploaded just before this restore.
        executeDirectOps(dev, eff, entry,
                         plan->directTemplateOps.data(),
                         static_cast<uint32_t>(plan->directTemplateOps.size()),
                         nullptr,
                         globalConstBlk, /*hasBytesOp=*/false);
    }
    g_templateDirectDirty = false;
}

static PR_HOOK_ALIGN void __attribute__((thiscall)) hookRaShaderDraw(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    if (!(g_activePlan && g_activePlan->canBypass && g_activePlan->shader == self && entry &&
          g_stateManagerPtr && *g_stateManagerPtr && g_stateMgrPreDraw)) {
        g_origDraw(self, entry);
        return;
    }

    void* material = entry->material;
    MaterialDipParams dip{};

    if (g_inWalkNearBucket && g_cachedMat.material == material) {
        if (!g_cachedMat.primitiveCount) return;
        dip.primitiveCount = g_cachedMat.primitiveCount;
        dip.startIndexBase = g_cachedMat.startIndexBase;
        dip.numVertices    = g_cachedMat.numVertices;
        dip.minIndex       = g_cachedMat.minIndex;
        dip.baseVertex     = g_cachedMat.baseVertex;
        dip.primType       = static_cast<D3DPRIMITIVETYPE>(g_cachedMat.primType);
    } else {
        void** slots = *static_cast<void***>(material);
        if (!fetchMaterialDip(material, slots, dip)) {
            if (g_inWalkNearBucket) {
                g_cachedMat.material = material;
                g_cachedMat.primitiveCount = 0;
            }
            return;
        }
        if (g_inWalkNearBucket) {
            g_cachedMat.material       = material;
            g_cachedMat.primitiveCount = dip.primitiveCount;
            g_cachedMat.startIndexBase = dip.startIndexBase;
            g_cachedMat.numVertices    = dip.numVertices;
            g_cachedMat.minIndex       = dip.minIndex;
            g_cachedMat.baseVertex     = dip.baseVertex;
            g_cachedMat.primType       = static_cast<int>(dip.primType);
        }
    }

    if (g_inWalkNearBucket && !g_effectDirty && !g_materialStateDirty) {
        if (g_profileEnabled) {
            ++g_statPreDrawSkipped;
            ++g_statCommitSkipped;
        }
    } else {
        flushPreDrawApply(*g_stateManagerPtr, self->effect);
    }

    uint8_t* const globalConstBlk = getGlobalConstBlock(g_raShaderConstantsPtr);

    flushTemplateDirectOps(self->device, self->effect, g_activePlan, entry, globalConstBlk);

    executeDirectOps(self->device, self->effect, entry,
                     g_activePlan->directConstOps.data(),
                     static_cast<uint32_t>(g_activePlan->directConstOps.size()),
                     g_activePlan->directConstMetas.data(),
                     globalConstBlk, g_activePlan->hasConstBytesOp);
    if (__builtin_expect(g_activePlan->hasConstBytesOp && g_templateDirectDirty, 0)) {
        reapplyTemplateDirectOps(self->device, self->effect, g_activePlan, entry, globalConstBlk);
    }

    const int startIndex = dip.startIndexBase + static_cast<int>(entry->tail10C);
    self->device->DrawIndexedPrimitive(dip.primType, dip.baseVertex,
                                       static_cast<UINT>(dip.minIndex), static_cast<UINT>(dip.numVertices),
                                       static_cast<UINT>(startIndex), static_cast<UINT>(dip.primitiveCount));
}

// ---------------------------------------------------------------------------
// Shared draw-walk loop helpers
// ---------------------------------------------------------------------------

void emitNonInstancedDirectLoop(IDirect3DDevice9* dev,
                                ID3DXEffect* eff,
                                const PassPlan* plan,
                                const MaterialDipParams& dip,
                                RenderQueueEntryRaw** items,
                                const uint32_t* nextArr,
                                uint32_t headIdx,
                                uint8_t* globalConstBlk) {
    const DirectOp* const fbOps = plan->instanceFallbackOps.data();
    const uint32_t fbCount = static_cast<uint32_t>(plan->instanceFallbackOps.size());
    const DirectOpMeta* const fbMetas = plan->instanceFallbackMetas.data();
    const DirectOp* const constOps = plan->directConstOps.data();
    const uint32_t constCount = static_cast<uint32_t>(plan->directConstOps.size());
    const DirectOpMeta* const constMetas = plan->directConstMetas.data();
    const bool hasConstBytes = plan->hasConstBytesOp;
    void* const sm = *g_stateManagerPtr;

    uint32_t idx = headIdx;
    uint64_t bucketCount = 0;

    // Entry 0: flush StateManager::preDrawApply (skipping CommitChanges if !g_effectDirty) + template ops
    {
        RenderQueueEntryRaw* e = items[idx];
        applyClipPlanes(dev, e);
        if (fbCount > 0) {
            executeDirectOps(dev, eff, e, fbOps, fbCount, fbMetas, globalConstBlk, false);
        }
        flushPreDrawApply(sm, eff);

        flushTemplateDirectOps(dev, eff, plan, e, globalConstBlk);
        executeDirectOps(dev, eff, e, constOps, constCount, constMetas, globalConstBlk, hasConstBytes);
        if (__builtin_expect(hasConstBytes && g_templateDirectDirty, 0)) {
            reapplyTemplateDirectOps(dev, eff, plan, e, globalConstBlk);
        }

        const int startIndex = dip.startIndexBase + static_cast<int>(e->tail10C);
        dev->DrawIndexedPrimitive(dip.primType, dip.baseVertex,
                                  static_cast<UINT>(dip.minIndex), static_cast<UINT>(dip.numVertices),
                                  static_cast<UINT>(startIndex), static_cast<UINT>(dip.primitiveCount));
        ++bucketCount;
        idx = nextArr[idx];
    }

    // Entries 1..N: compact loop with zero virtual ApplyInstance/Draw calls
    while (idx != 0xFFFFFFFFu) {
        const uint32_t nextIdx = nextArr[idx];
        RenderQueueEntryRaw* e = items[idx];
        if (nextIdx != 0xFFFFFFFFu) {
            RenderQueueEntryRaw* ne = items[nextIdx];
            __builtin_prefetch(ne, 0, 1);
            if (ne->objectParameters) __builtin_prefetch(ne->objectParameters, 0, 1);
        }
        applyClipPlanes(dev, e);
        if (fbCount > 0) {
            executeDirectOps(dev, eff, e, fbOps, fbCount, fbMetas, globalConstBlk, false);
            if (g_materialStateDirty) {
                if (flushPreDrawApply(sm, eff)) {
                    flushTemplateDirectOps(dev, eff, plan, e, globalConstBlk);
                }
            }
        }
        executeDirectOps(dev, eff, e, constOps, constCount, constMetas, globalConstBlk, hasConstBytes);
        if (__builtin_expect(hasConstBytes && g_templateDirectDirty, 0)) {
            reapplyTemplateDirectOps(dev, eff, plan, e, globalConstBlk);
        }

        const int startIndex = dip.startIndexBase + static_cast<int>(e->tail10C);
        dev->DrawIndexedPrimitive(dip.primType, dip.baseVertex,
                                  static_cast<UINT>(dip.minIndex), static_cast<UINT>(dip.numVertices),
                                  static_cast<UINT>(startIndex), static_cast<UINT>(dip.primitiveCount));
        ++bucketCount;
        idx = nextIdx;
    }

    if (g_profileEnabled) {
        g_statBypassInstance += bucketCount;
        if (bucketCount > 1) {
            g_statPreDrawSkipped += (bucketCount - 1);
            g_statCommitSkipped  += (bucketCount - 1);
        }
    }
}

void emitVirtualFallbackLoop(RaShaderRaw* shader,
                             void** shVtbl,
                             RenderQueueEntryRaw** items,
                             const uint32_t* nextArr,
                             uint32_t headIdx) {
    using namespace proffsets::renddx9;
    g_inWalkNearBucket = true;
    uint32_t idx = headIdx;
    while (idx != 0xFFFFFFFFu) {
        RenderQueueEntryRaw* e = items[idx];
        reinterpret_cast<FnApplyInstance>(shVtbl[kSlot_RaShader_ApplyInstance])(shader, e);
        reinterpret_cast<FnDraw>(shVtbl[kSlot_RaShader_Draw])(shader, e);
        idx = nextArr[idx];
    }
    g_inWalkNearBucket = false;
    g_cachedMat.material = nullptr;
}

static std::vector<RenderQueueEntryRaw*> g_walkNearRemScratch;

[[gnu::noinline]] static void reconstructAndFallbackWalkNear(void* rawSelf,
                                                             VC71Vector<RenderQueueEntryRaw*>& vec,
                                                             RenderQueueEntryRaw** items,
                                                             const uint32_t* nextArr,
                                                             uint32_t count,
                                                             uint32_t failedBucket,
                                                             uint32_t numBuckets) {
    g_walkNearRemScratch.clear();
    if (g_walkNearRemScratch.capacity() < count) g_walkNearRemScratch.reserve(count);
    for (uint32_t b = failedBucket; b < numBuckets; ++b) {
        uint32_t idx = g_walkNearBuckets[b].head;
        while (idx != 0xFFFFFFFFu) {
            g_walkNearRemScratch.push_back(items[idx]);
            idx = nextArr[idx];
        }
    }
    const uint32_t w = static_cast<uint32_t>(g_walkNearRemScratch.size());
    if (w > 0) {
        std::memcpy(items, g_walkNearRemScratch.data(), w * sizeof(RenderQueueEntryRaw*));
        vec.last = vec.first + w;
        g_origDrawWalkNear(rawSelf);
    }
}

[[gnu::noinline]] static void tryResolveQolBridge() {
    using FnPrQolGetRaFastLoopBridge =
        void (WINAPI *)(void** outApplyInst, void** outDraw,
                        const bool** outBmActive, const void* const** outBmShader);
    if (HMODULE qolMod = GetModuleHandleA("pr_qol.dll")) {
        auto getBridge = reinterpret_cast<FnPrQolGetRaFastLoopBridge>(
            reinterpret_cast<void*>(GetProcAddress(qolMod, "PrQol_GetRaFastLoopBridge")));
        if (getBridge) {
            getBridge(&s_qolApplyInst, &s_qolDraw, &s_qolBmActive, &s_qolBmShader);
            if (s_qolApplyInst && s_qolDraw && s_qolBmActive && s_qolBmShader) {
                s_qolBridgeResolved = true;
            }
        }
    }
}

static inline bool canUseFastRaSlots(void** shVtbl, const RaShaderRaw* shader) {
    using namespace proffsets::renddx9;
    if (shVtbl[kSlot_RaShader_ApplyInstance] == reinterpret_cast<void*>(&hookRaShaderApplyInstance) &&
        shVtbl[kSlot_RaShader_Draw] == reinterpret_cast<void*>(&hookRaShaderDraw)) {
        return true;
    }
    if (__builtin_expect(!s_qolBridgeResolved && s_qolRetryDue, 0)) {
        s_qolRetryDue = false;
        tryResolveQolBridge();
    }
    return (s_qolBridgeResolved &&
            shVtbl[kSlot_RaShader_ApplyInstance] == s_qolApplyInst &&
            shVtbl[kSlot_RaShader_Draw] == s_qolDraw &&
            !(*s_qolBmActive && *s_qolBmShader == shader));
}

// ---------------------------------------------------------------------------
// O(N) RenderQueue::drawWalkNear replacement
// ---------------------------------------------------------------------------

static PR_HOOK_ALIGN void __attribute__((thiscall)) hookRenderQueueDrawWalkNear(void* rawSelf) {
    using namespace proffsets::renddx9;
    const int64_t t0 = qpcNowRa();
    auto* q = static_cast<uint8_t*>(rawSelf);
    if (!q || q[kRenderQueue_EnabledOff] == 0) return;

    auto& vec = *reinterpret_cast<VC71Vector<RenderQueueEntryRaw*>*>(q + kRenderQueue_EntriesOff);
    const uint32_t count = static_cast<uint32_t>(vec.size());
    if (count == 0) return;

    if (count <= 8 || !g_raBeginPass || !g_raEndPass) {
        g_origDrawWalkNear(rawSelf);
        if (g_profileEnabled) g_ticksWalkNear += (qpcNowRa() - t0);
        return;
    }

    if (g_profileEnabled) {
        ++g_statWalkNearCalls;
        g_statWalkNearEntries += count;
    }

    RenderQueueEntryRaw** items = vec.first;
    RenderQueueEntryRaw* firstNonNull = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        if (items[i]) { firstNonNull = items[i]; break; }
    }
    auto* shader = firstNonNull
        ? *reinterpret_cast<RaShaderRaw**>(reinterpret_cast<uint8_t*>(firstNonNull) + kRqEntry_ShaderOff)
        : nullptr;
    if (!shader) {
        g_origDrawWalkNear(rawSelf);
        if (g_profileEnabled) g_ticksWalkNear += (qpcNowRa() - t0);
        return;
    }

    // Build O(N) material buckets preserving exact first-seen material order & per-material entry order.
    if (++g_walkNearGen == 0) {
        if (!g_walkNearHash.empty()) {
            std::memset(g_walkNearHash.data(), 0, g_walkNearHash.size() * sizeof(MatHashSlot));
        }
        g_walkNearGen = 1;
    }
    const uint32_t gen = g_walkNearGen;
    g_walkNearBuckets.clear();
    if (__builtin_expect(g_walkNearHash.empty(), 0)) {
        growWalkNearHash(gen);
    }
    if (g_walkNearNext.size() < count) g_walkNearNext.resize(count);
    uint32_t* const nextArr = g_walkNearNext.data();

    MatHashSlot* hashTbl = g_walkNearHash.data();
    uint32_t hashMask = g_walkNearHashMask;
    uint32_t hashShift = g_walkNearHashShift;
    bool overflow = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (i + 4u < count) {
            __builtin_prefetch(items[i + 4u], 0, 1);
        }
        RenderQueueEntryRaw* e = items[i];
        if (!e || !e->material) continue;
        const float dist = safeEntryDist(e);
        void* mat = e->material;
        uint32_t slot = walkNearMatSlot(mat, hashShift, hashMask);
        for (;;) {
            MatHashSlot& hs = hashTbl[slot];
            if (hs.gen != gen) {
                const uint32_t bIdx = static_cast<uint32_t>(g_walkNearBuckets.size());
                if (__builtin_expect(bIdx > (hashMask >> 1), 0)) {
                    if (!growWalkNearHash(gen)) {
                        overflow = true;
                        break;
                    }
                    hashTbl = g_walkNearHash.data();
                    hashMask = g_walkNearHashMask;
                    hashShift = g_walkNearHashShift;
                    uint32_t nSlot = walkNearMatSlot(mat, hashShift, hashMask);
                    while (hashTbl[nSlot].gen == gen) {
                        nSlot = (nSlot + 1u) & hashMask;
                    }
                    hashTbl[nSlot] = MatHashSlot{mat, bIdx, gen};
                } else {
                    hs.gen = gen;
                    hs.material = mat;
                    hs.bucketIdx = bIdx;
                }
                g_walkNearBuckets.push_back(MatBucket{mat, i, i, dist});
                break;
            }
            if (hs.material == mat) {
                MatBucket& b = g_walkNearBuckets[hs.bucketIdx];
                nextArr[b.tail] = i;
                b.tail = i;
                if (dist < b.minDist) b.minDist = dist;
                break;
            }
            slot = (slot + 1u) & hashMask;
        }
        if (overflow) break;
    }

    if (overflow) {
        g_origDrawWalkNear(rawSelf);
        if (g_profileEnabled) g_ticksWalkNear += (qpcNowRa() - t0);
        return;
    }
    for (const auto& b : g_walkNearBuckets) {
        nextArr[b.tail] = 0xFFFFFFFFu;
    }

    const uint32_t numBuckets = static_cast<uint32_t>(g_walkNearBuckets.size());
    const uint32_t sortMode = *reinterpret_cast<const uint32_t*>(q + kRenderQueue_SortModeOff);
    if (sortMode == 1u && numBuckets > 1u) {
        // Preserve front-to-back material order for GPU Early-Z (~21 buckets vs ~N entries).
        std::sort(g_walkNearBuckets.begin(), g_walkNearBuckets.end(),
                  [](const MatBucket& a, const MatBucket& b) noexcept {
                      return a.minDist < b.minDist;
                  });
    }

    *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(shader) + kRaShader_QueueProfilerOff) = q + kRenderQueue_ProfilerOff;
    void** shVtbl = *reinterpret_cast<void***>(shader);
    if (!reinterpret_cast<FnBegin>(shVtbl[kSlot_RaShader_Begin])(shader, firstNonNull)) {
        if (g_profileEnabled) g_ticksWalkNear += (qpcNowRa() - t0);
        return;
    }
    g_raBeginPass(shader, 0);

    if (g_profileEnabled) g_statWalkNearGroups += numBuckets;

    const bool fastRaSlotsOk =
        (g_stateManagerPtr && *g_stateManagerPtr && g_stateMgrPreDraw &&
         canUseFastRaSlots(*reinterpret_cast<void***>(shader), shader));
    uint8_t* const globalConstBlk = getGlobalConstBlock(g_raShaderConstantsPtr);

    bool bucket0PreApplied = false;
    bool bucket0Failed = false;
    const PassPlan* callPlan = nullptr;
    IDirect3DVertexShader9* callOrigVs = nullptr;
    uint32_t callVbBaseOffset = 0;
    const bool callInstActive =
        (g_optInstancing && fastRaSlotsOk && !isInstProbeEnabled() &&
         tryPrepareInstancedWalkNear(shader, items, nextArr, count, numBuckets, globalConstBlk,
                                      bucket0PreApplied, bucket0Failed, callPlan, callOrigVs, callVbBaseOffset));

    uint32_t failedBucket = numBuckets;
    if (callInstActive) {
        failedBucket = executeInstancedWalkNear(shader, items, nextArr, numBuckets,
                                                callPlan, callOrigVs, callVbBaseOffset, globalConstBlk);
    } else if (bucket0Failed) {
        failedBucket = 0;
    } else {
        for (uint32_t b = 0; b < numBuckets; ++b) {
            const MatBucket& bucket = g_walkNearBuckets[b];
            void* mat = bucket.material;
            void** matVtbl = *reinterpret_cast<void***>(mat);
            RenderQueueEntryRaw* firstEntry = items[bucket.head];
            if (!(b == 0 && bucket0PreApplied)) {
                if (reinterpret_cast<FnApplyStreams>(matVtbl[kSlot_Mat_ApplyStreams])(mat, shader) == 0) {
                    failedBucket = b;
                    break;
                }
                g_materialStateDirty = true;
                g_cachedMat.material = nullptr;
                shVtbl = *reinterpret_cast<void***>(shader);
                reinterpret_cast<FnApplyTemplate>(shVtbl[kSlot_RaShader_ApplyTemplate])(shader, firstEntry);
            }

            const PassPlan* plan = g_activePlan;
            const bool canFastLoop =
                (fastRaSlotsOk && plan && plan->canBypass && plan->shader == shader &&
                 (plan->instanceFallbackOps.empty() || plan->instanceFallbackOnlyRs));

            if (canFastLoop) {
                MaterialDipParams dip{};
                if (!fetchMaterialDip(mat, matVtbl, dip)) continue;

                IDirect3DDevice9* const dev = shader->device;
                ID3DXEffect* const eff = shader->effect;
                if (__builtin_expect(isInstProbeEnabled(), 0)) {
                    if (!plan->instanceFallbackOps.empty()) {
                        executeDirectOps(dev, eff, firstEntry,
                                         plan->instanceFallbackOps.data(),
                                         static_cast<uint32_t>(plan->instanceFallbackOps.size()),
                                         plan->instanceFallbackMetas.data(),
                                         globalConstBlk, false);
                    }
                    flushPreDrawApply(*g_stateManagerPtr, eff);
                    probeAnalyzeWalkNearBucket(plan, dev, items, nextArr, bucket.head, dip.primitiveCount);
                }
                emitNonInstancedDirectLoop(dev, eff, plan, dip, items, nextArr, bucket.head, globalConstBlk);
            } else {
                emitVirtualFallbackLoop(shader, shVtbl, items, nextArr, bucket.head);
                if (__builtin_expect(isInstProbeEnabled() && plan && plan->canBypass && plan->shader == shader, 0)) {
                    MaterialDipParams dip{};
                    fetchMaterialDip(mat, matVtbl, dip);
                    probeAnalyzeWalkNearBucket(plan, shader->device, items, nextArr, bucket.head, dip.primitiveCount);
                }
            }
        }
    }

    g_raEndPass(shader);
    shVtbl = *reinterpret_cast<void***>(shader);
    reinterpret_cast<FnEnd>(shVtbl[kSlot_RaShader_End])(shader);

    if (__builtin_expect(failedBucket < numBuckets, 0)) {
        reconstructAndFallbackWalkNear(rawSelf, vec, items, nextArr, count, failedBucket, numBuckets);
    }
    if (g_profileEnabled) g_ticksWalkNear += (qpcNowRa() - t0);
}

// ---------------------------------------------------------------------------
// RenderQueue::drawWalkDefault replacement
// ---------------------------------------------------------------------------

static inline void applyTransparentPassStates(void* sm) {
    using namespace proffsets::renddx9;
    using FnSetRS = HRESULT (__stdcall *)(void*, DWORD, DWORD);
    void** vt = *reinterpret_cast<void***>(sm);
    auto setRS = reinterpret_cast<FnSetRS>(vt[kSlot_StateMgr_SetRenderState]);
    setRS(sm, D3DRS_ALPHATESTENABLE, TRUE);
    setRS(sm, D3DRS_ALPHAREF, 0);
    setRS(sm, D3DRS_ALPHAFUNC, D3DCMP_GREATER); // numeric 5
    setRS(sm, D3DRS_ALPHABLENDENABLE, TRUE);
    setRS(sm, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    setRS(sm, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    g_lastRsValid[0] = g_lastRsValid[1] = g_lastRsValid[2] = g_lastRsValid[3] = false;
}

static PR_HOOK_ALIGN void __attribute__((thiscall)) hookRenderQueueDrawWalkDefault(void* rawSelf) {
    using namespace proffsets::renddx9;
    auto* q = static_cast<uint8_t*>(rawSelf);
    if (!q || !g_raBeginPass || !g_raEndPass || !g_stateManagerPtr || !*g_stateManagerPtr) {
        g_origDrawWalkDefault(rawSelf);
        return;
    }

    auto& vec = *reinterpret_cast<VC71Vector<RenderQueueEntryRaw*>*>(q + kRenderQueue_EntriesOff);
    const uint32_t initialCount = static_cast<uint32_t>(vec.size());
    if (initialCount == 0) return;

    const int64_t t0 = qpcNowRa();
    if (g_profileEnabled) {
        ++g_statWalkDefCalls;
        g_statWalkDefEntries += initialCount;
    }

    const uint32_t sharedKey = *reinterpret_cast<const uint32_t*>(q + kRenderQueue_SharedKeyOff);
    const bool transparentPass = (q[kRenderQueue_TransparentPassOff] != 0);
    void* const sm = *g_stateManagerPtr;
    uint8_t* const globalConstBlk = getGlobalConstBlock(g_raShaderConstantsPtr);

    // Coalesce distant (>= 48m) transparent entries into 24m depth slabs grouped by (shader, material).
    if (transparentPass && initialCount >= 16) {
        RenderQueueEntryRaw** items = vec.first;
        auto entryDist = [](const RenderQueueEntryRaw* e) -> float {
            if (!e) return 0.0f;
            const auto* op = static_cast<const uint8_t*>(e->objectParameters);
            return op ? *reinterpret_cast<const float*>(op + kObjParams_DistanceOff) : 0.0f;
        };
        auto shaderRank = [](const RenderQueueEntryRaw* e) -> uint8_t {
            if (!e) return 3;
            const auto* sh = *reinterpret_cast<const RaShaderRaw* const*>(
                reinterpret_cast<const uint8_t*>(e) + kRqEntry_ShaderOff);
            if (!sh) return 3;
            const char* nm = sh->name.c_str();
            if (!nm) return 3;
            if ((nm[0] == 't' || nm[0] == 'T') && (nm[1] == 'r' || nm[1] == 'R')) return 0;
            if ((nm[0] == 'l' || nm[0] == 'L') && (nm[1] == 'e' || nm[1] == 'E')) return 1;
            return 2;
        };

        uint32_t idx = 0;
        while (idx < initialCount) {
            if (!items[idx]) { ++idx; continue; }
            const float d0 = entryDist(items[idx]);
            if (d0 < 48.0f) break;
            const int slab = static_cast<int>(d0 * (1.0f / 24.0f));
            uint32_t end = idx + 1;
            while (end < initialCount) {
                if (!items[end]) break;
                const float de = entryDist(items[end]);
                if (de < 48.0f || static_cast<int>(de * (1.0f / 24.0f)) != slab) break;
                ++end;
            }
            if (end - idx >= 2) {
                const uint32_t span = end - idx;
                g_walkDefSortBuf.resize(span);
                for (uint32_t k = 0; k < span; ++k) {
                    RenderQueueEntryRaw* e = items[idx + k];
                    const auto shAddr = e ? *reinterpret_cast<const uintptr_t*>(
                        reinterpret_cast<const uint8_t*>(e) + kRqEntry_ShaderOff) : 0u;
                    g_walkDefSortBuf[k] = WalkDefSortKey{
                        shaderRank(e),
                        shAddr,
                        e ? reinterpret_cast<uintptr_t>(e->material) : 0u,
                        k,
                        e
                    };
                }
                std::sort(g_walkDefSortBuf.begin(), g_walkDefSortBuf.end(),
                          [](const WalkDefSortKey& a, const WalkDefSortKey& b) {
                              if (a.rank != b.rank) return a.rank < b.rank;
                              if (a.sh != b.sh) return a.sh < b.sh;
                              if (a.mat != b.mat) return a.mat < b.mat;
                              return a.origIdx < b.origIdx;
                          });
                for (uint32_t k = 0; k < span; ++k) {
                    items[idx + k] = g_walkDefSortBuf[k].e;
                }
            }
            idx = end;
        }
    }

    RaShaderRaw* shader = nullptr;
    int begunPass = -1;
    int activePass = -1;
    uint32_t passCount = 0;
    void* lastMaterial = nullptr;
    void* lastMatParams = nullptr;
    uint32_t lastKey = 0;
    bool transparentStatesReady = false;

    for (uint32_t i = 0; ; ++i) {
        if (i >= static_cast<uint32_t>(vec.size())) break;
        RenderQueueEntryRaw* e = vec.first[i];
        if (!e) continue;
        bool shaderChanged = false;

        auto* entryShader = *reinterpret_cast<RaShaderRaw**>(reinterpret_cast<uint8_t*>(e) + kRqEntry_ShaderOff);
        if (!entryShader || !e->material) continue;
        uint32_t& entryKey = *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(e) + kRqEntry_KeyOff);
        if (sharedKey) entryKey = sharedKey;

        if (!(shader == entryShader && lastKey == entryKey)) {
            g_inWalkNearBucket = false;
            g_cachedMat.material = nullptr;
            if (shader) {
                if (activePass != -1) {
                    g_raEndPass(shader);
                    activePass = -1;
                }
                if (begunPass != -1) {
                    void** shVtbl = *reinterpret_cast<void***>(shader);
                    reinterpret_cast<FnEnd>(shVtbl[kSlot_RaShader_End])(shader);
                    begunPass = -1;
                }
            }
            shader = entryShader;
            lastKey = entryKey;
            lastMaterial = nullptr;
            lastMatParams = nullptr;
            transparentStatesReady = false;
            if (g_profileEnabled) ++g_statWalkDefShaderSwitches;

            *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(shader) + kRaShader_QueueProfilerOff) = q + kRenderQueue_ProfilerOff;
            shaderChanged = true;
            void** shVtbl = *reinterpret_cast<void***>(shader);
            passCount = reinterpret_cast<FnBegin>(shVtbl[kSlot_RaShader_Begin])(shader, e);
            if (passCount) begunPass = 0;
        }

        if (passCount) {
            for (int pass = begunPass; pass < static_cast<int>(passCount); ++pass) {
                if (activePass != pass) {
                    if (activePass != -1) g_raEndPass(shader);
                    g_raBeginPass(shader, static_cast<uint32_t>(pass));
                    resetDirectCachesAfterPreDraw();
                    activePass = pass;
                    transparentStatesReady = false;
                    lastMaterial = nullptr;
                    lastMatParams = nullptr;
                }

                bool draw = false;
                bool sameMaterial = (!shaderChanged && lastMaterial == e->material);
                if (sameMaterial) {
                    draw = true;
                } else {
                    shaderChanged = false;
                    lastMatParams = nullptr;
                    g_cachedMat.material = nullptr;
                    void** matVtbl = *reinterpret_cast<void***>(e->material);
                    draw = (reinterpret_cast<FnApplyStreams>(matVtbl[kSlot_Mat_ApplyStreams])(e->material, shader) != 0);
                    if (draw) {
                        lastMaterial = e->material;
                        g_materialStateDirty = true;
                    }
                }

                if (draw) {
                    void** shVtbl = *reinterpret_cast<void***>(shader);
                    if (sameMaterial && lastMatParams == e->materialParameters) {
                        if (g_profileEnabled) ++g_statWalkDefTmplSkipped;
                    } else {
                        lastMatParams = e->materialParameters;
                        reinterpret_cast<FnApplyTemplate>(shVtbl[kSlot_RaShader_ApplyTemplate])(shader, e);
                    }

                    const PassPlan* plan = g_activePlan;
                    if (passCount == 1 && plan && plan->canBypass && plan->shader == shader &&
                        (plan->instanceFallbackOps.empty() || plan->instanceFallbackOnlyRs) &&
                        g_stateMgrPreDraw && canUseFastRaSlots(shVtbl, shader)) {
                        void** matVtbl = *reinterpret_cast<void***>(e->material);
                        MaterialDipParams dip{};
                        if (fetchMaterialDip(e->material, matVtbl, dip)) {
                            IDirect3DDevice9* const dev = shader->device;
                            ID3DXEffect* const eff = shader->effect;
                            void* const runMat = e->material;
                            void* const runMatParams = e->materialParameters;
                            const DirectOp* const fbOps = plan->instanceFallbackOps.data();
                            const uint32_t fbCount = static_cast<uint32_t>(plan->instanceFallbackOps.size());
                            const DirectOpMeta* const fbMetas = plan->instanceFallbackMetas.data();
                            const DirectOp* const constOps = plan->directConstOps.data();
                            const uint32_t constCount = static_cast<uint32_t>(plan->directConstOps.size());
                            const DirectOpMeta* const constMetas = plan->directConstMetas.data();
                            const bool hasConstBytes = plan->hasConstBytesOp;

                            uint64_t runPreDrawSkip = 0;
                            uint64_t runCommitSkip = 0;
                            uint64_t runCount = 1;

                            auto emitFastEntry = [&](RenderQueueEntryRaw* fe, bool firstInRun) {
                                applyClipPlanes(dev, fe);
                                if (fbCount > 0) {
                                    executeDirectOps(dev, eff, fe, fbOps, fbCount, fbMetas, globalConstBlk, false);
                                }
                                if (firstInRun) {
                                    if (transparentPass && (!transparentStatesReady || g_effectDirty)) {
                                        applyTransparentPassStates(sm);
                                        g_materialStateDirty = true;
                                        transparentStatesReady = true;
                                    }
                                    if (g_materialStateDirty) {
                                        flushPreDrawApply(sm, eff);
                                    } else {
                                        ++runPreDrawSkip;
                                        ++runCommitSkip;
                                    }
                                    flushTemplateDirectOps(dev, eff, plan, fe, globalConstBlk);
                                } else if (fbCount > 0 && g_materialStateDirty) {
                                    if (transparentPass && (!transparentStatesReady || g_effectDirty)) {
                                        applyTransparentPassStates(sm);
                                        transparentStatesReady = true;
                                    }
                                    if (flushPreDrawApply(sm, eff)) {
                                        flushTemplateDirectOps(dev, eff, plan, fe, globalConstBlk);
                                    }
                                } else if (transparentPass && !transparentStatesReady) {
                                    applyTransparentPassStates(sm);
                                    transparentStatesReady = true;
                                    ++runPreDrawSkip;
                                    ++runCommitSkip;
                                } else {
                                    ++runPreDrawSkip;
                                    ++runCommitSkip;
                                }
                                executeDirectOps(dev, eff, fe, constOps, constCount, constMetas, globalConstBlk, hasConstBytes);
                                if (__builtin_expect(hasConstBytes && g_templateDirectDirty, 0)) {
                                    reapplyTemplateDirectOps(dev, eff, plan, fe, globalConstBlk);
                                    if (transparentPass) {
                                        transparentStatesReady = false;
                                        g_materialStateDirty = true;
                                    }
                                }
                                const int startIndex = dip.startIndexBase + static_cast<int>(fe->tail10C);
                                dev->DrawIndexedPrimitive(dip.primType, dip.baseVertex,
                                                          static_cast<UINT>(dip.minIndex), static_cast<UINT>(dip.numVertices),
                                                          static_cast<UINT>(startIndex), static_cast<UINT>(dip.primitiveCount));
                            };

                            const uint32_t runStartIdx = i;
                            emitFastEntry(e, true);
                            while (i + 1u < static_cast<uint32_t>(vec.size())) {
                                const uint32_t nextIdx = i + 1u;
                                RenderQueueEntryRaw* ne = vec.first[nextIdx];
                                if (!ne) break;
                                auto* nShader = *reinterpret_cast<RaShaderRaw**>(
                                    reinterpret_cast<uint8_t*>(ne) + kRqEntry_ShaderOff);
                                uint32_t& nKey = *reinterpret_cast<uint32_t*>(
                                    reinterpret_cast<uint8_t*>(ne) + kRqEntry_KeyOff);
                                const uint32_t effKey = sharedKey ? sharedKey : nKey;
                                if (nShader != shader || effKey != lastKey ||
                                    ne->material != runMat || ne->materialParameters != runMatParams) {
                                    break;
                                }
                                if (sharedKey) nKey = sharedKey;
                                if (nextIdx + 1u < static_cast<uint32_t>(vec.size())) {
                                    RenderQueueEntryRaw* pe = vec.first[nextIdx + 1u];
                                    if (pe) {
                                        __builtin_prefetch(pe, 0, 1);
                                        if (pe->objectParameters) __builtin_prefetch(pe->objectParameters, 0, 1);
                                    }
                                }
                                ++i;
                                emitFastEntry(ne, false);
                                ++runCount;
                            }
                            if (g_profileEnabled) {
                                g_statPreDrawSkipped += runPreDrawSkip;
                                g_statCommitSkipped  += runCommitSkip;
                                if (runCount > 1) {
                                    g_statWalkDefTmplSkipped += (runCount - 1);
                                }
                                g_statBypassInstance += runCount;
                            }
                            if (__builtin_expect(isInstProbeEnabled(), 0)) {
                                probeAnalyzeWalkDefaultRun(plan, dev, vec.first + runStartIdx,
                                                           static_cast<uint32_t>(runCount));
                            }
                        }
                        continue;
                    }

                    reinterpret_cast<FnApplyInstance>(shVtbl[kSlot_RaShader_ApplyInstance])(shader, e);

                    if (transparentPass) {
                        if (!transparentStatesReady || g_effectDirty) {
                            applyTransparentPassStates(sm);
                            g_materialStateDirty = true;
                            transparentStatesReady = true;
                        }
                    }

                    g_inWalkNearBucket = (passCount == 1);
                    reinterpret_cast<FnDraw>(shVtbl[kSlot_RaShader_Draw])(shader, e);
                    g_inWalkNearBucket = false;
                }
            }
            begunPass = 0;
        }
    }

    g_inWalkNearBucket = false;
    g_cachedMat.material = nullptr;

    if (shader) {
        if (activePass != -1) g_raEndPass(shader);
        if (begunPass != -1) {
            void** shVtbl = *reinterpret_cast<void***>(shader);
            reinterpret_cast<FnEnd>(shVtbl[kSlot_RaShader_End])(shader);
        }
    }

    if (g_profileEnabled) g_ticksWalkDef += (qpcNowRa() - t0);
}

// ---------------------------------------------------------------------------
// RenderQueue::flushWithArg replacement (Wave A2: x87 std::sort elimination)
// ---------------------------------------------------------------------------

static PR_HOOK_ALIGN void __attribute__((thiscall)) hookRenderQueueFlushWithArg(void* rawSelf, uint8_t runDraws) {
    using namespace proffsets::renddx9;
    auto* q = static_cast<uint8_t*>(rawSelf);
    if (!q || q[kRenderQueue_EnabledOff] == 0) return;

    auto& vec = *reinterpret_cast<VC71Vector<RenderQueueEntryRaw*>*>(q + kRenderQueue_EntriesOff);
    if (!vec.first) return;
    const uint32_t count = static_cast<uint32_t>(vec.size());
    if (count == 0) return;

    if (!runDraws) {
        vec.last = vec.first;
        return;
    }

    const uint32_t drawMode = *reinterpret_cast<const uint32_t*>(q + kRenderQueue_DrawModeOff);
    const uint32_t sortMode = *reinterpret_cast<const uint32_t*>(q + kRenderQueue_SortModeOff);
    if ((sortMode != 1u && sortMode != 2u) || drawMode > 1u ||
        !g_queueProfilerBegin || !g_queueProfilerEnd) {
        if (g_profileEnabled) ++g_statFlushFallback;
        g_origFlushWithArg(rawSelf, runDraws);
        return;
    }

    bool useWalkNear = false;
    if (drawMode == 1u) {
        void* rend = g_rendererPtr ? *g_rendererPtr : nullptr;
        if (rend) {
            using FnIsExp = uint8_t (__attribute__((thiscall)) *)(void*);
            void** rVtbl = *reinterpret_cast<void***>(rend);
            useWalkNear = (reinterpret_cast<FnIsExp>(rVtbl[kSlot_Renderer_IsExpansionPack])(rend) == 0);
        } else {
            useWalkNear = true;
        }
    }

    void* const profiler = q + kRenderQueue_ProfilerOff;
    g_queueProfilerBegin(profiler);

    RenderQueueEntryRaw** const items = vec.first;
    if (sortMode == 1u && useWalkNear) {
        if (count > 8u || count <= 1u) {
            // Skip per-entry sort completely; hookRenderQueueDrawWalkNear sorts material buckets by minDist.
            if (g_profileEnabled) ++g_statFlushSkipSort;
        } else {
            insertionSortAscending(items, count);
            if (g_profileEnabled) ++g_statFlushFastSort;
        }
    } else {
        if (count <= 1u) {
            if (g_profileEnabled) ++g_statFlushSkipSort;
        } else if (count <= 8u) {
            if (sortMode == 1u) insertionSortAscending(items, count);
            else                insertionSortDescending(items, count);
            if (g_profileEnabled) ++g_statFlushFastSort;
        } else {
            g_flushSortBuf.resize(count);
            FlushSortKey* const buf = g_flushSortBuf.data();
            for (uint32_t i = 0; i < count; ++i) {
                if (i + 4u < count) {
                    RenderQueueEntryRaw* pe = items[i + 4u];
                    if (pe) {
                        __builtin_prefetch(pe, 0, 1);
                        if (pe->objectParameters) {
                            __builtin_prefetch(static_cast<const uint8_t*>(pe->objectParameters) + kObjParams_DistanceOff, 0, 1);
                        }
                    }
                }
                RenderQueueEntryRaw* e = items[i];
                buf[i] = FlushSortKey{safeEntryDist(e), e};
            }
            if (sortMode == 1u) {
                std::sort(buf, buf + count, [](const FlushSortKey& a, const FlushSortKey& b) noexcept {
                    return a.dist < b.dist;
                });
            } else {
                std::sort(buf, buf + count, [](const FlushSortKey& a, const FlushSortKey& b) noexcept {
                    return a.dist > b.dist;
                });
            }
            for (uint32_t i = 0; i < count; ++i) {
                items[i] = buf[i].entry;
            }
            if (g_profileEnabled) ++g_statFlushFastSort;
        }
    }

    void** const qVtbl = *reinterpret_cast<void***>(rawSelf);
    if (useWalkNear) {
        reinterpret_cast<FnDrawWalkNear>(qVtbl[kSlot_RenderQueue_DrawWalkNear])(rawSelf);
    } else {
        reinterpret_cast<FnDrawWalkDefault>(qVtbl[kSlot_RenderQueue_DrawWalkDefault])(rawSelf);
    }

    vec.last = vec.first;
    g_queueProfilerEnd(profiler);
}

} // namespace ra

// ---------------------------------------------------------------------------
// Public API (propti::)
// ---------------------------------------------------------------------------

bool installRaShaderHooks(HMODULE rendMod, const Config& cfg, LogFn logFn) {
    using namespace ra;
    using namespace proffsets::renddx9;
    if (!rendMod || !cfg.optRaShader) return false;

    uint8_t* base = reinterpret_cast<uint8_t*>(rendMod);
    g_profileEnabled = cfg.profileEnabled;
    g_raShaderConstantsPtr = reinterpret_cast<void**>(base + kGlobal_RaShaderConstants);
    g_stateManagerPtr = reinterpret_cast<void**>(base + kGlobal_StateManager);
    g_effectManagerPtr = reinterpret_cast<void**>(base + kGlobal_EffectManager);
    g_rendererPtr = reinterpret_cast<void**>(base + kGlobal_Renderer);
    g_stateMgrPreDraw = reinterpret_cast<FnStateMgrPreDraw>(base + kFn_StateManagerPreDraw);
    g_raBeginPass = reinterpret_cast<FnBeginPass>(base + kFn_RaShader_BeginPass);
    g_raEndPass = reinterpret_cast<FnEndPass>(base + kFn_RaShader_EndPass);
    g_queueProfilerBegin = reinterpret_cast<FnQueueProfilerBegin>(base + kFn_QueueProfiler_Begin);
    g_queueProfilerEnd = reinterpret_cast<FnQueueProfilerEnd>(base + kFn_QueueProfiler_End);
    g_walkNearBuckets.reserve(512);
    g_walkNearNext.reserve(4096);
    if (g_walkNearHash.empty()) {
        g_walkNearHash.resize(4096u);
        g_walkNearHashMask = 4095u;
        g_walkNearHashShift = 20u;
    }

    g_vtVec4               = base + kVtable_RaParam_Vec4;
    g_vtTexture            = base + kVtable_RaParam_Texture;
    g_vtFloat              = base + kVtable_RaParam_Float;
    g_vtVec3               = base + kVtable_RaParam_Vec3;
    g_vtVec2               = base + kVtable_RaParam_Vec2;
    g_vtInt                = base + kVtable_RaParam_Int;
    g_vtEngineTexture      = base + kVtable_RaParam_EngineTexture;
    g_vtBool               = base + kVtable_RaParam_Bool;
    g_vtFloatSplat         = base + kVtable_RaParam_FloatSplat;
    g_vtMatrixPointerArray = base + kVtable_RaParam_MatrixPointerArray;
    g_vtMat4               = base + kVtable_RaParam_Mat4;
    g_vtBytes              = base + kVtable_RaParam_Bytes;
    g_vtLightRecordPtr     = base + kVtable_RaParam_LightRecordPtr;

    int ok = 0;
    void* origBegin = nullptr;
    void* origEnd = nullptr;
    void* origInst = nullptr;
    void* origTmpl = nullptr;
    void* origDraw = nullptr;

    struct RaSlotSpec {
        int slotIdx;
        uintptr_t expectedFnRva;
        void* replacement;
        void** outOrig;
        const char* label;
    };
    const RaSlotSpec specs[5] = {
        {kSlot_RaShader_Begin,         kFn_RaShader_Begin,         reinterpret_cast<void*>(&hookRaShaderBegin),         &origBegin, "begin"},
        {kSlot_RaShader_End,           kFn_RaShader_End,           reinterpret_cast<void*>(&hookRaShaderEnd),           &origEnd,   "end"},
        {kSlot_RaShader_ApplyInstance, kFn_RaShader_ApplyInstance, reinterpret_cast<void*>(&hookRaShaderApplyInstance), &origInst,  "applyInstance"},
        {kSlot_RaShader_ApplyTemplate, kFn_RaShader_ApplyTemplate, reinterpret_cast<void*>(&hookRaShaderApplyTemplate), &origTmpl,  "applyTemplate"},
        {kSlot_RaShader_Draw,          kFn_RaShader_Draw,          reinterpret_cast<void*>(&hookRaShaderDraw),          &origDraw,  "draw"},
    };

    void** raVtbl = reinterpret_cast<void**>(base + kVtable_RaShader);
    bool allValid = true;
    for (const auto& s : specs) {
        void* expectedFn = base + s.expectedFnRva;
        if (raVtbl[s.slotIdx] != expectedFn) {
            if (logFn) {
                logFn("skip RaShader vslot %s[%d]: actual %p != expected %p",
                      s.label, s.slotIdx, raVtbl[s.slotIdx], expectedFn);
            }
            allValid = false;
        }
    }

    if (allValid) {
        for (int i = 0; i < 5; ++i) {
            const auto& s = specs[i];
            if (patchVtableSlot(raVtbl, static_cast<size_t>(s.slotIdx),
                                reinterpret_cast<uintptr_t>(base + s.expectedFnRva),
                                s.replacement, s.outOrig, logFn, s.label)) {
                ++ok;
            } else {
                for (int r = i - 1; r >= 0; --r) {
                    patchVtableSlotAt(&raVtbl[specs[r].slotIdx], 0, *specs[r].outOrig, nullptr);
                    *specs[r].outOrig = nullptr;
                }
                ok = 0;
                break;
            }
        }
    }

    g_origBegin = reinterpret_cast<FnBegin>(origBegin);
    g_origEnd = reinterpret_cast<FnEnd>(origEnd);
    g_origApplyInstance = reinterpret_cast<FnApplyInstance>(origInst);
    g_origApplyTemplate = reinterpret_cast<FnApplyTemplate>(origTmpl);
    g_origDraw = reinterpret_cast<FnDraw>(origDraw);

    bool okWalk = false;
    bool okDef = false;
    bool okFlush = false;
    if (ok == 5) {
        void** rqVtbl = reinterpret_cast<void**>(base + kVtable_RenderQueue);
        void* origWalkNear = nullptr;
        okWalk = patchVtableSlot(rqVtbl, static_cast<size_t>(kSlot_RenderQueue_DrawWalkNear),
                                 reinterpret_cast<uintptr_t>(base + kFn_RenderQueue_DrawWalkNear),
                                 reinterpret_cast<const void*>(&hookRenderQueueDrawWalkNear),
                                 &origWalkNear, logFn, "RenderQueue::drawWalkNear");
        if (okWalk) {
            g_origDrawWalkNear = reinterpret_cast<FnDrawWalkNear>(origWalkNear);
        }

        void* origWalkDef = nullptr;
        okDef = patchVtableSlot(rqVtbl, static_cast<size_t>(kSlot_RenderQueue_DrawWalkDefault),
                                reinterpret_cast<uintptr_t>(base + kFn_RenderQueue_DrawWalkDefault),
                                reinterpret_cast<const void*>(&hookRenderQueueDrawWalkDefault),
                                &origWalkDef, logFn, "RenderQueue::drawWalkDefault");
        if (okDef) {
            g_origDrawWalkDefault = reinterpret_cast<FnDrawWalkDefault>(origWalkDef);
        }

        if (okWalk && okDef) {
            // Detour RenderQueue::flushWithArg at its function entry (leaving vtable slot +0x08
            // intact at RendDX9+0x03BF40 so bench/hook cpu_profiler's vtable check chains cleanly).
            static constexpr uint8_t kFlushWithArgPrologue[5] = {0x55, 0x8B, 0xEC, 0x51, 0x56};
            okFlush = patchDetourWithTrampoline(
                base + kFn_RenderQueue_FlushWithArg,
                kFlushWithArgPrologue, sizeof(kFlushWithArgPrologue),
                reinterpret_cast<const void*>(&hookRenderQueueFlushWithArg),
                reinterpret_cast<void**>(&g_origFlushWithArg), g_flushStubPage, g_flushStubUsed,
                logFn, "RenderQueue::flushWithArg");
            if (okFlush) {
                protectExecStubReadOnly(g_flushStubPage);
            }
        }
    }

    g_optInstancing = cfg.optInstancing;
    initInstProbe();

    if (logFn) {
        logFn("RaShader Phase 1C/1D/1E/1F hooks installed: %d/5 vtable slots, walkNear=%d walkDef=%d flushWithArg=%d instancing=%d instProbe=%d",
              ok, okWalk ? 1 : 0, okDef ? 1 : 0, okFlush ? 1 : 0, g_optInstancing ? 1 : 0, isInstProbeEnabled() ? 1 : 0);
    }
    return ok == 5;
}

void resetRaShaderCaches() {
    using namespace ra;
    g_planCache.clear();
    g_instDeclCache.releaseAll();
    g_instVbRing.release();
    g_instCapsChecked = false;
    g_instCapsOk = false;
    g_instMaxStreams = 0;
    g_inWalkNearBucket = false;
    g_activePlan = nullptr;
    g_pendingShader = nullptr;
    g_cachedMat = CachedMaterialDip{};
    std::memset(g_lastTex, 0, sizeof(g_lastTex));
    g_compiledPlanSummary.clear();

    // Release oversized high-water scratch buffers across map transitions so
    // rare 32-bit VA spikes do not stay pinned for the rest of the session.
    if (g_walkNearHash.capacity() > 65536u) {
        std::vector<MatHashSlot>().swap(g_walkNearHash);
        g_walkNearHashMask = 0;
        g_walkNearHashShift = 0;
        g_walkNearGen = 0;
    }
    if (g_walkNearBuckets.capacity() > 4096u) {
        std::vector<MatBucket>().swap(g_walkNearBuckets);
    } else {
        g_walkNearBuckets.clear();
    }
    if (g_walkNearNext.capacity() > 16384u) {
        std::vector<uint32_t>().swap(g_walkNearNext);
    } else {
        g_walkNearNext.clear();
    }
    if (g_walkNearRemScratch.capacity() > 8192u) {
        std::vector<RenderQueueEntryRaw*>().swap(g_walkNearRemScratch);
    } else {
        g_walkNearRemScratch.clear();
    }
    if (g_walkDefSortBuf.capacity() > 4096u) {
        std::vector<WalkDefSortKey>().swap(g_walkDefSortBuf);
    } else {
        g_walkDefSortBuf.clear();
    }
    if (g_flushSortBuf.capacity() > 4096u) {
        std::vector<FlushSortKey>().swap(g_flushSortBuf);
    } else {
        g_flushSortBuf.clear();
    }
    shrinkInstancingScratch();
    resetAllPassCaches();
}

void logRaShaderStats(LogFn logFn) {
    using namespace ra;
    if (!logFn || g_statPlansCompiled == 0) return;
    const int64_t freq = qpcFreq();
    const double tickToMs = (freq > 0) ? (1000.0 / static_cast<double>(freq)) : 0.0;

    logFn("RaShader stats: plans=%llu (bypass=%llu stm=%llu fallback=%llu) "
          "tmplBypass=%llu instBypass=%llu constWrites=%llu constSkip=%llu texWrites=%llu texSkip=%llu "
          "effectFallbackOps=%llu deadSkip=%llu preDrawSkip=%llu commitSkip=%llu commitRun=%llu",
          static_cast<unsigned long long>(g_statPlansCompiled),
          static_cast<unsigned long long>(g_statPlansBypassed),
          static_cast<unsigned long long>(g_statPlansStm),
          static_cast<unsigned long long>(g_statPlansFallback),
          static_cast<unsigned long long>(g_statBypassTemplate),
          static_cast<unsigned long long>(g_statBypassInstance),
          static_cast<unsigned long long>(g_statConstWrites),
          static_cast<unsigned long long>(g_statConstSkipped),
          static_cast<unsigned long long>(g_statTexWrites),
          static_cast<unsigned long long>(g_statTexSkipped),
          static_cast<unsigned long long>(g_statEffectFallbackOps),
          static_cast<unsigned long long>(g_statDeadParamsSkipped),
          static_cast<unsigned long long>(g_statPreDrawSkipped),
          static_cast<unsigned long long>(g_statCommitSkipped),
          static_cast<unsigned long long>(g_statCommitRun));
    if (g_statWalkNearCalls > 0) {
        logFn("RenderQueue::drawWalkNear stats: calls=%llu entries=%llu groups=%llu (avgEntries=%.1f avgGroups=%.1f totalMs=%.2f)",
              static_cast<unsigned long long>(g_statWalkNearCalls),
              static_cast<unsigned long long>(g_statWalkNearEntries),
              static_cast<unsigned long long>(g_statWalkNearGroups),
              static_cast<double>(g_statWalkNearEntries) / static_cast<double>(g_statWalkNearCalls),
              static_cast<double>(g_statWalkNearGroups) / static_cast<double>(g_statWalkNearCalls),
              static_cast<double>(g_ticksWalkNear) * tickToMs);
    }
    if (g_statWalkDefCalls > 0) {
        logFn("RenderQueue::drawWalkDefault stats: calls=%llu entries=%llu switches=%llu tmplSkip=%llu (avgEntries=%.1f avgSw=%.1f totalMs=%.2f)",
              static_cast<unsigned long long>(g_statWalkDefCalls),
              static_cast<unsigned long long>(g_statWalkDefEntries),
              static_cast<unsigned long long>(g_statWalkDefShaderSwitches),
              static_cast<unsigned long long>(g_statWalkDefTmplSkipped),
              static_cast<double>(g_statWalkDefEntries) / static_cast<double>(g_statWalkDefCalls),
              static_cast<double>(g_statWalkDefShaderSwitches) / static_cast<double>(g_statWalkDefCalls),
              static_cast<double>(g_ticksWalkDef) * tickToMs);
    }
    if (g_statFlushSkipSort > 0 || g_statFlushFastSort > 0 || g_statFlushFallback > 0) {
        logFn("RenderQueue::flushWithArg stats: flushSkipSort=%llu flushFastSort=%llu flushFallback=%llu",
              static_cast<unsigned long long>(g_statFlushSkipSort),
              static_cast<unsigned long long>(g_statFlushFastSort),
              static_cast<unsigned long long>(g_statFlushFallback));
    }
    if (g_statInstShadersBuilt > 0 || g_statInstShadersFailed > 0 || g_statInstBatches > 0) {
        logFn("RaShader Phase 1F instancing stats: vsBuilt=%llu vsFail=%llu batches=%llu instances=%llu drawsSaved=%llu fallbacks=%llu vbLocks=%llu vbDiscards=%llu",
              static_cast<unsigned long long>(g_statInstShadersBuilt),
              static_cast<unsigned long long>(g_statInstShadersFailed),
              static_cast<unsigned long long>(g_statInstBatches),
              static_cast<unsigned long long>(g_statInstInstances),
              static_cast<unsigned long long>(g_statInstDrawsSaved),
              static_cast<unsigned long long>(g_statInstFallbacks),
              static_cast<unsigned long long>(g_instVbRing.locks),
              static_cast<unsigned long long>(g_instVbRing.discards));
    }
    if (!g_compiledPlanSummary.empty()) {
        std::string line = "RaShader plans:";
        for (const auto& s : g_compiledPlanSummary) {
            line += " ";
            line += s;
        }
        logFn("%s", line.c_str());
    }
    logInstProbeStats(logFn);
    if (g_statEffectFallbackOps > 0) {
        std::unordered_map<std::string, uint64_t> fallbackByName;
        auto accumulate = [&](const std::vector<DirectOpMeta>& metas) {
            for (const auto& m : metas) {
                if (m.hitCount > 0 && m.debugName[0]) {
                    fallbackByName[std::string(m.debugName)] += m.hitCount;
                }
            }
        };
        for (const auto& plan : g_planCache.storage) {
            accumulate(plan.templateFallbackMetas);
            accumulate(plan.instanceFallbackMetas);
            accumulate(plan.directConstMetas);
        }
        if (!fallbackByName.empty()) {
            std::vector<std::pair<uint64_t, const char*>> top;
            top.reserve(fallbackByName.size());
            for (const auto& kv : fallbackByName) top.push_back({kv.second, kv.first.c_str()});
            std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
            std::string line = "RaShader top fallback params:";
            const size_t lim = std::min<size_t>(top.size(), 10);
            for (size_t i = 0; i < lim; ++i) {
                char buf[96];
                std::snprintf(buf, sizeof(buf), " %s=%llu", top[i].second, static_cast<unsigned long long>(top[i].first));
                line += buf;
            }
            logFn("%s", line.c_str());
        }
    }
}

} // namespace propti
