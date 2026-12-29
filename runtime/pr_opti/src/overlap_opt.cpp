#include "overlap_opt.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "pr_math_sse.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "timing.h"

namespace propti {

namespace {

// ---------------------------------------------------------------------------
// Dedicated low-latency single-job Win32 async lane (one per overlapped subsystem)
// ---------------------------------------------------------------------------

class AsyncLane {
public:
    using JobFn = void (*)(void* ctx);

    void start(int threadPriority = THREAD_PRIORITY_NORMAL, uint32_t spinUs = 150u) {
        if (thread_) return;
        const int64_t f = qpcFreq();
        if (spinUs == 0u) {
            spinTicks_ = 0;
            tscSpinTicks_ = 0;
            useTsc_ = false;
        } else {
            spinTicks_ = std::max<int64_t>(1, (f * static_cast<int64_t>(spinUs)) / 1000000);
            // Reuse process-wide calibrated TSC ticks/us; fall back to QPC if unavailable.
            const uint64_t tscPerUs = calibrateTscPerUs();
            if (tscPerUs > 1u) {
                tscSpinTicks_ = std::max<uint64_t>(1u, tscPerUs * static_cast<uint64_t>(spinUs));
                useTsc_ = true;
            } else {
                useTsc_ = false;
            }
        }
        stopFlag_.store(false, std::memory_order_relaxed);
        busy_.store(false, std::memory_order_relaxed);
        workerSleeping_.store(false, std::memory_order_relaxed);
        waiters_.store(0u, std::memory_order_relaxed);
        thread_ = CreateThread(nullptr, 0, &AsyncLane::threadEntry, this, 0, &tid_);
        if (thread_ && threadPriority != THREAD_PRIORITY_NORMAL) {
            SetThreadPriority(thread_, threadPriority);
        }
    }

    void stop() {
        if (!thread_) return;
        join();
        AcquireSRWLockExclusive(&lock_);
        stopFlag_.store(true, std::memory_order_seq_cst);
        ReleaseSRWLockExclusive(&lock_);
        WakeConditionVariable(&cvWork_);

        if (WaitForSingleObject(thread_, 5000) == WAIT_OBJECT_0) {
            CloseHandle(thread_);
            thread_ = nullptr;
            tid_ = 0;
        }
    }

    bool active() const { return thread_ != nullptr; }
    bool isBusy() const noexcept { return busy_.load(std::memory_order_acquire); }
    bool isSameThread() const noexcept { return GetCurrentThreadId() == tid_; }

    // Submit a job; caller guarantees previous job was already joined.
    void submit(JobFn fn, void* ctx) {
        if (!thread_) {
            fn(ctx);
            return;
        }
        fn_ = fn;
        ctx_ = ctx;
        busy_.store(true, std::memory_order_seq_cst);
        if (workerSleeping_.load(std::memory_order_seq_cst)) {
            AcquireSRWLockExclusive(&lock_);
            ReleaseSRWLockExclusive(&lock_);
            WakeConditionVariable(&cvWork_);
        }
    }

    // Block until in-flight job completes. Safe if called recursively from lane thread itself.
    // Returns: 1 if waited/joined, 0 if job was not busy, -1 if inactive or called from lane thread.
    int join() {
        if (!thread_ || GetCurrentThreadId() == tid_) return -1;
        if (!busy_.load(std::memory_order_acquire)) return 0;

        const uint64_t limit = useTsc_ ? tscSpinTicks_ : static_cast<uint64_t>(spinTicks_);
        if (limit > 0u &&
            spinWaitUntil([this]() noexcept { return !busy_.load(std::memory_order_acquire); },
                          useTsc_, limit)) {
            return 1;
        }

        AcquireSRWLockExclusive(&lock_);
        waiters_.fetch_add(1u, std::memory_order_seq_cst);
        while (busy_.load(std::memory_order_seq_cst)) {
            SleepConditionVariableSRW(&cvDone_, &lock_, INFINITE, 0);
        }
        waiters_.fetch_sub(1u, std::memory_order_release);
        ReleaseSRWLockExclusive(&lock_);
        return 1;
    }

private:
    PR_HOOK_ALIGN static DWORD WINAPI threadEntry(LPVOID raw) {
        static_cast<AsyncLane*>(raw)->run();
        return 0;
    }

