#include "overlap_opt.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "async_lane.h"
#include "pr_math_sse.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "timing.h"

namespace propti {

namespace {

// ---------------------------------------------------------------------------
// Function pointer types & state
// ---------------------------------------------------------------------------

using FnPsmUpdate         = void (__attribute__((thiscall)) *)(void*, float);
using FnPsmOnPathDraw     = void (__attribute__((thiscall)) *)(void*, bool, bool);
using FnPsmCreateInst     = void* (__attribute__((thiscall)) *)(void*, void*);
using FnPsmRemoveInst     = void (__attribute__((thiscall)) *)(void*, void*);
using FnPsmVoid           = void (__attribute__((thiscall)) *)(void*);
using FnPsmApplySettings  = void (__attribute__((thiscall)) *)(void*, const void*);
using FnPsmQueueReclass   = void (__attribute__((thiscall)) *)(void*, void*);
using FnTerrainWorldBegin = void (__attribute__((thiscall)) *)(void*);

using FnSoundUpdateDemo     = void (__attribute__((thiscall)) *)(void*, int, const Mat4*, const Vec3*, bool);
using FnSoundHandleEvent    = void (__attribute__((thiscall)) *)(void*, uint32_t, uint32_t, void*, void*);
using FnHudMgrPaint         = void (__attribute__((thiscall)) *)(void*);
using FnCalcRoomRatio       = float (__attribute__((thiscall)) *)(void*, const Vec3*);
using FnBfSoundEvaluate     = float (__attribute__((thiscall)) *)(void*, void*, const Vec3*);
using FnRenderViewSetFar    = void (__attribute__((thiscall)) *)(void*, float);
using FnRenderViewGetFar    = float (__attribute__((thiscall)) *)(void*);
using FnType1ResolveGeom    = void (__attribute__((thiscall)) *)(void*);
using FnRendererRenderScene = uint8_t (__attribute__((thiscall)) *)(void*, double, const void*, void*);

// WindManager vtable RVAs (verified in retail PRBF2.exe v1.9.0.1 at 0x00920470).
constexpr uintptr_t kVtable_WindManager         = 0x520470; // 0x00920470
constexpr size_t    kSlot_WindMgr_GetWind       = 0x3C / 4; // slot 15
constexpr size_t    kSlot_WindMgr_AddAffector   = 0x40 / 4; // slot 16
constexpr size_t    kSlot_WindMgr_RemAffector   = 0x44 / 4; // slot 17
constexpr uintptr_t kFn_WindMgr_GetWind         = 0x329720; // 0x00729720 (Vec3* __thiscall(this, Vec3* sret, const Vec3* pos), ret 8)
constexpr uintptr_t kFn_WindMgr_AddAffector     = 0x329CB0; // 0x00729CB0 (void __thiscall(this, void* affector), ret 4)
constexpr uintptr_t kFn_WindMgr_RemAffector     = 0x329FB0; // 0x00729FB0 (void __thiscall(this, void* affector), ret 4)

using FnWindMgrGetWind    = Vec3* (__attribute__((thiscall)) *)(void*, Vec3*, const Vec3*);
using FnWindMgrMutateAff  = void (__attribute__((thiscall)) *)(void*, void*);

struct WindAffectorTreeNode {
    WindAffectorTreeNode* left;   // +0x00
    WindAffectorTreeNode* parent; // +0x04
    WindAffectorTreeNode* right;  // +0x08
    void* affector;               // +0x0C
    uint8_t color;                // +0x10
    uint8_t isNil;                // +0x11
};

// ObjectManager spatial-query vtable slots sharing non-thread-safe scratch std::vector at [this+0x60].
// Verified in retail PRBF2.exe (vtable 0x009202E0): all 20 return void or bool in AL/EAX (never ST0).
constexpr size_t    kNumObjMgrGuards = 20u;
void*               g_origObjMgrGuards[kNumObjMgrGuards] = {};

bool g_enabled = false;
bool g_logEnabled = false;
uint8_t* g_exeBase = nullptr;
uint8_t* g_rendBase = nullptr;
LogFn g_logFn = nullptr;
AsyncLane g_psmLane;
AsyncLane g_soundLane;

// Lock-elision counter: >0 strictly while at least one async lane has an unjoined submitted job.
std::atomic<uint32_t> g_asyncOverlapActive{0u};
std::atomic<DWORD>    g_psmSubmitTid{0u};
std::atomic<DWORD>    g_soundSubmitTid{0u};
std::atomic<bool>     g_psmSubmitted{false};
std::atomic<bool>     g_soundSubmitted{false};

// P0-3: Track active g_psmLane worker thread ID so RenderView::setFarPlane/getFarPlane
// intercept off-main-thread mutations without touching shared viewDup.
std::atomic<DWORD>    g_psmWorkerTid{0u};
void*                 g_psmFarOverrideView = nullptr;
float                 g_psmFarOverrideVal  = 0.0f;

// P0-4: Deferred Type1 particle geometry resolutions recorded only by g_psmLane
// and drained strictly on the main thread after joinPsmIfNeeded().
constexpr size_t      kMaxDeferredType1Descs = 64u;
void*                 g_deferredType1Descs[kMaxDeferredType1Descs] = {};
size_t                g_deferredType1Count = 0u;

// P2-1: Secondary Renderer::renderScene recursion guard (main-thread-only).
uint32_t              g_renderSceneDepth = 0u;

FnPsmUpdate           g_origPsmUpdate = nullptr;
FnPsmOnPathDraw       g_origPsmOnPathDraw = nullptr;
FnPsmCreateInst       g_origPsmCreateInst = nullptr;
FnPsmRemoveInst       g_origPsmRemoveInst = nullptr;
FnPsmVoid             g_origPsmClearAll = nullptr;
FnPsmVoid             g_origPsmTogglePause = nullptr;
FnPsmApplySettings    g_origPsmApplySettings = nullptr;
FnPsmVoid             g_origPsmClearMeshList = nullptr;
FnPsmQueueReclass     g_origPsmQueueReclass = nullptr;
FnRenderViewSetFar    g_origRenderViewSetFarPlane = nullptr;
FnRenderViewGetFar    g_origRenderViewGetFarPlane = nullptr;
FnType1ResolveGeom    g_origType1ResolveGeom = nullptr;
FnRendererRenderScene g_origRendererRenderScene = nullptr;

FnTerrainWorldBegin   g_origTerrainWorldBegin = nullptr;
void** g_hookedTerrainVtbl = nullptr;
void** g_lastRejectedTerrainVtbl = nullptr;
bool g_terrainHooked = false;

FnSoundUpdateDemo     g_origSoundUpdateDemo = nullptr;
FnSoundHandleEvent    g_origSoundHandleEvent = nullptr;
FnHudMgrPaint         g_origHudMgrPaint = nullptr;
constexpr size_t      kNumSoundGuards = 30u;
void*                 g_origSoundGuards[kNumSoundGuards] = {};
FnCalcRoomRatio       g_origCalcRoomRatio = nullptr;
bool                  g_roomRatioHooked = false;

FnWindMgrGetWind    g_origWindMgrGetWind = nullptr;
FnWindMgrMutateAff  g_origWindMgrAddAffector = nullptr;
FnWindMgrMutateAff  g_origWindMgrRemAffector = nullptr;
bool                g_psmDeferredJoinActive = false;

CRITICAL_SECTION    g_objMgrLock{};
bool                g_objMgrLockInit = false;

struct RoomRatioCache {
    void* lastSelf = nullptr;
    float lx = 0.0f;
    float ly = 0.0f;
    float lz = 0.0f;
    float lastRatio = 0.0f;
    uint32_t age = 0;
    bool valid = false;
};
RoomRatioCache g_roomRatioCache{};
uint64_t g_statRoomHit = 0;
uint64_t g_statRoomMiss = 0;

inline float calcRoomRatioCached(void* self, const Vec3* pos) {
    if (!g_origCalcRoomRatio) return 0.0f;
    if (!pos) return g_origCalcRoomRatio(self, pos);
    if (g_roomRatioCache.valid && g_roomRatioCache.lastSelf == self && g_roomRatioCache.age < 8u) {
        const float dx = pos->x - g_roomRatioCache.lx;
        const float dy = pos->y - g_roomRatioCache.ly;
        const float dz = pos->z - g_roomRatioCache.lz;
        if (dx * dx + dy * dy + dz * dz < 0.25f) {
            ++g_roomRatioCache.age;
            if (g_logEnabled) ++g_statRoomHit;
            return g_roomRatioCache.lastRatio;
        }
    }
    const float r = g_origCalcRoomRatio(self, pos);
    g_roomRatioCache.lastSelf = self;
    g_roomRatioCache.lx = pos->x;
    g_roomRatioCache.ly = pos->y;
    g_roomRatioCache.lz = pos->z;
    g_roomRatioCache.lastRatio = r;
    g_roomRatioCache.age = 0;
    g_roomRatioCache.valid = true;
    if (g_logEnabled) ++g_statRoomMiss;
    return r;
}

PR_HOOK_ALIGN float __attribute__((thiscall)) hookBfSoundCalcRoomRatio(void* self, const Vec3* listenerPos) {
    return calcRoomRatioCached(self, listenerPos);
}

// ---------------------------------------------------------------------------
// P_snd: BfSound::evaluate spatial obstruction cache + per-tick raycast budget
// ---------------------------------------------------------------------------
FnBfSoundEvaluate g_origBfSoundEvaluate = nullptr;
bool              g_occEvalHooked = false;
const int* const*   g_occDisableSlot = nullptr;
const int* const*   g_occCacheOnSlot = nullptr;
const float* const* g_occOffsetSlot  = nullptr;

constexpr uint32_t kOccCacheSets = 256u; // 2-way set-associative => 512 entries
constexpr uint32_t kOccCacheWays = 2u;
constexpr uint32_t kMaxFreshEvalsPerTick = 4u;

struct OccCacheEntry {
    uint64_t key;
    int64_t  qpc; // 0 = empty/invalid
    float    obstruction;
};

OccCacheEntry g_occCache[kOccCacheSets][kOccCacheWays] = {};
uint32_t g_sndEvalBudgetUsed = 0u;
int64_t  g_sndEvalLastTickQpc = 0;
int64_t  g_sndEvalAutoRollQpc = 0;
int64_t  g_occTtlTicks200ms = 0;

std::atomic<uint64_t> g_statOccHit{0};
std::atomic<uint64_t> g_statOccMiss{0};
std::atomic<uint64_t> g_statOccRetailSkip{0};
std::atomic<uint64_t> g_statOccBudgetDefer{0};

inline uint64_t splitmix64(uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

inline uint64_t mixOccKey(int32_t lx, int32_t ly, int32_t lz,
                          int32_t sx, int32_t sy, int32_t sz,
                          uint32_t distBucket) noexcept {
    uint64_t h = splitmix64(static_cast<uint64_t>(static_cast<uint32_t>(lx)) |
                            (static_cast<uint64_t>(static_cast<uint32_t>(ly)) << 32));
    h ^= splitmix64(static_cast<uint64_t>(static_cast<uint32_t>(lz)) |
                    (static_cast<uint64_t>(static_cast<uint32_t>(sx)) << 32));
    h ^= splitmix64(static_cast<uint64_t>(static_cast<uint32_t>(sy)) |
                    (static_cast<uint64_t>(static_cast<uint32_t>(sz)) << 32));
    h = splitmix64(h ^ static_cast<uint64_t>(distBucket));
    return h;
}

void maybeSyncOpenALDedup() noexcept;

inline void bumpSoundEvalTick(int64_t now) noexcept {
    g_sndEvalBudgetUsed = 0u;
    g_sndEvalLastTickQpc = now;
}

PR_HOOK_ALIGN float __attribute__((thiscall)) hookBfSoundEvaluate(
    void* selfPlus0x10, void* sound, const Vec3* argPos) {
    if (!g_origBfSoundEvaluate) return 0.0f;
    if (!g_exeBase || !selfPlus0x10 || !sound || !argPos) {
        return g_origBfSoundEvaluate(selfPlus0x10, sound, argPos);
    }

    // Retail disable flag check (0x00A2449C: int**, validated once at init).
    if (g_occDisableSlot && *g_occDisableSlot && **g_occDisableSlot != 0) {
        return 0.0f;
    }

    // Check retail per-sound skip counter first (userData slot 2, hi16 > 0 => zero raycasts).
    const bool retailCacheOn = (g_occCacheOnSlot && *g_occCacheOnSlot && **g_occCacheOnSlot != 0);
    void** sndVtbl = vtblOf(sound);
    if (!sndVtbl) {
        return g_origBfSoundEvaluate(selfPlus0x10, sound, argPos);
    }

    // Fetch exact listener endpoint matching retail PRBF2.exe 0x007DF14A..0x007DF151.
    uint8_t* bfSound = static_cast<uint8_t*>(selfPlus0x10) - 0x10;
    void** bfVtbl = vtblOf(bfSound);
    if (!bfVtbl) {
        return g_origBfSoundEvaluate(selfPlus0x10, sound, argPos);
    }
    using FnGetObj = void*(__attribute__((thiscall)) *)(void*);
    using FnGetPos = const Vec3*(__attribute__((thiscall)) *)(void*);
    void* listenerObj = reinterpret_cast<FnGetObj>(bfVtbl[0x24 / 4])(bfSound);
    void** lstVtbl = listenerObj ? vtblOf(listenerObj) : nullptr;
    const Vec3* listenerPos = lstVtbl
        ? reinterpret_cast<FnGetPos>(lstVtbl[0x30 / 4])(listenerObj)
        : nullptr;
    if (!listenerPos) {
        return g_origBfSoundEvaluate(selfPlus0x10, sound, argPos);
    }

    const float dx = argPos->x - listenerPos->x;
    const float dy = argPos->y - listenerPos->y;
    const float dz = argPos->z - listenerPos->z;
    const float distSq = dx * dx + dy * dy + dz * dz;
    if (!std::isfinite(distSq) ||
        !std::isfinite(listenerPos->x) || !std::isfinite(listenerPos->y) || !std::isfinite(listenerPos->z) ||
        !std::isfinite(argPos->x) || !std::isfinite(argPos->y) || !std::isfinite(argPos->z)) {
        return g_origBfSoundEvaluate(selfPlus0x10, sound, argPos);
    }

    // Match retail zero-raycast early exit: dist - max(radius, 0.05f) - offset <= 0.0f.
    using FnGetTmpl = void*(__attribute__((thiscall)) *)(void*);
    using FnGetFloat = float(__attribute__((thiscall)) *)(void*);
    void* tmpl = reinterpret_cast<FnGetTmpl>(sndVtbl[0x70 / 4])(sound);
    void** tmplVtbl = tmpl ? vtblOf(tmpl) : nullptr;
    float rad = tmplVtbl ? reinterpret_cast<FnGetFloat>(tmplVtbl[0x94 / 4])(tmpl) : 0.0f;
    if (!(rad > 0.0f)) rad = 0.05f;
    const float offset = (g_occOffsetSlot && *g_occOffsetSlot) ? **g_occOffsetSlot : 0.0f;
    const float minDist = rad + offset;
    if (minDist >= 0.0f && distSq <= minDist * minDist) {
        g_statOccRetailSkip.fetch_add(1u, std::memory_order_relaxed);
        return 0.0f;
    }

    // Inline retail per-sound skip counter (PRBF2.exe 0x007DF1D6..0x007DF22E):
    // checked AFTER minDist early-out so nearby sounds return 0.0f without decrementing hi16.
    // Kept right before this block while remaining visible to the retailCacheOn budget-defer return.
    uint32_t ud = 0u;
    if (retailCacheOn) {
        using FnGetUserData = uint32_t(__attribute__((thiscall)) *)(void*, int);
        ud = reinterpret_cast<FnGetUserData>(sndVtbl[0x68 / 4])(sound, 2);
        if (ud != 0u && (ud >> 16) > 0u) {
            const uint32_t newUd = (((ud >> 16) - 1u) << 16) | (ud & 0xFFFFu);
            using FnSetUserData = void(__attribute__((thiscall)) *)(void*, int, uint32_t);
            reinterpret_cast<FnSetUserData>(sndVtbl[0x64 / 4])(sound, 2, newUd);
            g_statOccRetailSkip.fetch_add(1u, std::memory_order_relaxed);
            return static_cast<float>(newUd & 0xFFFFu) * (1.0f / 65535.0f);
        }
    }

    const int64_t nowQpc = qpcNow();
    // Automatic QPC tick rollover ONLY when BfSound::updateDemo hook isn't driving ticks (mtOverlap=0).
    if (!g_enabled) {
        maybeSyncOpenALDedup();
        if (g_sndEvalLastTickQpc == 0 || (nowQpc - g_sndEvalLastTickQpc) >= g_sndEvalAutoRollQpc) {
            bumpSoundEvalTick(nowQpc);
        }
    }

    // 2.0 m quantized endpoints + distance bucket (guarded floor + clamped uint32 cast avoid float-to-int UB).
    const int32_t lx = fastFloorIntGuarded(listenerPos->x * 0.5f);
    const int32_t ly = fastFloorIntGuarded(listenerPos->y * 0.5f);
    const int32_t lz = fastFloorIntGuarded(listenerPos->z * 0.5f);
    const int32_t sx = fastFloorIntGuarded(argPos->x * 0.5f);
    const int32_t sy = fastFloorIntGuarded(argPos->y * 0.5f);
    const int32_t sz = fastFloorIntGuarded(argPos->z * 0.5f);
    const float distScaled = std::min(distSq * (1.0f / 64.0f), 4294967040.0f);
    const uint32_t distBucket = (distScaled > 0.0f) ? static_cast<uint32_t>(distScaled) : 0u;
    const uint64_t key = mixOccKey(lx, ly, lz, sx, sy, sz, distBucket);
    const uint32_t setIdx = static_cast<uint32_t>(key) & (kOccCacheSets - 1u);

    OccCacheEntry* set = g_occCache[setIdx];
    for (uint32_t w = 0u; w < kOccCacheWays; ++w) {
        if (set[w].qpc != 0 &&
            (nowQpc - set[w].qpc) <= g_occTtlTicks200ms &&
            set[w].key == key) {
            g_statOccHit.fetch_add(1u, std::memory_order_relaxed);
            const float occ = set[w].obstruction;
            if (retailCacheOn) {
                const float dist = std::sqrt(distSq);
                const uint32_t reuse = (dist >= 175.0f)
                    ? 15u
                    : static_cast<uint32_t>(std::clamp(
                          static_cast<int>(std::exp(dist * 0.01f + 1.0f)), 3, 15));
                const uint32_t occU16 = static_cast<uint32_t>(std::clamp(occ, 0.0f, 1.0f) * 65535.0f);
                using FnSetUserData = void(__attribute__((thiscall)) *)(void*, int, uint32_t);
                reinterpret_cast<FnSetUserData>(sndVtbl[0x64 / 4])(sound, 2, (reuse << 16) | (occU16 & 0xFFFFu));
            }
            return occ;
        }
    }

    g_statOccMiss.fetch_add(1u, std::memory_order_relaxed);
    if (g_sndEvalBudgetUsed >= kMaxFreshEvalsPerTick) {
        if (retailCacheOn) {
            g_statOccBudgetDefer.fetch_add(1u, std::memory_order_relaxed);
            return static_cast<float>(ud & 0xFFFFu) * (1.0f / 65535.0f);
        }
        // retailCacheOn is false so `ud` was not read; preserve a stale cached value for this key
        // if available, otherwise fall back to retail rather than returning 0.0f (unobstructed).
        for (uint32_t w = 0u; w < kOccCacheWays; ++w) {
            if (set[w].qpc != 0 && set[w].key == key) {
                g_statOccBudgetDefer.fetch_add(1u, std::memory_order_relaxed);
                return set[w].obstruction;
            }
        }
        const float occ = g_origBfSoundEvaluate(selfPlus0x10, sound, argPos);
        uint32_t victim = 0u;
        if (set[0].qpc != 0 && (set[1].qpc == 0 || set[1].qpc < set[0].qpc)) {
            victim = 1u;
        }
        set[victim].key = key;
        set[victim].qpc = nowQpc;
        set[victim].obstruction = occ;
        return occ;
    }

    ++g_sndEvalBudgetUsed;
    const float occ = g_origBfSoundEvaluate(selfPlus0x10, sound, argPos);

    uint32_t victim = 0u;
    if (set[0].qpc != 0 && (set[1].qpc == 0 || set[1].qpc < set[0].qpc)) {
        victim = 1u;
    }
    set[victim].key = key;
    set[victim].qpc = nowQpc;
    set[victim].obstruction = occ;
    return occ;
}

struct PsmJobCtx {
    void* self;
    float dt;
};
PsmJobCtx g_psmJob{};

struct SoundJobCtx {
    bool valid = false;
    void* self = nullptr;
    int steps = 0;
    Mat4 listener{};
    Vec3 velocity{};
    bool windActive = false;
};
SoundJobCtx g_pendingSound{};
SoundJobCtx g_activeSound{};

uint64_t g_renderFrameSeq = 0;
uint64_t g_lastSoundFrameSeq = 0;
bool g_stage2LaunchedThisFrame = false;
bool g_enqueueBarrierActive = false;
bool g_renderEndBarrierActive = false;

// Telemetry
uint64_t g_statPsmAsync = 0;
std::atomic<uint64_t> g_statPsmJoinWaits{0};
std::atomic<int64_t>  g_ticksPsmJoinWait{0};
std::atomic<int64_t>  g_maxTicksPsmJoinWait{0};
std::atomic<int64_t>  g_ticksPsmWorker{0};
std::atomic<int64_t>  g_maxTicksPsmWorker{0};

uint64_t g_statSoundAsync = 0;
uint64_t g_statSoundSync = 0;
std::atomic<uint64_t> g_statSoundJoinWaits{0};
std::atomic<uint64_t> g_statOmLockContend{0};
std::atomic<int64_t>  g_ticksSoundJoinWait{0};
std::atomic<int64_t>  g_maxTicksSoundJoinWait{0};
std::atomic<int64_t>  g_ticksSoundWorker{0};
std::atomic<int64_t>  g_maxTicksSoundWorker{0};

inline void recordWorkerTicks(int64_t dtTicks, std::atomic<int64_t>& totalTicks, std::atomic<int64_t>& maxTicks) noexcept {
    if (dtTicks <= 0) return;
    totalTicks.store(totalTicks.load(std::memory_order_relaxed) + dtTicks, std::memory_order_relaxed);
    if (dtTicks > maxTicks.load(std::memory_order_relaxed)) {
        maxTicks.store(dtTicks, std::memory_order_relaxed);
    }
}

void runPsmJob(void* raw) {
    auto* job = static_cast<PsmJobCtx*>(raw);
    g_psmFarOverrideView = nullptr;
    g_psmWorkerTid.store(GetCurrentThreadId(), std::memory_order_release);
    if (g_logEnabled) {
        const int64_t t0 = qpcNow();
        g_origPsmUpdate(job->self, job->dt);
        recordWorkerTicks(qpcNow() - t0, g_ticksPsmWorker, g_maxTicksPsmWorker);
    } else {
        g_origPsmUpdate(job->self, job->dt);
    }
    g_psmWorkerTid.store(0u, std::memory_order_release);
    g_psmFarOverrideView = nullptr;
}

void runSoundJob(void* raw) {
    auto* job = static_cast<SoundJobCtx*>(raw);
    if (g_occEvalHooked) {
        bumpSoundEvalTick(qpcNow());
    }
    if (g_logEnabled) {
        const int64_t t0 = qpcNow();
        g_origSoundUpdateDemo(job->self, job->steps, &job->listener, &job->velocity, job->windActive);
        recordWorkerTicks(qpcNow() - t0, g_ticksSoundWorker, g_maxTicksSoundWorker);
    } else {
        g_origSoundUpdateDemo(job->self, job->steps, &job->listener, &job->velocity, job->windActive);
    }
}

inline void markLaneSubmitted(std::atomic<DWORD>& submitTid, std::atomic<bool>& submittedFlag) noexcept {
    submitTid.store(GetCurrentThreadId(), std::memory_order_release);
    if (!submittedFlag.exchange(true, std::memory_order_acq_rel)) {
        g_asyncOverlapActive.fetch_add(1u, std::memory_order_release);
    }
}

inline void markLaneJoined(std::atomic<DWORD>& submitTid, std::atomic<bool>& submittedFlag) noexcept {
    if (GetCurrentThreadId() == submitTid.load(std::memory_order_acquire) &&
        submittedFlag.exchange(false, std::memory_order_acq_rel)) {
        g_asyncOverlapActive.fetch_sub(1u, std::memory_order_release);
    }
}

inline int64_t joinLaneIfNeeded(AsyncLane& lane, std::atomic<DWORD>& submitTid, std::atomic<bool>& submittedFlag,
                                std::atomic<uint64_t>& joinWaits,
                                std::atomic<int64_t>& ticksWait, std::atomic<int64_t>& maxTicksWait) {
    if (!lane.active() || lane.isSameThread()) return 0;
    if (!lane.isBusy()) {
        markLaneJoined(submitTid, submittedFlag);
        return 0;
    }
    const int64_t t0 = qpcNow();
    const int res = lane.join();
    if (res >= 0) {
        markLaneJoined(submitTid, submittedFlag);
    }
    if (res <= 0) return 0;
    joinWaits.fetch_add(1u, std::memory_order_relaxed);
    const int64_t dt = qpcNow() - t0;
    if (g_logEnabled) {
        ticksWait.fetch_add(dt, std::memory_order_relaxed);
        int64_t cur = maxTicksWait.load(std::memory_order_relaxed);
        while (dt > cur &&
               !maxTicksWait.compare_exchange_weak(cur, dt, std::memory_order_relaxed, std::memory_order_relaxed)) {}
    }
    return dt;
}

inline int64_t joinPsmIfNeeded() {
    return joinLaneIfNeeded(g_psmLane, g_psmSubmitTid, g_psmSubmitted,
                            g_statPsmJoinWaits, g_ticksPsmJoinWait, g_maxTicksPsmJoinWait);
}

inline int64_t joinSoundIfNeeded() {
    return joinLaneIfNeeded(g_soundLane, g_soundSubmitTid, g_soundSubmitted,
                            g_statSoundJoinWaits, g_ticksSoundJoinWait, g_maxTicksSoundJoinWait);
}

// P0-3: RenderView::setFarPlane / getFarPlane hooks prevent g_psmLane from mutating shared viewDup.
PR_HOOK_ALIGN void __attribute__((thiscall)) hookRenderViewSetFarPlane(void* self, float farZ) {
    const DWORD ptid = g_psmWorkerTid.load(std::memory_order_relaxed);
    if (ptid != 0u && GetCurrentThreadId() == ptid) {
        g_psmFarOverrideView = self;
        g_psmFarOverrideVal = farZ;
        return;
    }
    g_origRenderViewSetFarPlane(self, farZ);
}

PR_HOOK_ALIGN float __attribute__((thiscall)) hookRenderViewGetFarPlane(void* self) {
    const DWORD ptid = g_psmWorkerTid.load(std::memory_order_relaxed);
    if (ptid != 0u && GetCurrentThreadId() == ptid && self == g_psmFarOverrideView) {
        return g_psmFarOverrideVal;
    }
    return g_origRenderViewGetFarPlane(self);
}

// P0-4: Defer off-main-thread ParticleSystemTemplateType1::resolveGeometry calls to main thread.
PR_HOOK_ALIGN void __attribute__((thiscall)) hookType1ResolveGeometry(void* desc) {
    const DWORD ptid = g_psmWorkerTid.load(std::memory_order_relaxed);
    if (ptid != 0u && GetCurrentThreadId() == ptid) {
        if (desc) {
            for (size_t i = 0u; i < g_deferredType1Count; ++i) {
                if (g_deferredType1Descs[i] == desc) return;
            }
            if (g_deferredType1Count < kMaxDeferredType1Descs) {
                g_deferredType1Descs[g_deferredType1Count++] = desc;
            }
        }
        return;
    }
    if (g_origType1ResolveGeom) {
        g_origType1ResolveGeom(desc);
    }
}

inline void drainDeferredType1Descs() {
    if (__builtin_expect(g_deferredType1Count == 0u, 1)) return;
    const size_t n = g_deferredType1Count;
    g_deferredType1Count = 0u;
    if (!g_origType1ResolveGeom) return;
    for (size_t i = 0u; i < n; ++i) {
        auto* desc = static_cast<uint8_t*>(g_deferredType1Descs[i]);
        g_deferredType1Descs[i] = nullptr;
        if (!desc || !isReadable(desc, 0x90u)) continue;
        if (*reinterpret_cast<void* const*>(desc + 0x8C) == nullptr) {
            g_origType1ResolveGeom(desc);
        }
    }
}

void preResolveType1ForTemplate(void* tmpl, int depth = 0) {
    if (!tmpl || !g_origType1ResolveGeom || depth > 4) return;
    if (!isReadable(tmpl, 0x90u)) return;
    void** vt = vtblOf(tmpl);
    if (!vt || !isReadable(&vt[3], sizeof(void*))) return;
    using FnGetSystemType = uint32_t (__attribute__((thiscall)) *)(void*);
    const uint32_t sysType = reinterpret_cast<FnGetSystemType>(vt[3])(tmpl);
    auto* bytes = static_cast<uint8_t*>(tmpl);
    if (sysType == 1u) {
        if (*reinterpret_cast<void* const*>(bytes + 0x8C) == nullptr) {
            g_origType1ResolveGeom(tmpl);
        }
    } else if (sysType == 3u) {
        void* child = *reinterpret_cast<void* const*>(bytes + 0x88);
        if (child) {
            preResolveType1ForTemplate(child, depth + 1);
        }
    }
}

// Centralized lock for ObjectManager's non-thread-safe embedded scratch std::vector at [this+0x60].
// Fast-path lock elision: ZERO CriticalSection overhead outside active async overlap!
struct ObjMgrScratchGuard {
    bool locked;
    ObjMgrScratchGuard() noexcept : locked(false) {
        if (!g_objMgrLockInit) return;
        if (g_asyncOverlapActive.load(std::memory_order_acquire) == 0u) return;
        locked = true;
        if (!TryEnterCriticalSection(&g_objMgrLock)) {
            if (g_logEnabled) {
                g_statOmLockContend.fetch_add(1u, std::memory_order_relaxed);
            }
            EnterCriticalSection(&g_objMgrLock);
        }
    }
    ~ObjMgrScratchGuard() noexcept {
        if (locked) {
            LeaveCriticalSection(&g_objMgrLock);
        }
    }
};

template <size_t Idx, typename Ret, typename... Args>
PR_HOOK_ALIGN Ret __attribute__((thiscall)) objMgrGuardThunk(void* self, Args... args) {
    static_assert(Idx < kNumObjMgrGuards, "ObjMgr guard index out of range");
    ObjMgrScratchGuard guard;
    using Fn = Ret (__attribute__((thiscall)) *)(void*, Args...);
    return reinterpret_cast<Fn>(g_origObjMgrGuards[Idx])(self, args...);
}

struct ObjMgrGuardDesc {
    size_t slot;
    uintptr_t rva;
    bool allowChain;
    const void* thunk;
    const char* name;
};

// P0-2: Join g_soundLane before BF2HudManager::paint() so all 3D audio work is complete
// before minimap/HUD reads or Present() WndProc events dispatch into BfSound::handleEvent.
PR_HOOK_ALIGN void __attribute__((thiscall)) hookHudMgrPaint(void* self) {
    joinSoundIfNeeded();
    g_origHudMgrPaint(self);
}

// ---------------------------------------------------------------------------
// WindManager read-only getWind hook + affector mutator barriers (Wave A1)
// ---------------------------------------------------------------------------
// Retail WindManager::getWind (PRBF2.exe 0x00729720) calls getWindAffectors(pos, 0.0f),
// which mutates scratch std::set m_affectorsInRange (+0x20). Computing wind directly
// from m_windAffectors (+0x08) is 100% read-only so g_psmLane can run concurrently
// with ObjectDrawer::enqueue / WindManager readers without joining PSM early.
PR_HOOK_ALIGN Vec3* __attribute__((thiscall)) hookWindMgrGetWind(
    void* rawSelf, Vec3* sret, const Vec3* pos) {
    if (!rawSelf || !sret || !pos) {
        return g_origWindMgrGetWind ? g_origWindMgrGetWind(rawSelf, sret, pos) : sret;
    }
    const auto* self = static_cast<const uint8_t*>(rawSelf);
    const float speed = *reinterpret_cast<const float*>(self + 0x2C);
    float rx = *reinterpret_cast<const float*>(self + 0x30) * speed;
    float ry = *reinterpret_cast<const float*>(self + 0x34) * speed;
    float rz = *reinterpret_cast<const float*>(self + 0x38) * speed;

    const uint32_t affCount = *reinterpret_cast<const uint32_t*>(self + 0x10);
    if (affCount != 0u) {
        const auto* head = *reinterpret_cast<const WindAffectorTreeNode* const*>(self + 0x0C);
        if (head) {
            using FnAffGetBool = uint8_t (__attribute__((thiscall)) *)(void*);
            using FnAffGetPos  = const Vec3* (__attribute__((thiscall)) *)(void*);
            using FnAffGetRad  = float (__attribute__((thiscall)) *)(void*);
            using FnAffGetWind = Vec3* (__attribute__((thiscall)) *)(void*, Vec3*, const Vec3*);

            const WindAffectorTreeNode* cur = head->left;
            uint32_t guardCount = 0u;
            while (cur && cur != head && !cur->isNil && guardCount++ < affCount) {
                void* aff = cur->affector;
                if (aff) {
                    void** affVtbl = vtblOf(aff);
                    if (reinterpret_cast<FnAffGetBool>(affVtbl[0x3C / 4])(aff) != 0u) {
                        const Vec3* centre = reinterpret_cast<FnAffGetPos>(affVtbl[0x48 / 4])(aff);
                        const float dx = centre->x - pos->x;
                        const float dy = centre->y - pos->y;
                        const float dz = centre->z - pos->z;
                        const float range = reinterpret_cast<FnAffGetRad>(affVtbl[0x44 / 4])(aff);
                        if (range * range > dx * dx + dy * dy + dz * dz) {
                            Vec3 localWind{};
                            Vec3* lw = reinterpret_cast<FnAffGetWind>(affVtbl[0x50 / 4])(aff, &localWind, pos);
                            rx += lw->x;
                            ry += lw->y;
                            rz += lw->z;
                        }
                    }
                }
                cur = vc71NextNode<WindAffectorTreeNode, &WindAffectorTreeNode::isNil>(cur);
            }
        }
    }

    sret->x = rx;
    sret->y = ry;
    sret->z = rz;
    return sret;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookWindMgrAddAffector(void* self, void* affector) {
    joinPsmIfNeeded();
    g_origWindMgrAddAffector(self, affector);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookWindMgrRemAffector(void* self, void* affector) {
    joinPsmIfNeeded();
    g_origWindMgrRemAffector(self, affector);
}

// Pre-refresh any dirty Object transforms (OFTransformDirty = 0x00080000) and visual
// bounding radii (OFVisualBoundRadiusDirty = 0x00040000) referenced by live particle system
// instances (Types 0..4 all store owner at inst+0x10) AND active WindAffectors on the main
// thread before g_psmLane runs, so g_psmLane never races on Object::m_flags or transforms.
void preRefreshDirtyEmitterOwners(void* psmSelf) noexcept {
    using FnGetVisAbsTrans = const Mat4* (__attribute__((thiscall)) *)(void*);
    using FnGetVisRad      = float (__attribute__((thiscall)) *)(void*);

    if (psmSelf) {
        const auto* instances = reinterpret_cast<const VC71Vector<uint8_t*>*>(
            static_cast<const uint8_t*>(psmSelf) + 0x10);
        if (instances->first && instances->last > instances->first) {
            uint8_t* const* cur = instances->first;
            uint8_t* const* end = instances->last;
            for (; cur != end; ++cur) {
                uint8_t* inst = *cur;
                if (!inst) continue;
                uint8_t* owner = *reinterpret_cast<uint8_t**>(inst + 0x10);
                if (!owner) continue;
                const uint32_t flags = *reinterpret_cast<const uint32_t*>(owner + 0x04);
                if ((flags & 0x00080000u) != 0u) {
                    void** ownerVtbl = vtblOf(owner);
                    reinterpret_cast<FnGetVisAbsTrans>(ownerVtbl[0x8C / 4])(owner);
                }
                if ((flags & 0x00040000u) != 0u) {
                    void** ownerVtbl = vtblOf(owner);
                    reinterpret_cast<FnGetVisRad>(ownerVtbl[0x90 / 4])(owner);
                }
            }
        }
    }

    // Also pre-refresh WindAffector owners (WindAffector::getAbsolutePosition calls
    // m_object->getAbsoluteTransformation()) before g_psmLane reads them concurrently.
    if (g_exeBase) {
        void* windMgr = *reinterpret_cast<void* const*>(
            g_exeBase + proffsets::exe::kGlobal_WindManager);
        if (windMgr) {
            const auto* wb = static_cast<const uint8_t*>(windMgr);
            const uint32_t count = *reinterpret_cast<const uint32_t*>(wb + 0x10);
            const auto* head = *reinterpret_cast<const WindAffectorTreeNode* const*>(wb + 0x0C);
            if (count > 0u && head) {
                using FnAffBool = uint8_t (__attribute__((thiscall)) *)(void*);
                using FnAffPos  = const Vec3* (__attribute__((thiscall)) *)(void*);
                const WindAffectorTreeNode* cur = head->left;
                uint32_t guard = 0u;
                while (cur && cur != head && !cur->isNil && guard++ < count) {
                    void* aff = cur->affector;
                    if (aff) {
                        void** avt = vtblOf(aff);
                        if (reinterpret_cast<FnAffBool>(avt[0x3C / 4])(aff) != 0u) {
                            reinterpret_cast<FnAffPos>(avt[0x48 / 4])(aff);
                        }
                    }
                    cur = vc71NextNode<WindAffectorTreeNode, &WindAffectorTreeNode::isNil>(cur);
                }
            }
        }
    }
}

void launchPendingSoundAsync() {
    if (!g_pendingSound.valid || g_stage2LaunchedThisFrame || g_renderSceneDepth > 0u) return;
    joinSoundIfNeeded();
    g_activeSound = g_pendingSound;
    g_pendingSound.valid = false;
    g_stage2LaunchedThisFrame = true;
    markLaneSubmitted(g_soundSubmitTid, g_soundSubmitted);
    g_soundLane.submit(&runSoundJob, &g_activeSound);
    ++g_statSoundAsync;
}

void flushPendingSoundSync() {
    joinSoundIfNeeded();
    if (!g_pendingSound.valid) return;
    SoundJobCtx job = g_pendingSound;
    g_pendingSound.valid = false;
    if (g_occEvalHooked) {
        bumpSoundEvalTick(qpcNow());
    }
    g_origSoundUpdateDemo(job.self, job.steps, &job.listener, &job.velocity, job.windActive);
    ++g_statSoundSync;
}

// ---------------------------------------------------------------------------
// Lazy Terrain::worldBegin hook (guarantees Stage 1 join + Stage 2 launch
// even when mt_enqueue=0 and mt_overlap=1!)
// ---------------------------------------------------------------------------

PR_HOOK_ALIGN void __attribute__((thiscall)) hookTerrainWorldBegin(void* self) {
    // Safety fallback when mt_enqueue=0: ensures PSM is joined (when deferred mode is inactive)
    // and BfSound::update is launched right after Terrain::worldBegin.
    g_origTerrainWorldBegin(self);
    if (!g_enabled) return;
    if (!g_psmDeferredJoinActive) {
        joinPsmIfNeeded();
    }
    launchPendingSoundAsync();
}

void ensureTerrainHooked() {
    if (!g_rendBase) return;
    void* terrain = *reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_Terrain);
    if (!terrain) return;
    void** vtbl = *reinterpret_cast<void***>(terrain);
    if (!vtbl || vtbl == g_hookedTerrainVtbl || vtbl == g_lastRejectedTerrainVtbl) return;

    constexpr int slot = proffsets::renddx9::kSlot_Terrain_WorldBegin;
    void* cur = vtbl[slot];
    if (cur == reinterpret_cast<void*>(&hookTerrainWorldBegin)) {
        g_hookedTerrainVtbl = vtbl;
        g_terrainHooked = true;
        return;
    }

    void* expectedFn = g_rendBase + proffsets::renddx9::kFn_Terrain_WorldBegin;
    void* orig = nullptr;
    if (!patchVtableSlot(vtbl, static_cast<size_t>(slot), reinterpret_cast<uintptr_t>(expectedFn),
                         reinterpret_cast<const void*>(&hookTerrainWorldBegin),
                         &orig, g_logFn, "Terrain::worldBegin")) {
        g_lastRejectedTerrainVtbl = vtbl;
        g_terrainHooked = false;
        return;
    }
    g_origTerrainWorldBegin = reinterpret_cast<FnTerrainWorldBegin>(orig);
    g_hookedTerrainVtbl = vtbl;
    g_terrainHooked = true;
    if (g_logFn) {
        g_logFn("Terrain::worldBegin hook installed (vtbl=%p orig=%p)", vtbl, orig);
    }
}

// ---------------------------------------------------------------------------
// ParticleSystemManager hooks
// ---------------------------------------------------------------------------

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPsmUpdate(void* self, float dt) {
    if (__builtin_expect(!g_terrainHooked, 0)) {
        ensureTerrainHooked();
    }
    ++g_renderFrameSeq;
    g_stage2LaunchedThisFrame = false;

    joinPsmIfNeeded();
    drainDeferredType1Descs();
    // Always join any prior-frame g_soundLane before preRefreshDirtyEmitterOwners runs on main
    // thread (1-cycle acquire load when idle; safety barrier if geomStreamTick was skipped).
    joinSoundIfNeeded();
    // Only run PSM::update asynchronously when both ObjectDrawer::enqueue (or deferred WindMgr+Type3)
    // AND GeomStreamTick (end-of-renderFrame, covering beginScene failure / Alt-Tab early exits)
    // guarantee join barriers, and never during a secondary Renderer::renderScene pass.
    if (g_psmLane.active() && g_enqueueBarrierActive && g_renderEndBarrierActive &&
        g_renderSceneDepth == 0u) {
        // P1-1: Unconditionally pre-refresh dirty emitter/affector owners before submitting.
        preRefreshDirtyEmitterOwners(self);
        g_psmJob.self = self;
        g_psmJob.dt = dt;
        markLaneSubmitted(g_psmSubmitTid, g_psmSubmitted);
        g_psmLane.submit(&runPsmJob, &g_psmJob);
        ++g_statPsmAsync;
    } else {
        g_origPsmUpdate(self, dt);
    }
}

PR_HOOK_ALIGN uint8_t __attribute__((thiscall)) hookRendererRenderScene(
    void* self, double time, const void* flags, void* drawObject) {
    joinPsmIfNeeded();
    drainDeferredType1Descs();
    if (g_pendingSound.valid) {
        flushPendingSoundSync();
    }
    joinSoundIfNeeded();
    ++g_renderSceneDepth;
    const uint8_t ok = g_origRendererRenderScene(self, time, flags, drawObject);
    if (g_renderSceneDepth > 0u) --g_renderSceneDepth;
    joinPsmIfNeeded();
    drainDeferredType1Descs();
    if (g_pendingSound.valid) {
        flushPendingSoundSync();
    }
    joinSoundIfNeeded();
    return ok;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPsmOnPathDraw(void* self, bool firstPerson, bool secondPass) {
    // Stage 1 (ParticleMgr::update) must complete before particles draw.
    // Stage 2 (BfSound::update) does NOT need a join here: PSM::onPathDraw has zero
    // LightManager::gatherLightsForSphere calls, and any ObjectManager spatial query is
    // serialized by g_objMgrLock.
    joinPsmIfNeeded();
    drainDeferredType1Descs();
    g_origPsmOnPathDraw(self, firstPerson, secondPass);
}

PR_HOOK_ALIGN void* __attribute__((thiscall)) hookPsmCreateInstance(void* self, void* tmpl) {
    // ParticleInstanceType3::emit spawns child particles directly on g_psmLane;
    // never drain or pre-resolve geometry off the main thread (hookType1ResolveGeometry defers it).
    if (g_psmLane.isSameThread()) {
        return g_origPsmCreateInst(self, tmpl);
    }
    joinPsmIfNeeded();
    drainDeferredType1Descs();
    preResolveType1ForTemplate(tmpl, 0);
    void* inst = g_origPsmCreateInst(self, tmpl);
    // In case ParticleInstanceType3 ctor lazily resolved its child template at +0x88:
    preResolveType1ForTemplate(tmpl, 0);
    return inst;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPsmRemoveInstance(void* self, void* inst) {
    joinPsmIfNeeded();
    g_origPsmRemoveInst(self, inst);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPsmClearAll(void* self) {
    joinPsmIfNeeded();
    g_origPsmClearAll(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPsmTogglePause(void* self) {
    joinPsmIfNeeded();
    g_origPsmTogglePause(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPsmApplySettings(void* self, const void* cfg) {
    joinPsmIfNeeded();
    g_origPsmApplySettings(self, cfg);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPsmClearMeshList(void* self) {
    joinPsmIfNeeded();
    g_origPsmClearMeshList(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPsmQueueReclass(void* self, void* inst) {
    joinPsmIfNeeded();
    g_origPsmQueueReclass(self, inst);
}

// ---------------------------------------------------------------------------
// Wave D2: BF2Audio.dll OpenAL / EAX dirty-state dedup
// ---------------------------------------------------------------------------
// BF2Audio.dll dynamically resolves all OpenAL entry points via GetProcAddress
// into a contiguous global function-pointer table (.data RVA 0x46378..0x4640C)
// and EAXSet via alGetProcAddress("EAXSet") (RVA 0x46428). Patching BF2Audio's
// own table works identically with BOTH retail Creative BF2OpenAL.dll and
// OpenAL-Soft (replacement BF2OpenAL.dll or system OpenAL32.dll), with zero
// inline hooks in any OpenAL binary.

constexpr uint32_t  kBfAudio_TimeDateStamp       = 0x49D09828u; // Mon Mar 30 14:00:08 2009
constexpr uint32_t  kBfAudio_SizeOfImage         = 0x0004D000u;

constexpr uintptr_t kRva_BfAudio_alListenerf     = 0x46390u;
constexpr uintptr_t kRva_BfAudio_alListenerfv    = 0x46394u;
constexpr uintptr_t kRva_BfAudio_alListener3f    = 0x46398u;
constexpr uintptr_t kRva_BfAudio_alGenSources    = 0x463A0u;
constexpr uintptr_t kRva_BfAudio_alDeleteSources = 0x463A4u;
constexpr uintptr_t kRva_BfAudio_alSourcei       = 0x463A8u;
constexpr uintptr_t kRva_BfAudio_alSourcef       = 0x463ACu;
constexpr uintptr_t kRva_BfAudio_alSourcefv      = 0x463B0u;
constexpr uintptr_t kRva_BfAudio_alSourceStop    = 0x463C4u;
constexpr uintptr_t kRva_BfAudio_alSourceRewind  = 0x463C8u;
constexpr uintptr_t kRva_BfAudio_alcMakeCtxCur   = 0x463F0u;
constexpr uintptr_t kRva_BfAudio_alcDestroyCtx   = 0x463F4u;
constexpr uintptr_t kRva_BfAudio_EAXSet          = 0x46428u;

using OalEnum    = int;
using OalInt     = int;
using OalUint    = unsigned int;
using OalSizei   = int;
using OalFloat   = float;
using OalBoolean = char;

constexpr OalEnum kAl_SourceRelative    = 0x0202;
constexpr OalEnum kAl_ConeInnerAngle    = 0x1001;
constexpr OalEnum kAl_ConeOuterAngle    = 0x1002;
constexpr OalEnum kAl_Pitch             = 0x1003;
constexpr OalEnum kAl_Position          = 0x1004;
constexpr OalEnum kAl_Direction         = 0x1005;
constexpr OalEnum kAl_Velocity          = 0x1006;
constexpr OalEnum kAl_Looping           = 0x1007;
constexpr OalEnum kAl_Buffer            = 0x1009;
constexpr OalEnum kAl_Gain              = 0x100A;
constexpr OalEnum kAl_MinGain           = 0x100D;
constexpr OalEnum kAl_MaxGain           = 0x100E;
constexpr OalEnum kAl_Orientation       = 0x100F;
constexpr OalEnum kAl_ReferenceDistance = 0x1020;
constexpr OalEnum kAl_RolloffFactor     = 0x1021;
constexpr OalEnum kAl_ConeOuterGain     = 0x1022;
constexpr OalEnum kAl_MaxDistance       = 0x1023;

using FnAlListenerf      = void (__cdecl *)(OalEnum, OalFloat);
using FnAlListenerfv     = void (__cdecl *)(OalEnum, const OalFloat*);
using FnAlListener3f     = void (__cdecl *)(OalEnum, OalFloat, OalFloat, OalFloat);
using FnAlGenSources     = void (__cdecl *)(OalSizei, OalUint*);
using FnAlDeleteSources  = void (__cdecl *)(OalSizei, const OalUint*);
using FnAlSourcei        = void (__cdecl *)(OalUint, OalEnum, OalInt);
using FnAlSourcef        = void (__cdecl *)(OalUint, OalEnum, OalFloat);
using FnAlSourcefv       = void (__cdecl *)(OalUint, OalEnum, const OalFloat*);
using FnAlSourceOp       = void (__cdecl *)(OalUint);
using FnAlcMakeCtxCur    = OalBoolean (__cdecl *)(void*);
using FnAlcDestroyCtx    = void (__cdecl *)(void*);
using FnEaxSet           = OalEnum (__cdecl *)(const void*, OalUint, OalUint, void*, OalUint);

constexpr uint32_t kOalSourceSlots = 512u; // power of two; BF2Audio caps at <=128 voices + 1 music
constexpr uint32_t kOalSourceMask  = kOalSourceSlots - 1u;
constexpr uint32_t kOalMaxEaxBytes = 128u; // EAXBUFFERPROPERTIES=72, EAXLISTENERPROPERTIES=112

enum OalFieldBit : uint32_t {
    kOalBit_Gain           = 1u << 0,
    kOalBit_Pitch          = 1u << 1,
    kOalBit_MinGain        = 1u << 2,
    kOalBit_MaxGain        = 1u << 3,
    kOalBit_RefDist        = 1u << 4,
    kOalBit_Rolloff        = 1u << 5,
    kOalBit_MaxDist        = 1u << 6,
    kOalBit_ConeOuterGain  = 1u << 7,
    kOalBit_ConeInnerAngle = 1u << 8,
    kOalBit_ConeOuterAngle = 1u << 9,
    kOalBit_Pos            = 1u << 10,
    kOalBit_Vel            = 1u << 11,
    kOalBit_Dir            = 1u << 12,
    kOalBit_Looping        = 1u << 13,
    kOalBit_SourceRelative = 1u << 14,
    kOalBit_Eax            = 1u << 15,
};

struct OalSourceEntry {
    OalUint  source;
    uint32_t mask;
    float    gain;
    float    pitch;
    float    minGain;
    float    maxGain;
    float    refDist;
    float    rolloff;
    float    maxDist;
    float    coneOuterGain;
    float    coneInnerAngle;
    float    coneOuterAngle;
    float    pos[3];
    float    vel[3];
    float    dir[3];
    OalInt   looping;
    OalInt   sourceRelative;
    uint8_t  eaxGuid[16];
    OalUint  eaxProp;
    OalUint  eaxSize;
    uint8_t  eaxData[kOalMaxEaxBytes];
    bool     valid;
};

struct OalListenerState {
    bool     hasGain;
    bool     hasPos;
    bool     hasVel;
    bool     hasOri;
    bool     hasEax;
    float    gain;
    float    pos[3];
    float    vel[3];
    float    ori[6];
    uint8_t  eaxGuid[16];
    OalUint  eaxProp;
    OalUint  eaxSize;
    uint8_t  eaxData[kOalMaxEaxBytes];
};

alignas(64) SRWLOCK g_oalLock = SRWLOCK_INIT;
struct SrwExclusiveGuard {
    SRWLOCK* lock;
    explicit SrwExclusiveGuard(SRWLOCK& l) noexcept : lock(&l) {
        AcquireSRWLockExclusive(lock);
    }
    ~SrwExclusiveGuard() noexcept {
        ReleaseSRWLockExclusive(lock);
    }
};
OalSourceEntry   g_oalSources[kOalSourceSlots] = {};
uint32_t         g_oalSourceCount = 0u;
OalListenerState g_oalListener{};

bool     g_oalDedupEnabled = false;
bool     g_oalDedupHooked  = false;
bool     g_bfAudioRejected = false;
HMODULE  g_bfAudioMod      = nullptr;
uint8_t* g_bfAudioBase     = nullptr;
uint32_t g_oalProbeTick    = 0u;

std::atomic<void*> g_origAlListenerf{nullptr};
std::atomic<void*> g_origAlListenerfv{nullptr};
std::atomic<void*> g_origAlListener3f{nullptr};
std::atomic<void*> g_origAlGenSources{nullptr};
std::atomic<void*> g_origAlDeleteSources{nullptr};
std::atomic<void*> g_origAlSourcei{nullptr};
std::atomic<void*> g_origAlSourcef{nullptr};
std::atomic<void*> g_origAlSourcefv{nullptr};
std::atomic<void*> g_origAlSourceStop{nullptr};
std::atomic<void*> g_origAlSourceRewind{nullptr};
std::atomic<void*> g_origAlcMakeCtxCur{nullptr};
std::atomic<void*> g_origAlcDestroyCtx{nullptr};
std::atomic<void*> g_origEaxSet{nullptr};

std::atomic<uint64_t> g_statOalSkip{0};
std::atomic<uint64_t> g_statOalCall{0};
std::atomic<uint64_t> g_statEaxSkip{0};
std::atomic<uint64_t> g_statEaxCall{0};

inline uint32_t hashOalSource(OalUint source) noexcept {
    return (static_cast<uint32_t>(source) * 2654435761u) & kOalSourceMask;
}

inline bool floatBitsEqual(float a, float b) noexcept {
    uint32_t ua = 0u, ub = 0u;
    std::memcpy(&ua, &a, sizeof(ua));
    std::memcpy(&ub, &b, sizeof(ub));
    return ua == ub;
}

// Never skips a transition to or from 0.0f (mute/unmute or zero-pitch boundary).
inline bool gainOrPitchNearEqual(float cur, float val) noexcept {
    if (floatBitsEqual(cur, val)) return true;
    if (cur > 0.0f && val > 0.0f) {
        return std::fabs(val - cur) <= 1e-4f;
    }
    return false;
}

inline bool vec3NearEqual(const float a[3], const float b[3], float epsSq = 1e-4f) noexcept {
    const float dx = a[0] - b[0];
    const float dy = a[1] - b[1];
    const float dz = a[2] - b[2];
    return (dx * dx + dy * dy + dz * dz) <= epsSq;
}

void clearOalCacheLocked() noexcept {
    std::memset(g_oalSources, 0, sizeof(g_oalSources));
    g_oalSourceCount = 0u;
    std::memset(&g_oalListener, 0, sizeof(g_oalListener));
}

void clearOalDedupCache() noexcept {
    AcquireSRWLockExclusive(&g_oalLock);
    clearOalCacheLocked();
    ReleaseSRWLockExclusive(&g_oalLock);
}

OalSourceEntry* findOalSourceLocked(OalUint source) noexcept {
    uint32_t idx = hashOalSource(source);
    for (uint32_t i = 0u; i < kOalSourceSlots; ++i) {
        OalSourceEntry& e = g_oalSources[idx];
        if (!e.valid) return nullptr;
        if (e.source == source) return &e;
        idx = (idx + 1u) & kOalSourceMask;
    }
    return nullptr;
}

OalSourceEntry* findOrCreateOalSourceLocked(OalUint source) noexcept {
    // Keep at least one empty slot so linear probing & backward-shift delete always terminate.
    if (g_oalSourceCount >= kOalSourceSlots - 1u) {
        clearOalCacheLocked();
    }
    uint32_t idx = hashOalSource(source);
    for (uint32_t i = 0u; i < kOalSourceSlots; ++i) {
        OalSourceEntry& e = g_oalSources[idx];
        if (!e.valid) {
            e.source = source;
            e.mask   = 0u;
            e.valid  = true;
            ++g_oalSourceCount;
            return &e;
        }
        if (e.source == source) return &e;
        idx = (idx + 1u) & kOalSourceMask;
    }
    return nullptr;
}

void invalidateOalSourceLocked(OalUint source) noexcept {
    if (source == 0u) return;
    uint32_t idx = hashOalSource(source);
    for (uint32_t i = 0u; i < kOalSourceSlots; ++i) {
        if (!g_oalSources[idx].valid) return;
        if (g_oalSources[idx].source == source) {
            // Backward-shift deletion keeps the table tombstone-free indefinitely.
            uint32_t hole = idx;
            uint32_t cur = (hole + 1u) & kOalSourceMask;
            while (g_oalSources[cur].valid) {
                const uint32_t home = hashOalSource(g_oalSources[cur].source);
                const bool inRange = (hole <= cur)
                    ? (home <= hole || home > cur)
                    : (home <= hole && home > cur);
                if (inRange) {
                    g_oalSources[hole] = g_oalSources[cur];
                    hole = cur;
                }
                cur = (cur + 1u) & kOalSourceMask;
            }
            g_oalSources[hole].valid = false;
            g_oalSources[hole].source = 0u;
            g_oalSources[hole].mask = 0u;
            if (g_oalSourceCount > 0u) --g_oalSourceCount;
            return;
        }
        idx = (idx + 1u) & kOalSourceMask;
    }
}

PR_HOOK_ALIGN void __cdecl hookAlSourcef(OalUint source, OalEnum param, OalFloat value) {
    auto fn = reinterpret_cast<FnAlSourcef>(g_origAlSourcef.load(std::memory_order_acquire));
    if (!fn) return;
    SrwExclusiveGuard guard(g_oalLock);
    if (source == 0u || !std::isfinite(value) ||
        (param == kAl_Gain && value < 0.0f) ||
        (param == kAl_Pitch && value <= 0.0f)) {
        g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
        fn(source, param, value);
        return;
    }

    uint32_t bit = 0u;
    bool approx = false;
    switch (param) {
        case kAl_Gain:              bit = kOalBit_Gain;           approx = true;  break;
        case kAl_Pitch:             bit = kOalBit_Pitch;          approx = true;  break;
        case kAl_MinGain:           bit = kOalBit_MinGain;        break;
        case kAl_MaxGain:           bit = kOalBit_MaxGain;        break;
        case kAl_ReferenceDistance: bit = kOalBit_RefDist;        break;
        case kAl_RolloffFactor:     bit = kOalBit_Rolloff;        break;
        case kAl_MaxDistance:       bit = kOalBit_MaxDist;        break;
        case kAl_ConeOuterGain:     bit = kOalBit_ConeOuterGain;  break;
        case kAl_ConeInnerAngle:    bit = kOalBit_ConeInnerAngle; break;
        case kAl_ConeOuterAngle:    bit = kOalBit_ConeOuterAngle; break;
        default:
            g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
            fn(source, param, value);
            return;
    }

    OalSourceEntry* e = findOrCreateOalSourceLocked(source);
    if (e) {
        float* field = nullptr;
        switch (param) {
            case kAl_Gain:              field = &e->gain;           break;
            case kAl_Pitch:             field = &e->pitch;          break;
            case kAl_MinGain:           field = &e->minGain;        break;
            case kAl_MaxGain:           field = &e->maxGain;        break;
            case kAl_ReferenceDistance: field = &e->refDist;        break;
            case kAl_RolloffFactor:     field = &e->rolloff;        break;
            case kAl_MaxDistance:       field = &e->maxDist;        break;
            case kAl_ConeOuterGain:     field = &e->coneOuterGain;  break;
            case kAl_ConeInnerAngle:    field = &e->coneInnerAngle; break;
            case kAl_ConeOuterAngle:    field = &e->coneOuterAngle; break;
            default: break;
        }
        if (field) {
            if ((e->mask & bit) != 0u &&
                (approx ? gainOrPitchNearEqual(*field, value) : floatBitsEqual(*field, value))) {
                g_statOalSkip.fetch_add(1u, std::memory_order_relaxed);
                return;
            }
            *field = value;
            e->mask |= bit;
        }
    }

    g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
    fn(source, param, value);
}

PR_HOOK_ALIGN void __cdecl hookAlSourcefv(OalUint source, OalEnum param, const OalFloat* values) {
    auto fn = reinterpret_cast<FnAlSourcefv>(g_origAlSourcefv.load(std::memory_order_acquire));
    if (!fn) return;
    SrwExclusiveGuard guard(g_oalLock);
    if (source == 0u || !values ||
        !std::isfinite(values[0]) || !std::isfinite(values[1]) || !std::isfinite(values[2])) {
        g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
        fn(source, param, values);
        return;
    }

    uint32_t bit = 0u;
    switch (param) {
        case kAl_Position:  bit = kOalBit_Pos; break;
        case kAl_Velocity:  bit = kOalBit_Vel; break;
        case kAl_Direction: bit = kOalBit_Dir; break;
        default:
            g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
            fn(source, param, values);
            return;
    }

    OalSourceEntry* e = findOrCreateOalSourceLocked(source);
    if (e) {
        float* field = (param == kAl_Position) ? e->pos
                     : (param == kAl_Velocity) ? e->vel
                     : e->dir;
        if ((e->mask & bit) != 0u && vec3NearEqual(field, values)) {
            g_statOalSkip.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        field[0] = values[0];
        field[1] = values[1];
        field[2] = values[2];
        e->mask |= bit;
    }

    g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
    fn(source, param, values);
}

PR_HOOK_ALIGN void __cdecl hookAlSourcei(OalUint source, OalEnum param, OalInt value) {
    auto fn = reinterpret_cast<FnAlSourcei>(g_origAlSourcei.load(std::memory_order_acquire));
    if (!fn) return;
    SrwExclusiveGuard guard(g_oalLock);
    if (source == 0u) {
        g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
        fn(source, param, value);
        return;
    }

    // NEVER skip AL_BUFFER — invalidate cached source state when buffer attachment changes.
    if (param == kAl_Buffer) {
        invalidateOalSourceLocked(source);
        g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
        fn(source, param, value);
        return;
    }

    uint32_t bit = 0u;
    if (param == kAl_Looping) {
        bit = kOalBit_Looping;
    } else if (param == kAl_SourceRelative) {
        bit = kOalBit_SourceRelative;
    } else {
        g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
        fn(source, param, value);
        return;
    }

    OalSourceEntry* e = findOrCreateOalSourceLocked(source);
    if (e) {
        OalInt* field = (param == kAl_Looping) ? &e->looping : &e->sourceRelative;
        if ((e->mask & bit) != 0u && *field == value) {
            g_statOalSkip.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        *field = value;
        e->mask |= bit;
    }

    g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
    fn(source, param, value);
}

PR_HOOK_ALIGN void __cdecl hookAlListenerf(OalEnum param, OalFloat value) {
    auto fn = reinterpret_cast<FnAlListenerf>(g_origAlListenerf.load(std::memory_order_acquire));
    if (!fn) return;
    SrwExclusiveGuard guard(g_oalLock);
    if (param != kAl_Gain || !std::isfinite(value)) {
        g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
        fn(param, value);
        return;
    }

    if (g_oalListener.hasGain && gainOrPitchNearEqual(g_oalListener.gain, value)) {
        g_statOalSkip.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    g_oalListener.gain = value;
    g_oalListener.hasGain = true;

    g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
    fn(param, value);
}

PR_HOOK_ALIGN void __cdecl hookAlListenerfv(OalEnum param, const OalFloat* values) {
    auto fn = reinterpret_cast<FnAlListenerfv>(g_origAlListenerfv.load(std::memory_order_acquire));
    if (!fn) return;
    SrwExclusiveGuard guard(g_oalLock);
    if (!values) {
        g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
        fn(param, values);
        return;
    }

    if (param == kAl_Position || param == kAl_Velocity) {
        if (!std::isfinite(values[0]) || !std::isfinite(values[1]) || !std::isfinite(values[2])) {
            g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
            fn(param, values);
            return;
        }
        bool& has = (param == kAl_Position) ? g_oalListener.hasPos : g_oalListener.hasVel;
        float* dst = (param == kAl_Position) ? g_oalListener.pos : g_oalListener.vel;
        if (has && vec3NearEqual(dst, values)) {
            g_statOalSkip.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        dst[0] = values[0];
        dst[1] = values[1];
        dst[2] = values[2];
        has = true;
    } else if (param == kAl_Orientation) {
        for (int i = 0; i < 6; ++i) {
            if (!std::isfinite(values[i])) {
                g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
                fn(param, values);
                return;
            }
        }
        if (g_oalListener.hasOri &&
            vec3NearEqual(g_oalListener.ori, values, 1e-6f) &&
            vec3NearEqual(g_oalListener.ori + 3, values + 3, 1e-6f)) {
            g_statOalSkip.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        std::memcpy(g_oalListener.ori, values, sizeof(g_oalListener.ori));
        g_oalListener.hasOri = true;
    } else {
        g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
        fn(param, values);
        return;
    }

    g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
    fn(param, values);
}

PR_HOOK_ALIGN void __cdecl hookAlListener3f(OalEnum param, OalFloat v1, OalFloat v2, OalFloat v3) {
    auto fn = reinterpret_cast<FnAlListener3f>(g_origAlListener3f.load(std::memory_order_acquire));
    if (!fn) return;
    SrwExclusiveGuard guard(g_oalLock);
    if ((param != kAl_Position && param != kAl_Velocity) ||
        !std::isfinite(v1) || !std::isfinite(v2) || !std::isfinite(v3)) {
        g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
        fn(param, v1, v2, v3);
        return;
    }

    const float v[3] = { v1, v2, v3 };
    bool& has = (param == kAl_Position) ? g_oalListener.hasPos : g_oalListener.hasVel;
    float* dst = (param == kAl_Position) ? g_oalListener.pos : g_oalListener.vel;
    if (has && vec3NearEqual(dst, v)) {
        g_statOalSkip.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    dst[0] = v1;
    dst[1] = v2;
    dst[2] = v3;
    has = true;

    g_statOalCall.fetch_add(1u, std::memory_order_relaxed);
    fn(param, v1, v2, v3);
}

PR_HOOK_ALIGN OalEnum __cdecl hookEaxSet(
    const void* propSetGuid, OalUint prop, OalUint source, void* value, OalUint size) {
    auto fn = reinterpret_cast<FnEaxSet>(g_origEaxSet.load(std::memory_order_acquire));
    if (!fn) return 0;
    SrwExclusiveGuard guard(g_oalLock);
    const bool deferredOrInvalid = (prop == 0u || (prop & 0x80000000u) != 0u);
    if (!propSetGuid || !value || size == 0u || size > kOalMaxEaxBytes || deferredOrInvalid) {
        if (deferredOrInvalid || size > kOalMaxEaxBytes) {
            if (source != 0u) {
                if (OalSourceEntry* e = findOalSourceLocked(source)) {
                    e->mask &= ~kOalBit_Eax;
                }
            } else {
                g_oalListener.hasEax = false;
            }
        }
        g_statEaxCall.fetch_add(1u, std::memory_order_relaxed);
        return fn(propSetGuid, prop, source, value, size);
    }

    if (source != 0u) {
        OalSourceEntry* e = findOalSourceLocked(source);
        if (e && (e->mask & kOalBit_Eax) != 0u &&
            e->eaxProp == prop && e->eaxSize == size &&
            std::memcmp(e->eaxGuid, propSetGuid, 16u) == 0 &&
            std::memcmp(e->eaxData, value, size) == 0) {
            g_statEaxSkip.fetch_add(1u, std::memory_order_relaxed);
            return 0; // AL_NO_ERROR
        }
    } else {
        if (g_oalListener.hasEax &&
            g_oalListener.eaxProp == prop && g_oalListener.eaxSize == size &&
            std::memcmp(g_oalListener.eaxGuid, propSetGuid, 16u) == 0 &&
            std::memcmp(g_oalListener.eaxData, value, size) == 0) {
            g_statEaxSkip.fetch_add(1u, std::memory_order_relaxed);
            return 0; // AL_NO_ERROR
        }
    }

    g_statEaxCall.fetch_add(1u, std::memory_order_relaxed);
    const OalEnum res = fn(propSetGuid, prop, source, value, size);
    if (res == 0) {
        if (source != 0u) {
            OalSourceEntry* e = findOrCreateOalSourceLocked(source);
            if (e) {
                std::memcpy(e->eaxGuid, propSetGuid, 16u);
                e->eaxProp = prop;
                e->eaxSize = size;
                std::memcpy(e->eaxData, value, size);
                e->mask |= kOalBit_Eax;
            }
        } else {
            std::memcpy(g_oalListener.eaxGuid, propSetGuid, 16u);
            g_oalListener.eaxProp = prop;
            g_oalListener.eaxSize = size;
            std::memcpy(g_oalListener.eaxData, value, size);
            g_oalListener.hasEax = true;
        }
    }
    return res;
}

PR_HOOK_ALIGN void __cdecl hookAlGenSources(OalSizei n, OalUint* sources) {
    auto fn = reinterpret_cast<FnAlGenSources>(g_origAlGenSources.load(std::memory_order_acquire));
    if (!fn) return;
    SrwExclusiveGuard guard(g_oalLock);
    fn(n, sources);
    if (n > 0 && sources) {
        for (OalSizei i = 0; i < n; ++i) {
            invalidateOalSourceLocked(sources[i]);
        }
    }
}

PR_HOOK_ALIGN void __cdecl hookAlDeleteSources(OalSizei n, const OalUint* sources) {
    auto fn = reinterpret_cast<FnAlDeleteSources>(g_origAlDeleteSources.load(std::memory_order_acquire));
    SrwExclusiveGuard guard(g_oalLock);
    if (n > 0 && sources) {
        for (OalSizei i = 0; i < n; ++i) {
            invalidateOalSourceLocked(sources[i]);
        }
    }
    if (fn) fn(n, sources);
}

PR_HOOK_ALIGN void __cdecl hookAlSourceStop(OalUint source) {
    auto fn = reinterpret_cast<FnAlSourceOp>(g_origAlSourceStop.load(std::memory_order_acquire));
    SrwExclusiveGuard guard(g_oalLock);
    if (source != 0u) {
        invalidateOalSourceLocked(source);
    }
    if (fn) fn(source);
}

PR_HOOK_ALIGN void __cdecl hookAlSourceRewind(OalUint source) {
    auto fn = reinterpret_cast<FnAlSourceOp>(g_origAlSourceRewind.load(std::memory_order_acquire));
    SrwExclusiveGuard guard(g_oalLock);
    if (source != 0u) {
        invalidateOalSourceLocked(source);
    }
    if (fn) fn(source);
}

PR_HOOK_ALIGN OalBoolean __cdecl hookAlcMakeCtxCur(void* ctx) {
    auto fn = reinterpret_cast<FnAlcMakeCtxCur>(g_origAlcMakeCtxCur.load(std::memory_order_acquire));
    SrwExclusiveGuard guard(g_oalLock);
    clearOalCacheLocked();
    const OalBoolean res = fn ? fn(ctx) : 0;
    clearOalCacheLocked();
    return res;
}

PR_HOOK_ALIGN void __cdecl hookAlcDestroyCtx(void* ctx) {
    auto fn = reinterpret_cast<FnAlcDestroyCtx>(g_origAlcDestroyCtx.load(std::memory_order_acquire));
    SrwExclusiveGuard guard(g_oalLock);
    clearOalCacheLocked();
    if (fn) fn(ctx);
    clearOalCacheLocked();
}

bool validateBfAudioModule(HMODULE mod) noexcept {
    if (!mod) return false;
    const auto* base = reinterpret_cast<const uint8_t*>(mod);
    if (!isReadable(base, sizeof(IMAGE_DOS_HEADER))) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 0x1000) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (!isReadable(nt, sizeof(IMAGE_NT_HEADERS32))) return false;
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    return nt->FileHeader.TimeDateStamp == kBfAudio_TimeDateStamp &&
           nt->OptionalHeader.SizeOfImage == kBfAudio_SizeOfImage;
}

bool patchOalTableSlot(uint8_t* base, uintptr_t rva, void* hookFn, std::atomic<void*>& origOut) noexcept {
    void** slot = reinterpret_cast<void**>(base + rva);
    if (!isReadable(slot, sizeof(void*))) return false;
    void* cur = *slot;
    if (!cur) return false;
    if (cur == hookFn) return true;
    origOut.store(cur, std::memory_order_release);
    InterlockedExchangePointer(slot, hookFn);
    return true;
}

void restoreOalTableSlot(uint8_t* base, uintptr_t rva, void* hookFn, std::atomic<void*>& origOut) noexcept {
    void** slot = reinterpret_cast<void**>(base + rva);
    void* orig = origOut.load(std::memory_order_acquire);
    if (!orig || !isReadable(slot, sizeof(void*))) return;
    if (*slot == hookFn) {
        InterlockedExchangePointer(slot, orig);
    }
}

bool ensureOpenALDedupHooked() {
    if (!g_oalDedupEnabled || g_bfAudioRejected) return false;
    if (!g_bfAudioBase) {
        HMODULE mod = GetModuleHandleA("BF2Audio.dll");
        if (!mod) return false;
        if (!validateBfAudioModule(mod)) {
            g_bfAudioRejected = true;
            if (g_logFn) {
                g_logFn("skip oalDedup: BF2Audio.dll PE header mismatch (mod=%p)", mod);
            }
            return false;
        }
        g_bfAudioMod  = mod;
        g_bfAudioBase = reinterpret_cast<uint8_t*>(mod);
    }

    // Wait until OpenALProvider::open() has populated BF2Audio.dll's OpenAL function table.
    void** sourcefSlot = reinterpret_cast<void**>(g_bfAudioBase + kRva_BfAudio_alSourcef);
    if (!isReadable(sourcefSlot, sizeof(void*)) || !*sourcefSlot) {
        return false;
    }

    AcquireSRWLockExclusive(&g_oalLock);
    const bool needCore = (*sourcefSlot != reinterpret_cast<void*>(&hookAlSourcef));
    void** eaxSlot = reinterpret_cast<void**>(g_bfAudioBase + kRva_BfAudio_EAXSet);
    const bool hasEax = isReadable(eaxSlot, sizeof(void*)) && (*eaxSlot != nullptr);
    const bool needEax = hasEax && (*eaxSlot != reinterpret_cast<void*>(&hookEaxSet));

    if (!needCore && !needEax) {
        ReleaseSRWLockExclusive(&g_oalLock);
        return g_oalDedupHooked;
    }

    clearOalCacheLocked();

    int coreOk = 0;
    if (patchOalTableSlot(g_bfAudioBase, kRva_BfAudio_alListenerf,     reinterpret_cast<void*>(&hookAlListenerf),     g_origAlListenerf))     ++coreOk;
    if (patchOalTableSlot(g_bfAudioBase, kRva_BfAudio_alListenerfv,    reinterpret_cast<void*>(&hookAlListenerfv),    g_origAlListenerfv))    ++coreOk;
    if (patchOalTableSlot(g_bfAudioBase, kRva_BfAudio_alListener3f,    reinterpret_cast<void*>(&hookAlListener3f),    g_origAlListener3f))    ++coreOk;
    if (patchOalTableSlot(g_bfAudioBase, kRva_BfAudio_alGenSources,    reinterpret_cast<void*>(&hookAlGenSources),    g_origAlGenSources))    ++coreOk;
    if (patchOalTableSlot(g_bfAudioBase, kRva_BfAudio_alDeleteSources, reinterpret_cast<void*>(&hookAlDeleteSources), g_origAlDeleteSources)) ++coreOk;
    if (patchOalTableSlot(g_bfAudioBase, kRva_BfAudio_alSourcei,       reinterpret_cast<void*>(&hookAlSourcei),       g_origAlSourcei))       ++coreOk;
    if (patchOalTableSlot(g_bfAudioBase, kRva_BfAudio_alSourcef,       reinterpret_cast<void*>(&hookAlSourcef),       g_origAlSourcef))       ++coreOk;
    if (patchOalTableSlot(g_bfAudioBase, kRva_BfAudio_alSourcefv,      reinterpret_cast<void*>(&hookAlSourcefv),      g_origAlSourcefv))      ++coreOk;
    if (patchOalTableSlot(g_bfAudioBase, kRva_BfAudio_alSourceStop,    reinterpret_cast<void*>(&hookAlSourceStop),    g_origAlSourceStop))    ++coreOk;
    if (patchOalTableSlot(g_bfAudioBase, kRva_BfAudio_alSourceRewind,  reinterpret_cast<void*>(&hookAlSourceRewind),  g_origAlSourceRewind))  ++coreOk;
    if (patchOalTableSlot(g_bfAudioBase, kRva_BfAudio_alcMakeCtxCur,   reinterpret_cast<void*>(&hookAlcMakeCtxCur),   g_origAlcMakeCtxCur))   ++coreOk;
    if (patchOalTableSlot(g_bfAudioBase, kRva_BfAudio_alcDestroyCtx,   reinterpret_cast<void*>(&hookAlcDestroyCtx),   g_origAlcDestroyCtx))   ++coreOk;

    const bool eaxOk = hasEax &&
        patchOalTableSlot(g_bfAudioBase, kRva_BfAudio_EAXSet, reinterpret_cast<void*>(&hookEaxSet), g_origEaxSet);

    if (coreOk == 12) {
        g_oalDedupHooked = true;
    }
    ReleaseSRWLockExclusive(&g_oalLock);

    if (g_logFn && (needCore || needEax)) {
        g_logFn("oalDedup hooks installed: BF2Audio=%p core=%d/12 eax=%d",
                g_bfAudioBase, coreOk, eaxOk ? 1 : 0);
    }
    return g_oalDedupHooked;
}

void maybeSyncOpenALDedup() noexcept {
    if (!g_oalDedupEnabled || g_bfAudioRejected) return;
    if (!g_bfAudioBase) {
        if ((++g_oalProbeTick & 63u) == 1u) {
            ensureOpenALDedupHooked();
        }
        return;
    }
    void* cur = *reinterpret_cast<void* const*>(g_bfAudioBase + kRva_BfAudio_alSourcef);
    if (!cur) return;
    if (__builtin_expect(cur != reinterpret_cast<void*>(&hookAlSourcef), 0)) {
        ensureOpenALDedupHooked();
        return;
    }
    void* curEax = *reinterpret_cast<void* const*>(g_bfAudioBase + kRva_BfAudio_EAXSet);
    if (__builtin_expect(curEax != nullptr && curEax != reinterpret_cast<void*>(&hookEaxSet), 0)) {
        ensureOpenALDedupHooked();
    }
}

void shutdownOpenALDedupHooks() noexcept {
    g_oalDedupEnabled = false;
    AcquireSRWLockExclusive(&g_oalLock);
    if (g_bfAudioBase && GetModuleHandleA("BF2Audio.dll") == g_bfAudioMod) {
        restoreOalTableSlot(g_bfAudioBase, kRva_BfAudio_alListenerf,     reinterpret_cast<void*>(&hookAlListenerf),     g_origAlListenerf);
        restoreOalTableSlot(g_bfAudioBase, kRva_BfAudio_alListenerfv,    reinterpret_cast<void*>(&hookAlListenerfv),    g_origAlListenerfv);
        restoreOalTableSlot(g_bfAudioBase, kRva_BfAudio_alListener3f,    reinterpret_cast<void*>(&hookAlListener3f),    g_origAlListener3f);
        restoreOalTableSlot(g_bfAudioBase, kRva_BfAudio_alGenSources,    reinterpret_cast<void*>(&hookAlGenSources),    g_origAlGenSources);
        restoreOalTableSlot(g_bfAudioBase, kRva_BfAudio_alDeleteSources, reinterpret_cast<void*>(&hookAlDeleteSources), g_origAlDeleteSources);
        restoreOalTableSlot(g_bfAudioBase, kRva_BfAudio_alSourcei,       reinterpret_cast<void*>(&hookAlSourcei),       g_origAlSourcei);
        restoreOalTableSlot(g_bfAudioBase, kRva_BfAudio_alSourcef,       reinterpret_cast<void*>(&hookAlSourcef),       g_origAlSourcef);
        restoreOalTableSlot(g_bfAudioBase, kRva_BfAudio_alSourcefv,      reinterpret_cast<void*>(&hookAlSourcefv),      g_origAlSourcefv);
        restoreOalTableSlot(g_bfAudioBase, kRva_BfAudio_alSourceStop,    reinterpret_cast<void*>(&hookAlSourceStop),    g_origAlSourceStop);
        restoreOalTableSlot(g_bfAudioBase, kRva_BfAudio_alSourceRewind,  reinterpret_cast<void*>(&hookAlSourceRewind),  g_origAlSourceRewind);
        restoreOalTableSlot(g_bfAudioBase, kRva_BfAudio_alcMakeCtxCur,   reinterpret_cast<void*>(&hookAlcMakeCtxCur),   g_origAlcMakeCtxCur);
        restoreOalTableSlot(g_bfAudioBase, kRva_BfAudio_alcDestroyCtx,   reinterpret_cast<void*>(&hookAlcDestroyCtx),   g_origAlcDestroyCtx);
        restoreOalTableSlot(g_bfAudioBase, kRva_BfAudio_EAXSet,          reinterpret_cast<void*>(&hookEaxSet),          g_origEaxSet);
    }
    clearOalCacheLocked();
    ReleaseSRWLockExclusive(&g_oalLock);
}

// ---------------------------------------------------------------------------
// BfSound hooks (slot 5 only + mutator join guards; slot 6 update(int) stays on main thread!)
// ---------------------------------------------------------------------------

PR_HOOK_ALIGN int __attribute__((thiscall)) hookBfSoundOpen(
    void* self, int a0, const void* a1, int a2) {
    joinSoundIfNeeded();
    g_pendingSound.valid = false;
    using Fn = int (__attribute__((thiscall)) *)(void*, int, const void*, int);
    const int ret = reinterpret_cast<Fn>(g_origSoundGuards[7])(self, a0, a1, a2);
    ensureOpenALDedupHooked();
    return ret;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookBfSoundHandleEvent(
    void* self, uint32_t cat, uint32_t ev, void* node, void* data) {
    joinSoundIfNeeded();
    if (cat == 5u && ev == 3u) {
        g_pendingSound.valid = false;
    }
    g_origSoundHandleEvent(self, cat, ev, node, data);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundUpdateDemo(void* self, int steps, const Mat4* listener,
                                                   const Vec3* velocity, bool windActive) {
    // Belt-and-suspenders guard: if ever invoked from g_soundLane itself, run inline.
    if (g_soundLane.isSameThread()) {
        g_origSoundUpdateDemo(self, steps, listener, velocity, windActive);
        return;
    }

    maybeSyncOpenALDedup();

    joinSoundIfNeeded();
    if (g_pendingSound.valid) {
        flushPendingSoundSync();
    }

    // Only defer when renderFrame is actively running every frame (not during skip_render/loading/menus)
    // and the render-frame-end join barrier (geomStreamTick) is installed.
    if (g_soundLane.active() && g_renderEndBarrierActive && listener && velocity &&
        g_renderFrameSeq > 0 && g_renderFrameSeq != g_lastSoundFrameSeq) {
        g_lastSoundFrameSeq = g_renderFrameSeq;
        g_pendingSound.valid = true;
        g_pendingSound.self = self;
        g_pendingSound.steps = steps;
        g_pendingSound.listener = *listener;
        g_pendingSound.velocity = *velocity;
        g_pendingSound.windActive = windActive;
        return;
    }

    g_lastSoundFrameSeq = g_renderFrameSeq;
    if (g_occEvalHooked) {
        bumpSoundEvalTick(qpcNow());
    }
    g_origSoundUpdateDemo(self, steps, listener, velocity, windActive);
    ++g_statSoundSync;
}

template <size_t Idx, bool ClearPending, typename Ret, typename... Args>
PR_HOOK_ALIGN Ret __attribute__((thiscall)) soundGuardThunk(void* self, Args... args) {
    static_assert(Idx < kNumSoundGuards, "Sound guard index out of range");
    joinSoundIfNeeded();
    if constexpr (ClearPending) {
        g_pendingSound.valid = false;
    }
    using Fn = Ret (__attribute__((thiscall)) *)(void*, Args...);
    return reinterpret_cast<Fn>(g_origSoundGuards[Idx])(self, args...);
}

struct SoundGuardDesc {
    size_t slot;
    uintptr_t rva;
    const void* thunk;
    const char* name;
};

} // namespace

bool installOverlapHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LogFn logFn) {
    const bool wantOverlap = cfg.mtOverlap && (rendMod != nullptr);
    const bool wantOccCache = cfg.optSoundObstructionCache && (exeMod != nullptr);
    if (!wantOverlap && !wantOccCache) return false;

    g_logEnabled = cfg.logEnabled;
    const int64_t freq = qpcFreq();
    g_sndEvalAutoRollQpc = std::max<int64_t>(1, (freq * 25) / 1000);
    g_occTtlTicks200ms = std::max<int64_t>(1, (freq * 200) / 1000);
    g_exeBase = reinterpret_cast<uint8_t*>(exeMod);
    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_logFn = logFn;
    uint8_t* exeBase = g_exeBase;
    g_roomRatioHooked = false;
    g_origCalcRoomRatio = nullptr;
    g_roomRatioCache = RoomRatioCache{};
    g_occEvalHooked = false;
    g_origBfSoundEvaluate = nullptr;
    g_psmDeferredJoinActive = false;
    g_oalDedupEnabled = true;
    g_oalDedupHooked = false;
    g_bfAudioRejected = false;
    g_bfAudioMod = nullptr;
    g_bfAudioBase = nullptr;
    g_oalProbeTick = 0u;
    clearOalDedupCache();
    ensureOpenALDedupHooked();
    if (!g_objMgrLockInit) {
        InitializeCriticalSectionAndSpinCount(&g_objMgrLock, 2000u);
        g_objMgrLockInit = true;
    }

    void* orig = nullptr;
    if (wantOccCache) {
        using namespace proffsets::exe;
        auto* evalVt = reinterpret_cast<void**>(exeBase + kVtable_BF2Sound_Evaluator);
        if (patchVtableSlotRva(evalVt, 0u, exeBase, kFn_BF2Sound_Evaluate,
                               reinterpret_cast<const void*>(&hookBfSoundEvaluate),
                               &orig, logFn, "BfSound::evaluate")) {
            g_origBfSoundEvaluate = reinterpret_cast<FnBfSoundEvaluate>(orig);
            g_occEvalHooked = true;
            auto* disSlot = reinterpret_cast<const int* const*>(exeBase + kGlobal_SoundOccDisabled);
            auto* cacheSlot = reinterpret_cast<const int* const*>(exeBase + kGlobal_SoundOccCacheOn);
            auto* offSlot = reinterpret_cast<const float* const*>(exeBase + kGlobal_SoundOccOffset);
            g_occDisableSlot = isReadable(disSlot, sizeof(void*)) ? disSlot : nullptr;
            g_occCacheOnSlot = isReadable(cacheSlot, sizeof(void*)) ? cacheSlot : nullptr;
            g_occOffsetSlot  = isReadable(offSlot, sizeof(void*)) ? offSlot : nullptr;
            std::memset(g_occCache, 0, sizeof(g_occCache));
            g_sndEvalBudgetUsed = 0u;
            g_sndEvalLastTickQpc = 0;
        }
        if (!wantOverlap) {
            if (logFn) {
                logFn("overlap hooks installed: mt_overlap=0 occEval=%d/1 oalDedup=%d",
                      g_occEvalHooked ? 1 : 0, g_oalDedupHooked ? 1 : 0);
            }
            return g_occEvalHooked || g_oalDedupHooked;
        }
    }

    int psmOk = 0;
    using namespace proffsets::renddx9;
    const bool patchPsmGuards = g_enqueueBarrierActive;

    if (patchVtableSlotRva(reinterpret_cast<void**>(g_rendBase + kVtable_ParticleManager), static_cast<size_t>(kSlot_ParticleMgr_Update),
                           g_rendBase, kFn_PSM_Update, reinterpret_cast<const void*>(&hookPsmUpdate), &orig, logFn, "PSM::update")) {
        g_origPsmUpdate = reinterpret_cast<FnPsmUpdate>(orig);
        ++psmOk;
    }
    if (patchVtableSlotRva(reinterpret_cast<void**>(g_rendBase + kVtable_ParticleManager), static_cast<size_t>(kSlot_ParticleMgr_Draw),
                           g_rendBase, kFn_PSM_OnPathDraw, reinterpret_cast<const void*>(&hookPsmOnPathDraw), &orig, logFn, "PSM::onPathDraw")) {
        g_origPsmOnPathDraw = reinterpret_cast<FnPsmOnPathDraw>(orig);
        ++psmOk;
    }
    if (patchPsmGuards) {
        if (patchVtableSlotRva(reinterpret_cast<void**>(g_rendBase + kVtable_ParticleManager), static_cast<size_t>(kSlot_PSM_CreateInstance),
                               g_rendBase, kFn_PSM_CreateInstance, reinterpret_cast<const void*>(&hookPsmCreateInstance), &orig, logFn, "PSM::createInst")) {
            g_origPsmCreateInst = reinterpret_cast<FnPsmCreateInst>(orig);
            ++psmOk;
        }
        if (patchVtableSlotRva(reinterpret_cast<void**>(g_rendBase + kVtable_ParticleManager), static_cast<size_t>(kSlot_PSM_RemoveInstance),
                               g_rendBase, kFn_PSM_RemoveInstance, reinterpret_cast<const void*>(&hookPsmRemoveInstance), &orig, logFn, "PSM::removeInst")) {
            g_origPsmRemoveInst = reinterpret_cast<FnPsmRemoveInst>(orig);
            ++psmOk;
        }
        if (patchVtableSlotRva(reinterpret_cast<void**>(g_rendBase + kVtable_ParticleManager), static_cast<size_t>(kSlot_PSM_ClearAll),
                               g_rendBase, kFn_PSM_ClearAll, reinterpret_cast<const void*>(&hookPsmClearAll), &orig, logFn, "PSM::clearAll")) {
            g_origPsmClearAll = reinterpret_cast<FnPsmVoid>(orig);
            ++psmOk;
        }
        if (patchVtableSlotRva(reinterpret_cast<void**>(g_rendBase + kVtable_ParticleManager), static_cast<size_t>(kSlot_PSM_TogglePause),
                               g_rendBase, kFn_PSM_TogglePause, reinterpret_cast<const void*>(&hookPsmTogglePause), &orig, logFn, "PSM::togglePause")) {
            g_origPsmTogglePause = reinterpret_cast<FnPsmVoid>(orig);
            ++psmOk;
        }
        if (patchVtableSlotRva(reinterpret_cast<void**>(g_rendBase + kVtable_ParticleManager), static_cast<size_t>(kSlot_PSM_ApplySettings),
                               g_rendBase, kFn_PSM_ApplySettings, reinterpret_cast<const void*>(&hookPsmApplySettings), &orig, logFn, "PSM::applySettings")) {
            g_origPsmApplySettings = reinterpret_cast<FnPsmApplySettings>(orig);
            ++psmOk;
        }
        if (patchVtableSlotRva(reinterpret_cast<void**>(g_rendBase + kVtable_ParticleManager), static_cast<size_t>(kSlot_PSM_ClearMeshList),
                               g_rendBase, kFn_PSM_ClearMeshList, reinterpret_cast<const void*>(&hookPsmClearMeshList), &orig, logFn, "PSM::clearMeshList")) {
            g_origPsmClearMeshList = reinterpret_cast<FnPsmVoid>(orig);
            ++psmOk;
        }
    }

    int psmReclassOk = 0;
    int rvFarOk = 0;
    int type1ResolveOk = 0;
    int renderSceneOk = 0;
    if (patchPsmGuards && psmOk == 8) {
        g_origPsmQueueReclass = reinterpret_cast<FnPsmQueueReclass>(g_rendBase + kFn_PSM_QueueReclassification);
        const uintptr_t reclassSites[5] = {
            kCallSite_PSM_Reclass0, kCallSite_PSM_Reclass1, kCallSite_PSM_Reclass2,
            kCallSite_PSM_Reclass3, kCallSite_PSM_Reclass4
        };
        for (size_t i = 0; i < 5u; ++i) {
            void* origReclass = nullptr;
            if (patchRel32Call(g_rendBase + reclassSites[i],
                               reinterpret_cast<uintptr_t>(g_rendBase + kFn_PSM_QueueReclassification),
                               reinterpret_cast<const void*>(&hookPsmQueueReclass),
                               &origReclass, logFn, "PSM::queueReclass")) {
                ++psmReclassOk;
            }
        }
        // P0-3: Intercept RenderView::setFarPlane/getFarPlane on g_psmLane.
        auto* rvVt = reinterpret_cast<void**>(g_rendBase + kVtable_RenderView);
        if (patchVtableSlotRva(rvVt, static_cast<size_t>(kSlot_RenderView_SetFarPlane),
                               g_rendBase, kFn_RenderView_SetFarPlane,
                               reinterpret_cast<const void*>(&hookRenderViewSetFarPlane),
                               &orig, logFn, "RenderView::setFarPlane")) {
            g_origRenderViewSetFarPlane = reinterpret_cast<FnRenderViewSetFar>(orig);
            ++rvFarOk;
        }
        if (patchVtableSlotRva(rvVt, static_cast<size_t>(kSlot_RenderView_GetFarPlane),
                               g_rendBase, kFn_RenderView_GetFarPlane,
                               reinterpret_cast<const void*>(&hookRenderViewGetFarPlane),
                               &orig, logFn, "RenderView::getFarPlane")) {
            g_origRenderViewGetFarPlane = reinterpret_cast<FnRenderViewGetFar>(orig);
            ++rvFarOk;
        }
        // P0-4: Defer off-main-thread Type1 particle resolveGeometry calls.
        void* origType1 = nullptr;
        if (patchRel32Call(g_rendBase + kCallSite_PSM_Type1ResolveGeom,
                           reinterpret_cast<uintptr_t>(g_rendBase + kFn_PSM_Type1ResolveGeom),
                           reinterpret_cast<const void*>(&hookType1ResolveGeometry),
                           &origType1, logFn, "PSM::type1ResolveGeom")) {
            g_origType1ResolveGeom = reinterpret_cast<FnType1ResolveGeom>(origType1);
            type1ResolveOk = 1;
        }
        if (psmReclassOk == 5 && rvFarOk == 2 && type1ResolveOk == 1) {
            g_psmLane.start(THREAD_PRIORITY_NORMAL, 150u);
        }
    }

    int soundOk = 0;
    int soundGuardsOk = 0;
    int soundEventOk = 0;
    int hudPaintOk = 0;
    if (exeBase) {
        using namespace proffsets::exe;
        auto* sndVt = reinterpret_cast<void**>(exeBase + kVtable_BF2Sound);
        // Hook ONLY slot 5 (update(steps, listener, velocity, windActive)).
        // Leave slot 6 (update(steps)) unhooked so live MP runs WeakPtr & camera snapshot on the
        // main thread and then dispatches cleanly into slot 5 with snapshotted value arguments.
        if (patchVtableSlotRva(sndVt, static_cast<size_t>(kSlot_BF2Sound_UpdateDemo),
                               exeBase, kFn_BF2Sound_UpdateDemo, reinterpret_cast<const void*>(&hookSoundUpdateDemo),
                               &orig, logFn, "BfSound::updateDemo")) {
            g_origSoundUpdateDemo = reinterpret_cast<FnSoundUpdateDemo>(orig);
            ++soundOk;
        }
        // Guard BfSound mutator/raycast vtable slots so HUD/UI playSound, createSound, add/tweak,
        // triggers, properties, reverb, isOutdoors, tinnitus/mandown, wind, mute/volume, loadMusic,
        // open, or ~BfSound always join g_soundLane first.
        static const SoundGuardDesc kSoundGuards[kNumSoundGuards] = {
            {  4u, 0x3E1520u,         reinterpret_cast<const void*>(&soundGuardThunk< 0, true,  void*,   uint32_t>),                                     "BfSound::dtor" },
            {  7u, 0x3DE130u,         reinterpret_cast<const void*>(&soundGuardThunk< 1, false, void*,   void*, void*>),                                 "BfSound::createSound" },
            {  8u, 0x3DE1B0u,         reinterpret_cast<const void*>(&soundGuardThunk< 2, false, void>),                                                  "BfSound::loadFiles" },
            { 10u, 0x3DE210u,         reinterpret_cast<const void*>(&soundGuardThunk< 3, false, void,    int>),                                          "BfSound::playInt" },
            { 11u, 0x3DE250u,         reinterpret_cast<const void*>(&soundGuardThunk< 4, false, void,    const void*>),                                  "BfSound::playStr" },
            { 12u, 0x3DE230u,         reinterpret_cast<const void*>(&soundGuardThunk< 5, false, void,    int>),                                          "BfSound::stopInt" },
            { 13u, 0x3DE270u,         reinterpret_cast<const void*>(&soundGuardThunk< 6, false, void,    const void*>),                                  "BfSound::stopStr" },
            { 19u, kFn_BF2Sound_Open, reinterpret_cast<const void*>(&hookBfSoundOpen),                                                                    "BfSound::open" },
            { 29u, 0x3DE490u,         reinterpret_cast<const void*>(&soundGuardThunk< 8, false, void>),                                                  "BfSound::startTinnitus" },
            { 30u, 0x3DE4E0u,         reinterpret_cast<const void*>(&soundGuardThunk< 9, false, void>),                                                  "BfSound::stopTinnitus" },
            { 31u, 0x3DE520u,         reinterpret_cast<const void*>(&soundGuardThunk<10, false, void>),                                                  "BfSound::startManDown" },
            { 32u, 0x3DE570u,         reinterpret_cast<const void*>(&soundGuardThunk<11, false, void>),                                                  "BfSound::stopManDown" },
            { 34u, 0x3DE670u,         reinterpret_cast<const void*>(&soundGuardThunk<12, false, void>),                                                  "BfSound::startWind" },
            { 35u, 0x3DE690u,         reinterpret_cast<const void*>(&soundGuardThunk<13, false, void>),                                                  "BfSound::stopWind" },
            { 41u, 0x3DE7B0u,         reinterpret_cast<const void*>(&soundGuardThunk<14, false, void>),                                                  "BfSound::mute" },
            { 42u, 0x3DE7F0u,         reinterpret_cast<const void*>(&soundGuardThunk<15, false, void>),                                                  "BfSound::unmute" },
            { 43u, 0x3DE820u,         reinterpret_cast<const void*>(&soundGuardThunk<16, false, void,    int, float>),                                   "BfSound::setVolGroup" },
            { 45u, 0x3DE890u,         reinterpret_cast<const void*>(&soundGuardThunk<17, false, void,    int, uint8_t>),                                 "BfSound::setMuteState" },
            { 48u, 0x3DE8F0u,         reinterpret_cast<const void*>(&soundGuardThunk<18, false, uint8_t, const void*>),                                  "BfSound::loadMusic" },
            // Wave 2 (P1-2): remaining 11 BfSound mutator/raycast slots
            { 17u, 0x3DF980u,         reinterpret_cast<const void*>(&soundGuardThunk<19, false, void,    const void*>),                                  "BfSound::addSound" },
            { 18u, 0x3DFE40u,         reinterpret_cast<const void*>(&soundGuardThunk<20, false, void,    const void*, const void*, float, uint8_t>),     "BfSound::addMenuSound" },
            { 21u, 0x3DE310u,         reinterpret_cast<const void*>(&soundGuardThunk<21, false, void,    const void*>),                                  "BfSound::addTrigger" },
            { 22u, 0x3DE380u,         reinterpret_cast<const void*>(&soundGuardThunk<22, false, void,    void*>),                                        "BfSound::removeTrigger" },
            { 24u, 0x3DE3B0u,         reinterpret_cast<const void*>(&soundGuardThunk<23, false, void,    const void*, float>),                           "BfSound::setProperty" },
            { 26u, 0x3DE450u,         reinterpret_cast<const void*>(&soundGuardThunk<24, false, void,    const void*>),                                  "BfSound::setReverb" },
            { 27u, 0x3DF8D0u,         reinterpret_cast<const void*>(&soundGuardThunk<25, false, void,    const void*, float, float, float, float>),      "BfSound::tinnitusSetup" },
            { 33u, 0x3DE5B0u,         reinterpret_cast<const void*>(&soundGuardThunk<26, false, void,    const void*, float>),                           "BfSound::windSetup" },
            { 36u, 0x3DF060u,         reinterpret_cast<const void*>(&soundGuardThunk<27, false, uint8_t, const void*>),                                  "BfSound::isOutdoors" },
            { 47u, 0x3DE8B0u,         reinterpret_cast<const void*>(&soundGuardThunk<28, false, void,    const void*, float, float, float, float, float, float>), "BfSound::tweakTemplate" },
            { 49u, 0x3DE960u,         reinterpret_cast<const void*>(&soundGuardThunk<29, false, void>),                                                  "BfSound::setForceUpdate" },
        };
        for (size_t i = 0u; i < kNumSoundGuards; ++i) {
            const SoundGuardDesc& g = kSoundGuards[i];
            if (patchVtableSlotRva(sndVt, g.slot, exeBase, g.rva, g.thunk, &orig, logFn, g.name)) {
                g_origSoundGuards[i] = orig;
                ++soundGuardsOk;
            }
        }
        // P1-2: Guard BfSound::handleEvent (IEventListener slot 0).
        if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_BF2Sound_Event), 0u,
                               exeBase, kFn_BF2Sound_HandleEvent,
                               reinterpret_cast<const void*>(&hookBfSoundHandleEvent),
                               &orig, logFn, "BfSound::handleEvent")) {
            g_origSoundHandleEvent = reinterpret_cast<FnSoundHandleEvent>(orig);
            soundEventOk = 1;
        }
        // P0-2: Join g_soundLane before BF2HudManager::paint().
        if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_BF2HudManager),
                               static_cast<size_t>(kSlot_HudMgr_Paint),
                               exeBase, kFn_HudMgr_Paint,
                               reinterpret_cast<const void*>(&hookHudMgrPaint),
                               &orig, logFn, "HudMgr::paint")) {
            g_origHudMgrPaint = reinterpret_cast<FnHudMgrPaint>(orig);
            hudPaintOk = 1;
        }

        if (soundOk == 1) {
            void* origRoom = nullptr;
            if (patchRel32Call(exeBase + kCallSite_BF2Sound_CalcRoomRatio,
                               reinterpret_cast<uintptr_t>(exeBase + kFn_BF2Sound_CalcRoomRatio),
                               reinterpret_cast<const void*>(&hookBfSoundCalcRoomRatio),
                               &origRoom, logFn, "BfSound::calcRoomRatio")) {
                g_origCalcRoomRatio = reinterpret_cast<FnCalcRoomRatio>(origRoom);
                g_roomRatioHooked = true;
            }
            if (soundGuardsOk == static_cast<int>(kNumSoundGuards) && soundEventOk == 1 && hudPaintOk == 1) {
                g_soundLane.start(THREAD_PRIORITY_NORMAL, 150u);
            }
        }
    }

    // P2-1: Guard secondary Renderer::renderScene passes so neither lane stays unjoined across them.
    if (g_psmLane.active() || g_soundLane.active()) {
        auto* rendVt = reinterpret_cast<void**>(g_rendBase + kVtable_Renderer_Primary);
        if (patchVtableSlotRva(rendVt, static_cast<size_t>(kSlot_Renderer_RenderScene),
                               g_rendBase, kFn_Renderer_RenderScene,
                               reinterpret_cast<const void*>(&hookRendererRenderScene),
                               &orig, logFn, "Renderer::renderScene")) {
            g_origRendererRenderScene = reinterpret_cast<FnRendererRenderScene>(orig);
            renderSceneOk = 1;
        }
    }

    int objMgrOk = 0;
    if (exeBase && (g_psmLane.active() || g_soundLane.active())) {
        using namespace proffsets::exe;
        auto* omVtbl = reinterpret_cast<void**>(exeBase + kVtable_ObjectManager);
        using U = uint32_t;
        static const ObjMgrGuardDesc kObjMgrGuards[kNumObjMgrGuards] = {
            { static_cast<size_t>(kSlot_ObjMgr_Query3C),  kFn_ObjMgr_Query3C,  false, reinterpret_cast<const void*>(&objMgrGuardThunk< 0, void, U, U, U, U, U, U, U>),                "ObjMgr::q3C" },
            { static_cast<size_t>(kSlot_ObjMgr_GetFromGrid), kFn_ObjMgr_GetFromGrid, true, reinterpret_cast<const void*>(&objMgrGuardThunk< 1, void, U, U, U, U, U, U>),               "ObjMgr::q40" },
            { static_cast<size_t>(kSlot_ObjMgr_Query44),  kFn_ObjMgr_Query44,  false, reinterpret_cast<const void*>(&objMgrGuardThunk< 2, void, U, U, U, U>),                         "ObjMgr::q44" },
            { static_cast<size_t>(kSlot_ObjMgr_Query48),  kFn_ObjMgr_Query48,  false, reinterpret_cast<const void*>(&objMgrGuardThunk< 3, void, U, U>),                               "ObjMgr::q48" },
            { static_cast<size_t>(kSlot_ObjMgr_GetNoCollFromGrid), kFn_ObjMgr_GetNoCollFromGrid, true, reinterpret_cast<const void*>(&objMgrGuardThunk< 4, void, U, U, U, U, U, U>),   "ObjMgr::q4C" },
            { static_cast<size_t>(kSlot_ObjMgr_Query50),  kFn_ObjMgr_Query50,  false, reinterpret_cast<const void*>(&objMgrGuardThunk< 5, void, U, U, U, U>),                         "ObjMgr::q50" },
            { static_cast<size_t>(kSlot_ObjMgr_Query54),  kFn_ObjMgr_Query54,  false, reinterpret_cast<const void*>(&objMgrGuardThunk< 6, void, U, U, U, U>),                         "ObjMgr::q54" },
            { static_cast<size_t>(kSlot_ObjMgr_ClearGet), kFn_ObjMgr_ClearGet, false, reinterpret_cast<const void*>(&objMgrGuardThunk< 7, void>),                                     "ObjMgr::clearGet" },
            { static_cast<size_t>(kSlot_ObjMgr_Query5C),  kFn_ObjMgr_Query5C,  false, reinterpret_cast<const void*>(&objMgrGuardThunk< 8, void, U, U, U, U, U, U>),                   "ObjMgr::q5C" },
            { static_cast<size_t>(kSlot_ObjMgr_Query60),  kFn_ObjMgr_Query60,  false, reinterpret_cast<const void*>(&objMgrGuardThunk< 9, void, U, U, U, U>),                         "ObjMgr::q60" },
            { static_cast<size_t>(kSlot_ObjMgr_Query64),  kFn_ObjMgr_Query64,  false, reinterpret_cast<const void*>(&objMgrGuardThunk<10, void, U, U, U, U>),                         "ObjMgr::q64" },
            { static_cast<size_t>(kSlot_ObjMgr_TestRay),  kFn_ObjMgr_TestRay,  false, reinterpret_cast<const void*>(&objMgrGuardThunk<11, U, U, U, U, U, U, U, U, U, U, U, U, U>),     "ObjMgr::testRay" },
            { static_cast<size_t>(kSlot_ObjMgr_Query6C),  kFn_ObjMgr_Query6C,  false, reinterpret_cast<const void*>(&objMgrGuardThunk<12, U, U, U, U, U, U, U, U>),                   "ObjMgr::q6C" },
            { static_cast<size_t>(kSlot_ObjMgr_Query70),  kFn_ObjMgr_Query70,  false, reinterpret_cast<const void*>(&objMgrGuardThunk<13, U, U, U, U, U, U, U, U, U, U>),             "ObjMgr::q70" },
            { static_cast<size_t>(kSlot_ObjMgr_Query74),  kFn_ObjMgr_Query74,  false, reinterpret_cast<const void*>(&objMgrGuardThunk<14, U, U, U, U, U, U>),                         "ObjMgr::q74" },
            { static_cast<size_t>(kSlot_ObjMgr_Query78),  kFn_ObjMgr_Query78,  false, reinterpret_cast<const void*>(&objMgrGuardThunk<15, void, U, U, U, U, U, U, U>),                "ObjMgr::q78" },
            { static_cast<size_t>(kSlot_ObjMgr_Query7C),  kFn_ObjMgr_Query7C,  false, reinterpret_cast<const void*>(&objMgrGuardThunk<16, void, U, U, U, U, U, U>),                   "ObjMgr::q7C" },
            { static_cast<size_t>(kSlot_ObjMgr_Query80),  kFn_ObjMgr_Query80,  false, reinterpret_cast<const void*>(&objMgrGuardThunk<17, void, U, U, U, U, U, U, U>),                "ObjMgr::q80" },
            { static_cast<size_t>(kSlot_ObjMgr_Query84),  kFn_ObjMgr_Query84,  false, reinterpret_cast<const void*>(&objMgrGuardThunk<18, void, U, U, U, U, U, U>),                   "ObjMgr::q84" },
            { static_cast<size_t>(kSlot_ObjMgr_QueryAC),  kFn_ObjMgr_QueryAC,  false, reinterpret_cast<const void*>(&objMgrGuardThunk<19, void, U, U, U, U>),                         "ObjMgr::qAC" },
        };
        for (size_t i = 0u; i < kNumObjMgrGuards; ++i) {
            const ObjMgrGuardDesc& g = kObjMgrGuards[i];
            if (g.allowChain) {
                if (!isReadable(&omVtbl[g.slot], sizeof(void*)) || omVtbl[g.slot] == nullptr) {
                    continue;
                }
            }
            const uintptr_t expectedRva = g.allowChain ? 0u : g.rva;
            if (patchVtableSlotRva(omVtbl, g.slot, exeBase, expectedRva, g.thunk, &orig, logFn, g.name)) {
                g_origObjMgrGuards[i] = orig;
                ++objMgrOk;
            }
        }
    }

    int windMgrOk = 0;
    if (exeBase && g_psmLane.active()) {
        auto* windVtbl = reinterpret_cast<void**>(exeBase + kVtable_WindManager);
        if (patchVtableSlotRva(windVtbl, kSlot_WindMgr_GetWind, exeBase, kFn_WindMgr_GetWind,
                               reinterpret_cast<const void*>(&hookWindMgrGetWind), &orig, logFn, "WindMgr::getWind")) {
            g_origWindMgrGetWind = reinterpret_cast<FnWindMgrGetWind>(orig);
            ++windMgrOk;
        }
        if (patchVtableSlotRva(windVtbl, kSlot_WindMgr_AddAffector, exeBase, kFn_WindMgr_AddAffector,
                               reinterpret_cast<const void*>(&hookWindMgrAddAffector), &orig, logFn, "WindMgr::addAff")) {
            g_origWindMgrAddAffector = reinterpret_cast<FnWindMgrMutateAff>(orig);
            ++windMgrOk;
        }
        if (patchVtableSlotRva(windVtbl, kSlot_WindMgr_RemAffector, exeBase, kFn_WindMgr_RemAffector,
                               reinterpret_cast<const void*>(&hookWindMgrRemAffector), &orig, logFn, "WindMgr::remAff")) {
            g_origWindMgrRemAffector = reinterpret_cast<FnWindMgrMutateAff>(orig);
            ++windMgrOk;
        }
        if (windMgrOk == 3 && objMgrOk == static_cast<int>(kNumObjMgrGuards)) {
            g_psmDeferredJoinActive = true;
        }
    }

    const int psmTarget = patchPsmGuards ? 8 : 2;
    g_enabled = (psmOk == psmTarget) || (soundOk == 1);
    logFn("overlap hooks installed: psm=%d/%d reclass=%d/5 rvFar=%d/2 t1Res=%d/1 rScene=%d/1 (lane=%d defer=%d wind=%d/3) "
          "sound=%d/1 guards=%d/%u evt=%d/1 hudPaint=%d/1 (lane=%d) objMgr=%d/%u occEval=%d/1 oalDedup=%d",
          psmOk, psmTarget, psmReclassOk, rvFarOk, type1ResolveOk, renderSceneOk,
          g_psmLane.active() ? 1 : 0, g_psmDeferredJoinActive ? 1 : 0, windMgrOk,
          soundOk, soundGuardsOk, static_cast<unsigned>(kNumSoundGuards),
          soundEventOk, hudPaintOk, g_soundLane.active() ? 1 : 0,
          objMgrOk, static_cast<unsigned>(kNumObjMgrGuards),
          g_occEvalHooked ? 1 : 0, g_oalDedupHooked ? 1 : 0);
    return g_enabled || g_occEvalHooked || g_oalDedupHooked;
}

void setEnqueueBarrierActive(bool active) {
    g_enqueueBarrierActive = active;
}

void onEnqueueBeginOverlapHook() {
    if (!g_enabled) return;
    // When WindManager read-only getWind + dirty-owner pre-refresh + ObjectManager lock are active,
    // defer PSM join all the way to ParticleMgr::onPathDraw (eliminating the ~0.35-0.43 ms/f stall).
    if (!g_psmDeferredJoinActive) {
        joinPsmIfNeeded();
    }
}

void onEnqueuePostClassifyOverlapHook() {
    if (!g_enabled) return;
    if (!g_psmDeferredJoinActive) {
        joinPsmIfNeeded();
    }
    launchPendingSoundAsync();
}

void onEnqueueEndOverlapHook() {
    if (!g_enabled) return;
    if (!g_psmDeferredJoinActive) {
        joinPsmIfNeeded();
    }
    launchPendingSoundAsync();
}

void setRenderEndBarrierActive(bool active) {
    g_renderEndBarrierActive = active;
}

bool onRenderFrameEndOverlapHook() {
    if (!g_enabled) return false;
    // Always join PSM here too: if beginScene() failed (Alt-Tab / D3DERR_DEVICELOST),
    // ObjectDrawer::enqueue and ParticleMgr::onPathDraw were skipped for this frame.
    const int64_t psmWait = joinPsmIfNeeded();
    drainDeferredType1Descs();
    if (g_pendingSound.valid) {
        flushPendingSoundSync();
    }
    const int64_t sndWait = joinSoundIfNeeded();
    return (psmWait + sndWait) > (qpcFreq() / 2000); // > 500 us
}

void joinOverlapPsm() {
    if (!g_enabled) return;
    joinPsmIfNeeded();
}

void joinOverlapSound() {
    if (__builtin_expect(g_soundLane.isBusy(), 0)) {
        joinSoundIfNeeded();
    }
}

void resetOverlapCaches() {
    joinPsmIfNeeded();
    std::memset(g_deferredType1Descs, 0, sizeof(g_deferredType1Descs));
    g_deferredType1Count = 0u;
    g_pendingSound.valid = false;
    joinSoundIfNeeded();
    g_roomRatioCache = RoomRatioCache{};
    std::memset(g_occCache, 0, sizeof(g_occCache));
    g_sndEvalBudgetUsed = 0u;
    g_sndEvalLastTickQpc = 0;
    g_terrainHooked = false;
    g_hookedTerrainVtbl = nullptr;
    g_lastRejectedTerrainVtbl = nullptr;
    clearOalDedupCache();
}

void shutdownOverlapHooks() {
    g_enabled = false;
    g_psmLane.stop();
    g_soundLane.stop();
    g_psmSubmitted.store(false, std::memory_order_release);
    g_soundSubmitted.store(false, std::memory_order_release);
    g_asyncOverlapActive.store(0u, std::memory_order_release);
    g_psmWorkerTid.store(0u, std::memory_order_release);
    g_psmFarOverrideView = nullptr;
    g_deferredType1Count = 0u;
    g_pendingSound = SoundJobCtx{};
    shutdownOpenALDedupHooks();
}

void logOverlapStats(LogFn logFn) {
    if (!logFn || (!g_enabled && !g_occEvalHooked && !g_oalDedupHooked)) return;
    if (g_enabled) {
        const double toMs = 1000.0 / static_cast<double>(qpcFreq());
        const uint64_t psmWaits = g_statPsmJoinWaits.load(std::memory_order_relaxed);
        const int64_t  psmWaitTicks = g_ticksPsmJoinWait.load(std::memory_order_relaxed);
        const int64_t  psmMaxWaitTicks = g_maxTicksPsmJoinWait.load(std::memory_order_relaxed);
        const double psmAvgWorker = g_statPsmAsync
            ? (static_cast<double>(g_ticksPsmWorker.load(std::memory_order_relaxed)) * toMs / static_cast<double>(g_statPsmAsync)) : 0.0;
        const double psmMaxWorker = static_cast<double>(g_maxTicksPsmWorker.load(std::memory_order_relaxed)) * toMs;
        const double psmAvgWait   = psmWaits
            ? (static_cast<double>(psmWaitTicks) * toMs / static_cast<double>(psmWaits)) : 0.0;

        const uint64_t sndWaits = g_statSoundJoinWaits.load(std::memory_order_relaxed);
        const int64_t  sndWaitTicks = g_ticksSoundJoinWait.load(std::memory_order_relaxed);
        const int64_t  sndMaxWaitTicks = g_maxTicksSoundJoinWait.load(std::memory_order_relaxed);
        const double sndAvgWorker = g_statSoundAsync
            ? (static_cast<double>(g_ticksSoundWorker.load(std::memory_order_relaxed)) * toMs / static_cast<double>(g_statSoundAsync)) : 0.0;
        const double sndMaxWorker = static_cast<double>(g_maxTicksSoundWorker.load(std::memory_order_relaxed)) * toMs;
        const double sndAvgWait   = sndWaits
            ? (static_cast<double>(sndWaitTicks) * toMs / static_cast<double>(sndWaits)) : 0.0;

        logFn("overlap stats: psmAsync=%llu (defer=%d worker=%.3fms maxW=%.2fms wait=%.3fms/w maxWait=%.2fms waits=%llu) "
              "soundAsync=%llu sync=%llu (worker=%.3fms maxW=%.2fms wait=%.3fms/w maxWait=%.2fms waits=%llu "
              "omLockContend=%llu roomHook=%d(hit=%llu miss=%llu))",
              static_cast<unsigned long long>(g_statPsmAsync), g_psmDeferredJoinActive ? 1 : 0,
              psmAvgWorker, psmMaxWorker,
              psmAvgWait, static_cast<double>(psmMaxWaitTicks) * toMs,
              static_cast<unsigned long long>(psmWaits),
              static_cast<unsigned long long>(g_statSoundAsync),
              static_cast<unsigned long long>(g_statSoundSync),
              sndAvgWorker, sndMaxWorker,
              sndAvgWait, static_cast<double>(sndMaxWaitTicks) * toMs,
              static_cast<unsigned long long>(sndWaits),
              static_cast<unsigned long long>(g_statOmLockContend.load(std::memory_order_relaxed)),
              g_roomRatioHooked ? 1 : 0,
              static_cast<unsigned long long>(g_statRoomHit),
              static_cast<unsigned long long>(g_statRoomMiss));
    }
    if (g_occEvalHooked) {
        logFn("overlap occCache(hit=%llu miss=%llu retailSkip=%llu defer=%llu)",
              static_cast<unsigned long long>(g_statOccHit.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_statOccMiss.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_statOccRetailSkip.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_statOccBudgetDefer.load(std::memory_order_relaxed)));
    }
    if (g_oalDedupHooked) {
        logFn("overlap oalDedup(skip=%llu call=%llu eaxSkip=%llu eaxCall=%llu)",
              static_cast<unsigned long long>(g_statOalSkip.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_statOalCall.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_statEaxSkip.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_statEaxCall.load(std::memory_order_relaxed)));
    }
}

} // namespace propti
