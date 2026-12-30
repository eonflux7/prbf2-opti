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

using FnSoundUpdateDemo   = void (__attribute__((thiscall)) *)(void*, int, const Mat4*, const Vec3*, bool);
using FnCalcRoomRatio     = float (__attribute__((thiscall)) *)(void*, const Vec3*);
using FnBfSoundEvaluate   = float (__attribute__((thiscall)) *)(void*, void*, const Vec3*);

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
// Verified in retail PRBF2.exe (vtable 0x009202E0): all 6 return integer/bool in EAX/AL (never ST0).
using FnObjMgrQuery4  = uint32_t (__attribute__((thiscall)) *)(
    void*, uint32_t, uint32_t, uint32_t, uint32_t);
using FnObjMgrQuery5  = uint32_t (__attribute__((thiscall)) *)(
    void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
using FnObjMgrQuery7  = uint32_t (__attribute__((thiscall)) *)(
    void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
using FnObjMgrQuery9  = uint32_t (__attribute__((thiscall)) *)(
    void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
using FnObjMgrQuery12 = uint32_t (__attribute__((thiscall)) *)(
    void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t,
    uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);

bool g_enabled = false;
bool g_logEnabled = false;
uint8_t* g_exeBase = nullptr;
uint8_t* g_rendBase = nullptr;
LogFn g_logFn = nullptr;
AsyncLane g_psmLane;
AsyncLane g_soundLane;

FnPsmUpdate         g_origPsmUpdate = nullptr;
FnPsmOnPathDraw     g_origPsmOnPathDraw = nullptr;
FnPsmCreateInst     g_origPsmCreateInst = nullptr;
FnPsmRemoveInst     g_origPsmRemoveInst = nullptr;
FnPsmVoid           g_origPsmClearAll = nullptr;
FnPsmVoid           g_origPsmTogglePause = nullptr;
FnPsmApplySettings  g_origPsmApplySettings = nullptr;
FnPsmVoid           g_origPsmClearMeshList = nullptr;
FnPsmQueueReclass   g_origPsmQueueReclass = nullptr;

FnTerrainWorldBegin g_origTerrainWorldBegin = nullptr;
void** g_hookedTerrainVtbl = nullptr;
void** g_lastRejectedTerrainVtbl = nullptr;
bool g_terrainHooked = false;

FnSoundUpdateDemo   g_origSoundUpdateDemo = nullptr;
constexpr size_t    kNumSoundGuards = 19u;
void*               g_origSoundGuards[kNumSoundGuards] = {};
FnCalcRoomRatio     g_origCalcRoomRatio = nullptr;
bool                g_roomRatioHooked = false;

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
                          static_cast<int>(std::expf(dist * 0.01f + 1.0f)), 3, 15));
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

FnObjMgrQuery7      g_origObjMgrQuery3C = nullptr;
FnObjMgrQuery4      g_origObjMgrQuery64 = nullptr;
FnObjMgrQuery12     g_origObjMgrTestRay = nullptr;
FnObjMgrQuery7      g_origObjMgrQuery6C = nullptr;
FnObjMgrQuery9      g_origObjMgrQuery70 = nullptr;
FnObjMgrQuery5      g_origObjMgrQuery74 = nullptr;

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
    if (g_logEnabled) {
        const int64_t t0 = qpcNow();
        g_origPsmUpdate(job->self, job->dt);
        recordWorkerTicks(qpcNow() - t0, g_ticksPsmWorker, g_maxTicksPsmWorker);
    } else {
        g_origPsmUpdate(job->self, job->dt);
    }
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

inline int64_t joinLaneIfNeeded(AsyncLane& lane, std::atomic<uint64_t>& joinWaits,
                                std::atomic<int64_t>& ticksWait, std::atomic<int64_t>& maxTicksWait) {
    if (!lane.active() || lane.isSameThread()) return 0;
    if (!lane.isBusy()) return 0;
    const int64_t t0 = qpcNow();
    const int res = lane.join();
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
    return joinLaneIfNeeded(g_psmLane, g_statPsmJoinWaits,
                            g_ticksPsmJoinWait, g_maxTicksPsmJoinWait);
}

inline int64_t joinSoundIfNeeded() {
    return joinLaneIfNeeded(g_soundLane, g_statSoundJoinWaits,
                            g_ticksSoundJoinWait, g_maxTicksSoundJoinWait);
}

// Centralized lock for ObjectManager's non-thread-safe embedded scratch std::vector at [this+0x60].
// Serializes concurrent spatial queries across main thread, g_psmLane, and g_soundLane without
// stalling entire worker lanes or risking AB-BA deadlocks when g_psmLane & g_soundLane overlap.
struct ObjMgrScratchGuard {
    bool locked;
    ObjMgrScratchGuard() noexcept : locked(g_objMgrLockInit) {
        if (locked) {
            if (!TryEnterCriticalSection(&g_objMgrLock)) {
                if (g_logEnabled) {
                    g_statOmLockContend.fetch_add(1u, std::memory_order_relaxed);
                }
                EnterCriticalSection(&g_objMgrLock);
            }
        }
    }
    ~ObjMgrScratchGuard() noexcept {
        if (locked) {
            LeaveCriticalSection(&g_objMgrLock);
        }
    }
};

PR_HOOK_ALIGN uint32_t __attribute__((thiscall)) hookObjMgrQuery3C(
    void* self, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
    uint32_t a5, uint32_t a6, uint32_t a7) {
    ObjMgrScratchGuard guard;
    return g_origObjMgrQuery3C(self, a1, a2, a3, a4, a5, a6, a7);
}

PR_HOOK_ALIGN uint32_t __attribute__((thiscall)) hookObjMgrQuery64(
    void* self, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
    ObjMgrScratchGuard guard;
    return g_origObjMgrQuery64(self, a1, a2, a3, a4);
}

PR_HOOK_ALIGN uint32_t __attribute__((thiscall)) hookObjMgrTestRay(
    void* self, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
    uint32_t a5, uint32_t a6, uint32_t a7, uint32_t a8,
    uint32_t a9, uint32_t a10, uint32_t a11, uint32_t a12) {
    ObjMgrScratchGuard guard;
    return g_origObjMgrTestRay(self, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12);
}

PR_HOOK_ALIGN uint32_t __attribute__((thiscall)) hookObjMgrQuery6C(
    void* self, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
    uint32_t a5, uint32_t a6, uint32_t a7) {
    ObjMgrScratchGuard guard;
    return g_origObjMgrQuery6C(self, a1, a2, a3, a4, a5, a6, a7);
}

PR_HOOK_ALIGN uint32_t __attribute__((thiscall)) hookObjMgrQuery70(
    void* self, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
    uint32_t a5, uint32_t a6, uint32_t a7, uint32_t a8, uint32_t a9) {
    ObjMgrScratchGuard guard;
    return g_origObjMgrQuery70(self, a1, a2, a3, a4, a5, a6, a7, a8, a9);
}

PR_HOOK_ALIGN uint32_t __attribute__((thiscall)) hookObjMgrQuery74(
    void* self, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5) {
    ObjMgrScratchGuard guard;
    return g_origObjMgrQuery74(self, a1, a2, a3, a4, a5);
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
    if (!g_pendingSound.valid || g_stage2LaunchedThisFrame) return;
    joinSoundIfNeeded();
    g_activeSound = g_pendingSound;
    g_pendingSound.valid = false;
    g_stage2LaunchedThisFrame = true;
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
    // Always join any prior-frame g_soundLane before preRefreshDirtyEmitterOwners runs on main
    // thread (1-cycle acquire load when idle; safety barrier if geomStreamTick was skipped).
    joinSoundIfNeeded();
    // Only run PSM::update asynchronously when both ObjectDrawer::enqueue (or deferred WindMgr+Type3)
    // AND GeomStreamTick (end-of-renderFrame, covering beginScene failure / Alt-Tab early exits)
    // guarantee join barriers.
    if (g_psmLane.active() && g_enqueueBarrierActive && g_renderEndBarrierActive) {
        if (g_psmDeferredJoinActive) {
            preRefreshDirtyEmitterOwners(self);
        }
        g_psmJob.self = self;
        g_psmJob.dt = dt;
        g_psmLane.submit(&runPsmJob, &g_psmJob);
        ++g_statPsmAsync;
    } else {
        g_origPsmUpdate(self, dt);
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPsmOnPathDraw(void* self, bool firstPerson, bool secondPass) {
    // Stage 1 (ParticleMgr::update) must complete before particles draw.
    // Stage 2 (BfSound::update) does NOT need a join here: PSM::onPathDraw has zero
    // LightManager::gatherLightsForSphere calls, and any ObjectManager spatial query is
    // serialized by g_objMgrLock.
    joinPsmIfNeeded();
    g_origPsmOnPathDraw(self, firstPerson, secondPass);
}

PR_HOOK_ALIGN void* __attribute__((thiscall)) hookPsmCreateInstance(void* self, void* tmpl) {
    joinPsmIfNeeded();
    return g_origPsmCreateInst(self, tmpl);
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
// BfSound hooks (slot 5 only + mutator join guards; slot 6 update(int) stays on main thread!)
// ---------------------------------------------------------------------------

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundUpdateDemo(void* self, int steps, const Mat4* listener,
                                                   const Vec3* velocity, bool windActive) {
    // Belt-and-suspenders guard: if ever invoked from g_soundLane itself, run inline.
    if (g_soundLane.isSameThread()) {
        g_origSoundUpdateDemo(self, steps, listener, velocity, windActive);
        return;
    }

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
                logFn("overlap hooks installed: mt_overlap=0 occEval=%d/1", g_occEvalHooked ? 1 : 0);
            }
            return g_occEvalHooked;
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
        if (psmReclassOk == 5) {
            g_psmLane.start(THREAD_PRIORITY_NORMAL, 150u);
        }
    }

    int soundOk = 0;
    int soundGuardsOk = 0;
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
        // Guard BfSound mutator vtable slots so HUD/UI playSound, createSound, tinnitus/mandown,
        // wind, mute/volume, loadMusic, open, or ~BfSound always join g_soundLane first.
        static const SoundGuardDesc kSoundGuards[kNumSoundGuards] = {
            {  4u, 0x3E1520u,         reinterpret_cast<const void*>(&soundGuardThunk< 0, true,  void*,   uint32_t>),              "BfSound::dtor" },
            {  7u, 0x3DE130u,         reinterpret_cast<const void*>(&soundGuardThunk< 1, false, void*,   void*, void*>),          "BfSound::createSound" },
            {  8u, 0x3DE1B0u,         reinterpret_cast<const void*>(&soundGuardThunk< 2, false, void>),                           "BfSound::loadFiles" },
            { 10u, 0x3DE210u,         reinterpret_cast<const void*>(&soundGuardThunk< 3, false, void,    int>),                   "BfSound::playInt" },
            { 11u, 0x3DE250u,         reinterpret_cast<const void*>(&soundGuardThunk< 4, false, void,    const void*>),           "BfSound::playStr" },
            { 12u, 0x3DE230u,         reinterpret_cast<const void*>(&soundGuardThunk< 5, false, void,    int>),                   "BfSound::stopInt" },
            { 13u, 0x3DE270u,         reinterpret_cast<const void*>(&soundGuardThunk< 6, false, void,    const void*>),           "BfSound::stopStr" },
            { 19u, kFn_BF2Sound_Open, reinterpret_cast<const void*>(&soundGuardThunk< 7, true,  int,     int, const void*, int>), "BfSound::open" },
            { 29u, 0x3DE490u,         reinterpret_cast<const void*>(&soundGuardThunk< 8, false, void>),                           "BfSound::startTinnitus" },
            { 30u, 0x3DE4E0u,         reinterpret_cast<const void*>(&soundGuardThunk< 9, false, void>),                           "BfSound::stopTinnitus" },
            { 31u, 0x3DE520u,         reinterpret_cast<const void*>(&soundGuardThunk<10, false, void>),                           "BfSound::startManDown" },
            { 32u, 0x3DE570u,         reinterpret_cast<const void*>(&soundGuardThunk<11, false, void>),                           "BfSound::stopManDown" },
            { 34u, 0x3DE670u,         reinterpret_cast<const void*>(&soundGuardThunk<12, false, void>),                           "BfSound::startWind" },
            { 35u, 0x3DE690u,         reinterpret_cast<const void*>(&soundGuardThunk<13, false, void>),                           "BfSound::stopWind" },
            { 41u, 0x3DE7B0u,         reinterpret_cast<const void*>(&soundGuardThunk<14, false, void>),                           "BfSound::mute" },
            { 42u, 0x3DE7F0u,         reinterpret_cast<const void*>(&soundGuardThunk<15, false, void>),                           "BfSound::unmute" },
            { 43u, 0x3DE820u,         reinterpret_cast<const void*>(&soundGuardThunk<16, false, void,    int, float>),            "BfSound::setVolGroup" },
            { 45u, 0x3DE890u,         reinterpret_cast<const void*>(&soundGuardThunk<17, false, void,    int, uint8_t>),          "BfSound::setMuteState" },
            { 48u, 0x3DE8F0u,         reinterpret_cast<const void*>(&soundGuardThunk<18, false, uint8_t, const void*>),           "BfSound::loadMusic" },
        };
        for (size_t i = 0u; i < kNumSoundGuards; ++i) {
            const SoundGuardDesc& g = kSoundGuards[i];
            if (patchVtableSlotRva(sndVt, g.slot, exeBase, g.rva, g.thunk, &orig, logFn, g.name)) {
                g_origSoundGuards[i] = orig;
                ++soundGuardsOk;
            }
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
            if (soundGuardsOk == static_cast<int>(kNumSoundGuards)) {
                g_soundLane.start(THREAD_PRIORITY_NORMAL, 150u);
            }
        }
    }

    int objMgrOk = 0;
    if (exeBase && (g_psmLane.active() || g_soundLane.active())) {
        using namespace proffsets::exe;
        auto* omVtbl = reinterpret_cast<void**>(exeBase + kVtable_ObjectManager);
        if (patchVtableSlotRva(omVtbl, static_cast<size_t>(kSlot_ObjMgr_Query3C), exeBase, kFn_ObjMgr_Query3C,
                               reinterpret_cast<const void*>(&hookObjMgrQuery3C), &orig, logFn, "ObjMgr::q3C")) {
            g_origObjMgrQuery3C = reinterpret_cast<FnObjMgrQuery7>(orig);
            ++objMgrOk;
        }
        if (patchVtableSlotRva(omVtbl, static_cast<size_t>(kSlot_ObjMgr_Query64), exeBase, kFn_ObjMgr_Query64,
                               reinterpret_cast<const void*>(&hookObjMgrQuery64), &orig, logFn, "ObjMgr::q64")) {
            g_origObjMgrQuery64 = reinterpret_cast<FnObjMgrQuery4>(orig);
            ++objMgrOk;
        }
        if (patchVtableSlotRva(omVtbl, static_cast<size_t>(kSlot_ObjMgr_TestRay), exeBase, kFn_ObjMgr_TestRay,
                               reinterpret_cast<const void*>(&hookObjMgrTestRay), &orig, logFn, "ObjMgr::testRay")) {
            g_origObjMgrTestRay = reinterpret_cast<FnObjMgrQuery12>(orig);
            ++objMgrOk;
        }
        if (patchVtableSlotRva(omVtbl, static_cast<size_t>(kSlot_ObjMgr_Query6C), exeBase, kFn_ObjMgr_Query6C,
                               reinterpret_cast<const void*>(&hookObjMgrQuery6C), &orig, logFn, "ObjMgr::q6C")) {
            g_origObjMgrQuery6C = reinterpret_cast<FnObjMgrQuery7>(orig);
            ++objMgrOk;
        }
        if (patchVtableSlotRva(omVtbl, static_cast<size_t>(kSlot_ObjMgr_Query70), exeBase, kFn_ObjMgr_Query70,
                               reinterpret_cast<const void*>(&hookObjMgrQuery70), &orig, logFn, "ObjMgr::q70")) {
            g_origObjMgrQuery70 = reinterpret_cast<FnObjMgrQuery9>(orig);
            ++objMgrOk;
        }
        if (patchVtableSlotRva(omVtbl, static_cast<size_t>(kSlot_ObjMgr_Query74), exeBase, kFn_ObjMgr_Query74,
                               reinterpret_cast<const void*>(&hookObjMgrQuery74), &orig, logFn, "ObjMgr::q74")) {
            g_origObjMgrQuery74 = reinterpret_cast<FnObjMgrQuery5>(orig);
            ++objMgrOk;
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
        if (windMgrOk == 3 && objMgrOk == 6) {
            g_psmDeferredJoinActive = true;
        }
    }

    const int psmTarget = patchPsmGuards ? 8 : 2;
    g_enabled = (psmOk == psmTarget) || (soundOk == 1);
    logFn("overlap hooks installed: psm=%d/%d reclass=%d/5 (lane=%d defer=%d wind=%d/3) sound=%d/1 guards=%d/19 (lane=%d) objMgr=%d/6 occEval=%d/1",
          psmOk, psmTarget, psmReclassOk, g_psmLane.active() ? 1 : 0,
          g_psmDeferredJoinActive ? 1 : 0, windMgrOk, soundOk, soundGuardsOk,
          g_soundLane.active() ? 1 : 0, objMgrOk, g_occEvalHooked ? 1 : 0);
    return g_enabled || g_occEvalHooked;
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
    g_pendingSound.valid = false;
    joinSoundIfNeeded();
    g_roomRatioCache = RoomRatioCache{};
    std::memset(g_occCache, 0, sizeof(g_occCache));
    g_sndEvalBudgetUsed = 0u;
    g_sndEvalLastTickQpc = 0;
    g_terrainHooked = false;
    g_hookedTerrainVtbl = nullptr;
    g_lastRejectedTerrainVtbl = nullptr;
}

void shutdownOverlapHooks() {
    g_enabled = false;
    g_psmLane.stop();
    g_soundLane.stop();
    g_pendingSound = SoundJobCtx{};
}

void logOverlapStats(LogFn logFn) {
    if (!logFn || (!g_enabled && !g_occEvalHooked)) return;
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
}

} // namespace propti