    void run() {
        for (;;) {
            // AsyncLane jobs arrive once per frame/tick (~3-13ms apart): park immediately instead of
            // burning CPU cycles and contending with flushWorld on SMT siblings.
            if (!busy_.load(std::memory_order_acquire) && !stopFlag_.load(std::memory_order_acquire)) {
                AcquireSRWLockExclusive(&lock_);
                workerSleeping_.store(true, std::memory_order_seq_cst);
                while (!stopFlag_.load(std::memory_order_seq_cst) &&
                       !busy_.load(std::memory_order_seq_cst)) {
                    SleepConditionVariableSRW(&cvWork_, &lock_, INFINITE, 0);
                }
                workerSleeping_.store(false, std::memory_order_seq_cst);
                ReleaseSRWLockExclusive(&lock_);
            }
            if (stopFlag_.load(std::memory_order_acquire) && !busy_.load(std::memory_order_acquire)) {
                return;
            }

            JobFn fn = fn_;
            void* ctx = ctx_;
            if (fn) fn(ctx);

            busy_.store(false, std::memory_order_seq_cst);
            if (waiters_.load(std::memory_order_seq_cst) != 0u) {
                AcquireSRWLockExclusive(&lock_);
                ReleaseSRWLockExclusive(&lock_);
                WakeAllConditionVariable(&cvDone_);
            }
        }
    }

    // Cold lifecycle & calibration state
    HANDLE thread_ = nullptr;
    DWORD tid_ = 0;
    int64_t spinTicks_ = 1;
    uint64_t tscSpinTicks_ = 1;
    bool useTsc_ = false;

    // Hot job payload isolated from busy_ and sleep/wake state
    alignas(64) JobFn fn_ = nullptr;
    void* ctx_ = nullptr;

    // Hot completion/run flag
    alignas(64) std::atomic<bool> busy_{false};

    // Sleep/wake & shutdown state
    alignas(64) SRWLOCK lock_ = SRWLOCK_INIT;
    CONDITION_VARIABLE cvWork_ = CONDITION_VARIABLE_INIT;
    CONDITION_VARIABLE cvDone_ = CONDITION_VARIABLE_INIT;
    std::atomic<bool> stopFlag_{false};
    std::atomic<bool> workerSleeping_{false};
    std::atomic<uint32_t> waiters_{0};
};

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
using FnSoundDtor         = void* (__attribute__((thiscall)) *)(void*, uint32_t);
using FnSoundCreate       = void* (__attribute__((thiscall)) *)(void*, void*, void*);
using FnSoundVoid         = void (__attribute__((thiscall)) *)(void*);
using FnSoundPtrArg       = void (__attribute__((thiscall)) *)(void*, const void*);
using FnSoundIntArg       = void (__attribute__((thiscall)) *)(void*, int);
using FnSoundIntFloatArg  = void (__attribute__((thiscall)) *)(void*, int, float);
using FnSoundIntBoolArg   = void (__attribute__((thiscall)) *)(void*, int, uint8_t);
using FnSoundBoolPtrArg   = uint8_t (__attribute__((thiscall)) *)(void*, const void*);
using FnSoundOpen         = int (__attribute__((thiscall)) *)(void*, int, const void*, int);
using FnCalcRoomRatio     = float (__attribute__((thiscall)) *)(void*, const Vec3*);
using FnBfSoundEvaluate   = float (__attribute__((thiscall)) *)(void*, void*, const Vec3*);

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
FnSoundDtor         g_origSoundDtor = nullptr;
FnSoundCreate       g_origSoundCreate = nullptr;
FnSoundVoid         g_origSoundLoadFiles = nullptr;
FnSoundIntArg       g_origSoundPlayInt = nullptr;
FnSoundPtrArg       g_origSoundPlayStr = nullptr;
FnSoundIntArg       g_origSoundStopInt = nullptr;
FnSoundPtrArg       g_origSoundStopStr = nullptr;
FnSoundOpen         g_origSoundOpen = nullptr;
FnSoundVoid         g_origSoundStartTinnitus = nullptr;
FnSoundVoid         g_origSoundStopTinnitus = nullptr;
FnSoundVoid         g_origSoundStartManDown = nullptr;
FnSoundVoid         g_origSoundStopManDown = nullptr;
FnSoundVoid         g_origSoundStartWind = nullptr;
FnSoundVoid         g_origSoundStopWind = nullptr;
FnSoundVoid         g_origSoundMute = nullptr;
FnSoundVoid         g_origSoundUnmute = nullptr;
FnSoundIntFloatArg  g_origSoundSetVolGroup = nullptr;
FnSoundIntBoolArg   g_origSoundSetMuteState = nullptr;
FnSoundBoolPtrArg   g_origSoundLoadMusic = nullptr;
FnCalcRoomRatio     g_origCalcRoomRatio = nullptr;
bool                g_roomRatioHooked = false;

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

constexpr uint32_t kOccCacheSets = 256u; // 2-way set-associative => 512 entries (8 KB)
constexpr uint32_t kOccCacheWays = 2u;
constexpr uint32_t kOccCacheTtlTicks = 6u;     // ~200 ms at 30 Hz
constexpr uint32_t kMaxFreshEvalsPerTick = 12u;

struct OccCacheEntry {
    uint64_t key;
    uint32_t tick;
    float    obstruction;
};

OccCacheEntry g_occCache[kOccCacheSets][kOccCacheWays] = {};
uint32_t g_sndEvalTick = 1u;
uint32_t g_sndEvalBudgetUsed = 0u;
int64_t  g_sndEvalLastTickQpc = 0;
int64_t  g_sndEvalAutoRollQpc = 0;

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
    ++g_sndEvalTick;
    if (g_sndEvalTick == 0u) {
        // Wrap safety: invalidate entries rather than colliding with tick 0 sentinel.
        std::memset(g_occCache, 0, sizeof(g_occCache));
        g_sndEvalTick = 1u;
    }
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

    uint32_t ud = 0u;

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

    // Automatic QPC tick rollover ONLY when BfSound::updateDemo hook isn't driving ticks (mtOverlap=0).
    if (!g_enabled) {
        const int64_t now = qpcNow();
        if (g_sndEvalLastTickQpc == 0 || (now - g_sndEvalLastTickQpc) >= g_sndEvalAutoRollQpc) {
            bumpSoundEvalTick(now);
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
        if (set[w].tick != 0u &&
            (g_sndEvalTick - set[w].tick) <= kOccCacheTtlTicks &&
            set[w].key == key) {
            g_statOccHit.fetch_add(1u, std::memory_order_relaxed);
            const float occ = set[w].obstruction;
            if (retailCacheOn) {
                const uint32_t occU16 = static_cast<uint32_t>(std::clamp(occ, 0.0f, 1.0f) * 65535.0f);
                using FnSetUserData = void(__attribute__((thiscall)) *)(void*, int, uint32_t);
                reinterpret_cast<FnSetUserData>(sndVtbl[0x64 / 4])(sound, 2, (3u << 16) | (occU16 & 0xFFFFu));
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
            if (set[w].tick != 0u && set[w].key == key) {
                g_statOccBudgetDefer.fetch_add(1u, std::memory_order_relaxed);
                return set[w].obstruction;
            }
        }
        const float occ = g_origBfSoundEvaluate(selfPlus0x10, sound, argPos);
        uint32_t victim = 0u;
        if (set[0].tick != 0u && (set[1].tick == 0u || set[1].tick < set[0].tick)) {
            victim = 1u;
        }
        set[victim].key = key;
        set[victim].tick = g_sndEvalTick;
        set[victim].obstruction = occ;
        return occ;
    }

    ++g_sndEvalBudgetUsed;
    const float occ = g_origBfSoundEvaluate(selfPlus0x10, sound, argPos);

    uint32_t victim = 0u;
    if (set[0].tick != 0u && (set[1].tick == 0u || set[1].tick < set[0].tick)) {
        victim = 1u;
    }
    set[victim].key = key;
    set[victim].tick = g_sndEvalTick;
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
    bool isDemo = false;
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
uint64_t g_statSoundDrawBypass = 0;
uint64_t g_statSoundDrawJoin = 0;
std::atomic<uint64_t> g_statOmSoundJoins{0};
std::atomic<uint64_t> g_statOmPsmJoins{0};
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

// Centralized barrier for ObjectManager's non-thread-safe embedded scratch std::vector at [this+0x60].
// Prevents any main-thread spatial query (LightManager::gatherLightsForSphere, RendDX9 height/LOS
// probes, ParticleMgr, etc.) from racing with g_soundLane's BF2Audio occlusion raycasts (PRBF2.exe
// 0x007DF5F7) or g_psmLane's particle queries. Lane worker threads pass through via isSameThread().
inline void guardObjectManagerScratch() noexcept {
    if (__builtin_expect(g_soundLane.isBusy(), 0)) {
        if (!g_soundLane.isSameThread()) {
            if (joinSoundIfNeeded() > 0 && g_logEnabled) {
                g_statOmSoundJoins.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    }
    if (__builtin_expect(g_psmLane.isBusy(), 0)) {
        if (!g_psmLane.isSameThread()) {
            if (joinPsmIfNeeded() > 0 && g_logEnabled) {
                g_statOmPsmJoins.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    }
}

PR_HOOK_ALIGN uint32_t __attribute__((thiscall)) hookObjMgrQuery3C(
    void* self, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
    uint32_t a5, uint32_t a6, uint32_t a7) {
    guardObjectManagerScratch();
    return g_origObjMgrQuery3C(self, a1, a2, a3, a4, a5, a6, a7);
}

PR_HOOK_ALIGN uint32_t __attribute__((thiscall)) hookObjMgrQuery64(
    void* self, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
    guardObjectManagerScratch();
    return g_origObjMgrQuery64(self, a1, a2, a3, a4);
}

PR_HOOK_ALIGN uint32_t __attribute__((thiscall)) hookObjMgrTestRay(
    void* self, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
    uint32_t a5, uint32_t a6, uint32_t a7, uint32_t a8,
    uint32_t a9, uint32_t a10, uint32_t a11, uint32_t a12) {
    guardObjectManagerScratch();
    return g_origObjMgrTestRay(self, a1, a2, a3, a4, a5, a6, a7, a8, a9, a10, a11, a12);
}

PR_HOOK_ALIGN uint32_t __attribute__((thiscall)) hookObjMgrQuery6C(
    void* self, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
    uint32_t a5, uint32_t a6, uint32_t a7) {
    guardObjectManagerScratch();
    return g_origObjMgrQuery6C(self, a1, a2, a3, a4, a5, a6, a7);
}

PR_HOOK_ALIGN uint32_t __attribute__((thiscall)) hookObjMgrQuery70(
    void* self, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4,
    uint32_t a5, uint32_t a6, uint32_t a7, uint32_t a8, uint32_t a9) {
    guardObjectManagerScratch();
    return g_origObjMgrQuery70(self, a1, a2, a3, a4, a5, a6, a7, a8, a9);
}

PR_HOOK_ALIGN uint32_t __attribute__((thiscall)) hookObjMgrQuery74(
    void* self, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5) {
    guardObjectManagerScratch();
    return g_origObjMgrQuery74(self, a1, a2, a3, a4, a5);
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
    // Safety fallback when mt_enqueue=0: ensures PSM is joined and BfSound::update is launched
    // right after Terrain::worldBegin (when mt_enqueue=1, PSM was already joined at enqueue begin
    // and sound was already launched at enqueue end, so both calls here are O(1) no-ops).
    g_origTerrainWorldBegin(self);
    if (!g_enabled) return;
    joinPsmIfNeeded();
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
    // Enforce strict mutual exclusion between g_psmLane and g_soundLane (prevents AB-BA deadlocks).
    joinSoundIfNeeded();
    // Only run PSM::update asynchronously when both ObjectDrawer::enqueue (pre-enqueue) AND
    // GeomStreamTick (end-of-renderFrame, covering beginScene failure / Alt-Tab early exits)
    // guarantee join barriers.
    if (g_psmLane.active() && g_enqueueBarrierActive && g_renderEndBarrierActive) {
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
    joinPsmIfNeeded();
    // Stage 2 (BfSound::update) only needs to complete before ParticleMgr::draw when
    // LightManager::visibleLights (+0x1D0) is non-empty. Retail gatherLightsForSphere
    // (RendDX9+0x0F3FF0) exits immediately when [mgr+0x1D4] == [mgr+0x1D8] with zero
    // CollisionManager/ObjectManager+0x60 raycasts.
    bool needSoundJoin = true;
    if (g_rendBase) {
        const auto* mgr = *reinterpret_cast<const uint8_t* const*>(
            g_rendBase + proffsets::renddx9::kGlobal_LightManager);
        if (mgr) {
            const auto* first = *reinterpret_cast<void* const* const*>(mgr + 0x1D4);
            const auto* last  = *reinterpret_cast<void* const* const*>(mgr + 0x1D8);
            if (first == last) {
                needSoundJoin = false;
            }
        }
    }
    if (needSoundJoin) {
        if (g_logEnabled) ++g_statSoundDrawJoin;
        joinSoundIfNeeded();
    } else if (g_logEnabled) {
        ++g_statSoundDrawBypass;
    }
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
        g_pendingSound.isDemo = true;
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

PR_HOOK_ALIGN void* __attribute__((thiscall)) hookSoundDtor(void* self, uint32_t flags) {
    joinSoundIfNeeded();
    g_pendingSound.valid = false;
    return g_origSoundDtor(self, flags);
}

PR_HOOK_ALIGN void* __attribute__((thiscall)) hookSoundCreate(void* self, void* tmpl, void* obj) {
    joinSoundIfNeeded();
    return g_origSoundCreate(self, tmpl, obj);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundLoadFiles(void* self) {
    joinSoundIfNeeded();
    g_origSoundLoadFiles(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundPlayInt(void* self, int id) {
    joinSoundIfNeeded();
    g_origSoundPlayInt(self, id);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundPlayStr(void* self, const void* str) {
    joinSoundIfNeeded();
    g_origSoundPlayStr(self, str);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundStopInt(void* self, int id) {
    joinSoundIfNeeded();
    g_origSoundStopInt(self, id);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundStopStr(void* self, const void* str) {
    joinSoundIfNeeded();
    g_origSoundStopStr(self, str);
}

PR_HOOK_ALIGN int __attribute__((thiscall)) hookSoundOpen(void* self, int quality, const void* prov, int maxVoices) {
    joinSoundIfNeeded();
    g_pendingSound.valid = false;
    return g_origSoundOpen(self, quality, prov, maxVoices);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundStartTinnitus(void* self) {
    joinSoundIfNeeded();
    g_origSoundStartTinnitus(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundStopTinnitus(void* self) {
    joinSoundIfNeeded();
    g_origSoundStopTinnitus(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundStartManDown(void* self) {
    joinSoundIfNeeded();
    g_origSoundStartManDown(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundStopManDown(void* self) {
    joinSoundIfNeeded();
    g_origSoundStopManDown(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundStartWind(void* self) {
    joinSoundIfNeeded();
    g_origSoundStartWind(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundStopWind(void* self) {
    joinSoundIfNeeded();
    g_origSoundStopWind(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundMute(void* self) {
    joinSoundIfNeeded();
    g_origSoundMute(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundUnmute(void* self) {
    joinSoundIfNeeded();
    g_origSoundUnmute(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundSetVolGroup(void* self, int grp, float vol) {
    joinSoundIfNeeded();
    g_origSoundSetVolGroup(self, grp, vol);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoundSetMuteState(void* self, int state, uint8_t muted) {
    joinSoundIfNeeded();
    g_origSoundSetMuteState(self, state, muted);
}

PR_HOOK_ALIGN uint8_t __attribute__((thiscall)) hookSoundLoadMusic(void* self, const void* str) {
    joinSoundIfNeeded();
    return g_origSoundLoadMusic(self, str);
}

} // namespace

bool installOverlapHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LogFn logFn) {
    const bool wantOverlap = cfg.mtOverlap && (rendMod != nullptr);
    const bool wantOccCache = cfg.optSoundObstructionCache && (exeMod != nullptr);
    if (!wantOverlap && !wantOccCache) return false;

    g_logEnabled = cfg.logEnabled;
    const int64_t freq = qpcFreq();
    g_sndEvalAutoRollQpc = std::max<int64_t>(1, (freq * 25) / 1000);
    g_exeBase = reinterpret_cast<uint8_t*>(exeMod);
    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_logFn = logFn;
    uint8_t* exeBase = g_exeBase;
    g_roomRatioHooked = false;
    g_origCalcRoomRatio = nullptr;
    g_roomRatioCache = RoomRatioCache{};
    g_occEvalHooked = false;
    g_origBfSoundEvaluate = nullptr;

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
            g_sndEvalTick = 1u;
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
        if (patchVtableSlotRva(sndVt, 4u, exeBase, 0x3E1520u, reinterpret_cast<const void*>(&hookSoundDtor),
                               &orig, logFn, "BfSound::dtor")) { g_origSoundDtor = reinterpret_cast<FnSoundDtor>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 7u, exeBase, 0x3DE130u, reinterpret_cast<const void*>(&hookSoundCreate),
                               &orig, logFn, "BfSound::createSound")) { g_origSoundCreate = reinterpret_cast<FnSoundCreate>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 8u, exeBase, 0x3DE1B0u, reinterpret_cast<const void*>(&hookSoundLoadFiles),
                               &orig, logFn, "BfSound::loadFiles")) { g_origSoundLoadFiles = reinterpret_cast<FnSoundVoid>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 10u, exeBase, 0x3DE210u, reinterpret_cast<const void*>(&hookSoundPlayInt),
                               &orig, logFn, "BfSound::playInt")) { g_origSoundPlayInt = reinterpret_cast<FnSoundIntArg>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 11u, exeBase, 0x3DE250u, reinterpret_cast<const void*>(&hookSoundPlayStr),
                               &orig, logFn, "BfSound::playStr")) { g_origSoundPlayStr = reinterpret_cast<FnSoundPtrArg>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 12u, exeBase, 0x3DE230u, reinterpret_cast<const void*>(&hookSoundStopInt),
                               &orig, logFn, "BfSound::stopInt")) { g_origSoundStopInt = reinterpret_cast<FnSoundIntArg>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 13u, exeBase, 0x3DE270u, reinterpret_cast<const void*>(&hookSoundStopStr),
                               &orig, logFn, "BfSound::stopStr")) { g_origSoundStopStr = reinterpret_cast<FnSoundPtrArg>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 19u, exeBase, kFn_BF2Sound_Open, reinterpret_cast<const void*>(&hookSoundOpen),
                               &orig, logFn, "BfSound::open")) { g_origSoundOpen = reinterpret_cast<FnSoundOpen>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 29u, exeBase, 0x3DE490u, reinterpret_cast<const void*>(&hookSoundStartTinnitus),
                               &orig, logFn, "BfSound::startTinnitus")) { g_origSoundStartTinnitus = reinterpret_cast<FnSoundVoid>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 30u, exeBase, 0x3DE4E0u, reinterpret_cast<const void*>(&hookSoundStopTinnitus),
                               &orig, logFn, "BfSound::stopTinnitus")) { g_origSoundStopTinnitus = reinterpret_cast<FnSoundVoid>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 31u, exeBase, 0x3DE520u, reinterpret_cast<const void*>(&hookSoundStartManDown),
                               &orig, logFn, "BfSound::startManDown")) { g_origSoundStartManDown = reinterpret_cast<FnSoundVoid>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 32u, exeBase, 0x3DE570u, reinterpret_cast<const void*>(&hookSoundStopManDown),
                               &orig, logFn, "BfSound::stopManDown")) { g_origSoundStopManDown = reinterpret_cast<FnSoundVoid>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 34u, exeBase, 0x3DE670u, reinterpret_cast<const void*>(&hookSoundStartWind),
                               &orig, logFn, "BfSound::startWind")) { g_origSoundStartWind = reinterpret_cast<FnSoundVoid>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 35u, exeBase, 0x3DE690u, reinterpret_cast<const void*>(&hookSoundStopWind),
                               &orig, logFn, "BfSound::stopWind")) { g_origSoundStopWind = reinterpret_cast<FnSoundVoid>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 41u, exeBase, 0x3DE7B0u, reinterpret_cast<const void*>(&hookSoundMute),
                               &orig, logFn, "BfSound::mute")) { g_origSoundMute = reinterpret_cast<FnSoundVoid>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 42u, exeBase, 0x3DE7F0u, reinterpret_cast<const void*>(&hookSoundUnmute),
                               &orig, logFn, "BfSound::unmute")) { g_origSoundUnmute = reinterpret_cast<FnSoundVoid>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 43u, exeBase, 0x3DE820u, reinterpret_cast<const void*>(&hookSoundSetVolGroup),
                               &orig, logFn, "BfSound::setVolGroup")) { g_origSoundSetVolGroup = reinterpret_cast<FnSoundIntFloatArg>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 45u, exeBase, 0x3DE890u, reinterpret_cast<const void*>(&hookSoundSetMuteState),
                               &orig, logFn, "BfSound::setMuteState")) { g_origSoundSetMuteState = reinterpret_cast<FnSoundIntBoolArg>(orig); ++soundGuardsOk; }
        if (patchVtableSlotRva(sndVt, 48u, exeBase, 0x3DE8F0u, reinterpret_cast<const void*>(&hookSoundLoadMusic),
                               &orig, logFn, "BfSound::loadMusic")) { g_origSoundLoadMusic = reinterpret_cast<FnSoundBoolPtrArg>(orig); ++soundGuardsOk; }

        if (soundOk == 1) {
            void* origRoom = nullptr;
            if (patchRel32Call(exeBase + kCallSite_BF2Sound_CalcRoomRatio,
                               reinterpret_cast<uintptr_t>(exeBase + kFn_BF2Sound_CalcRoomRatio),
                               reinterpret_cast<const void*>(&hookBfSoundCalcRoomRatio),
                               &origRoom, logFn, "BfSound::calcRoomRatio")) {
                g_origCalcRoomRatio = reinterpret_cast<FnCalcRoomRatio>(origRoom);
                g_roomRatioHooked = true;
            }
            if (soundGuardsOk == 19) {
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

    const int psmTarget = patchPsmGuards ? 8 : 2;
    g_enabled = (psmOk == psmTarget) || (soundOk == 1);
    logFn("overlap hooks installed: psm=%d/%d reclass=%d/5 (lane=%d) sound=%d/1 guards=%d/19 (lane=%d) objMgr=%d/6 occEval=%d/1",
          psmOk, psmTarget, psmReclassOk, g_psmLane.active() ? 1 : 0, soundOk, soundGuardsOk,
          g_soundLane.active() ? 1 : 0, objMgrOk, g_occEvalHooked ? 1 : 0);
    return g_enabled || g_occEvalHooked;
}

void setEnqueueBarrierActive(bool active) {
    g_enqueueBarrierActive = active;
}

void onEnqueueBeginOverlapHook() {
    if (!g_enabled) return;
    // Strictly join Stage 1 (ParticleMgr::update) before ObjectDrawer::enqueue runs
    // SkinnedMesh/BundledMesh height probes (ObjectManager+0x60 scratch std::vector),
    // walks WindManager::m_windAffectors, or snapshots LightManager::visibleLights.
    joinPsmIfNeeded();
}

void onEnqueueEndOverlapHook() {
    if (!g_enabled) return;
    // Stage 1 (ParticleMgr::update) was already joined at enqueue begin; launch Stage 2
    // (BfSound::update) immediately so it overlaps Terrain::worldBegin + OverGrowth + flushWorld.
    joinPsmIfNeeded();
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
    g_sndEvalTick = 1u;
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

        logFn("overlap stats: psmAsync=%llu (worker=%.3fms maxW=%.2fms wait=%.3fms/w maxWait=%.2fms waits=%llu) "
              "soundAsync=%llu sync=%llu (worker=%.3fms maxW=%.2fms wait=%.3fms/w maxWait=%.2fms waits=%llu "
              "drawBypass=%llu drawJoin=%llu omJoin[snd=%llu psm=%llu] roomHook=%d(hit=%llu miss=%llu))",
              static_cast<unsigned long long>(g_statPsmAsync), psmAvgWorker, psmMaxWorker,
              psmAvgWait, static_cast<double>(psmMaxWaitTicks) * toMs,
              static_cast<unsigned long long>(psmWaits),
              static_cast<unsigned long long>(g_statSoundAsync),
              static_cast<unsigned long long>(g_statSoundSync),
              sndAvgWorker, sndMaxWorker,
              sndAvgWait, static_cast<double>(sndMaxWaitTicks) * toMs,
              static_cast<unsigned long long>(sndWaits),
              static_cast<unsigned long long>(g_statSoundDrawBypass),
              static_cast<unsigned long long>(g_statSoundDrawJoin),
              static_cast<unsigned long long>(g_statOmSoundJoins.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_statOmPsmJoins.load(std::memory_order_relaxed)),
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
