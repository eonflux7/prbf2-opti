#include "overlap_opt.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>

#include "pr_offsets.h"

namespace propti {

namespace {

struct Vec3 {
    float x, y, z;
};

struct Mat4 {
    float m[16];
};

// ---------------------------------------------------------------------------
// Dedicated low-latency single-job Win32 async lane (one per overlapped subsystem)
// ---------------------------------------------------------------------------

class AsyncLane {
public:
    using JobFn = void (*)(void* ctx);

    void start(int threadPriority = THREAD_PRIORITY_NORMAL) {
        if (thread_) return;
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        const int64_t f = (freq.QuadPart > 0) ? freq.QuadPart : 1000000;
        // Brief ~35us main-thread join spin avoids kernel sleep when an async job is nearly done.
        spinTicks_ = std::max<int64_t>(1, f / 28000);
        // Calibrate TSC ticks once over ~1ms; fall back to QPC if TSC delta is zero or invalid.
        const int64_t qpcTarget = std::max<int64_t>(1, f / 1000);
        const int64_t q0 = qpcNowLocal();
        const uint64_t t0 = rdtscNowLocal();
        int64_t q1 = q0;
        do {
            _mm_pause();
            q1 = qpcNowLocal();
        } while ((q1 - q0) < qpcTarget);
        const uint64_t t1 = rdtscNowLocal();
        const int64_t dq = q1 - q0;
        const uint64_t dt = (t1 > t0) ? (t1 - t0) : 0;
        if (dq > 0 && dt > 0) {
            const double ticksPerSec =
                static_cast<double>(dt) * (static_cast<double>(f) / static_cast<double>(dq));
            tscSpinTicks_ = std::max<uint64_t>(1, static_cast<uint64_t>(ticksPerSec / 28000.0));
            useTsc_ = true;
        } else {
            useTsc_ = false;
        }
        stopFlag_.store(false, std::memory_order_relaxed);
        busy_.store(false, std::memory_order_relaxed);
        workerSleeping_.store(false, std::memory_order_relaxed);
        mainWaiting_.store(false, std::memory_order_relaxed);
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

        WaitForSingleObject(thread_, 5000);
        CloseHandle(thread_);
        thread_ = nullptr;
        tid_ = 0;
    }

    bool active() const { return thread_ != nullptr; }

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

        const uint64_t start = useTsc_ ? rdtscNowLocal() : static_cast<uint64_t>(qpcNowLocal());
        const uint64_t limit = useTsc_ ? tscSpinTicks_ : static_cast<uint64_t>(spinTicks_);
        while (busy_.load(std::memory_order_acquire)) {
            for (int p = 0; p < 64; ++p) {
                _mm_pause();
                if ((p & 15) == 15 && !busy_.load(std::memory_order_acquire)) break;
            }
            if (!busy_.load(std::memory_order_acquire)) break;
            const uint64_t now = useTsc_ ? rdtscNowLocal() : static_cast<uint64_t>(qpcNowLocal());
            if ((now - start) >= limit) break;
        }
        if (!busy_.load(std::memory_order_acquire)) return 1;

        AcquireSRWLockExclusive(&lock_);
        mainWaiting_.store(true, std::memory_order_seq_cst);
        while (busy_.load(std::memory_order_seq_cst)) {
            SleepConditionVariableSRW(&cvDone_, &lock_, INFINITE, 0);
        }
        mainWaiting_.store(false, std::memory_order_release);
        ReleaseSRWLockExclusive(&lock_);
        return 1;
    }

private:
    static inline int64_t qpcNowLocal() {
        LARGE_INTEGER li{};
        QueryPerformanceCounter(&li);
        return li.QuadPart;
    }

    static inline uint64_t rdtscNowLocal() {
        return __builtin_ia32_rdtsc();
    }

    static DWORD WINAPI threadEntry(LPVOID raw) {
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
            if (mainWaiting_.load(std::memory_order_seq_cst)) {
                AcquireSRWLockExclusive(&lock_);
                ReleaseSRWLockExclusive(&lock_);
                WakeConditionVariable(&cvDone_);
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
    std::atomic<bool> mainWaiting_{false};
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
using FnTerrainWorldBegin = void (__attribute__((thiscall)) *)(void*);

using FnSoundUpdateDemo   = void (__attribute__((thiscall)) *)(void*, int, const Mat4*, const Vec3*, bool);
using FnSoundUpdateLive   = void (__attribute__((thiscall)) *)(void*, int);

bool g_enabled = false;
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

FnTerrainWorldBegin g_origTerrainWorldBegin = nullptr;
void** g_hookedTerrainVtbl = nullptr;
void** g_lastRejectedTerrainVtbl = nullptr;
bool g_terrainHooked = false;

FnSoundUpdateDemo   g_origSoundUpdateDemo = nullptr;
FnSoundUpdateLive   g_origSoundUpdateLive = nullptr;

struct PsmJobCtx {
    void* self;
    float dt;
};
PsmJobCtx g_psmJob{};
bool g_psmInFlight = false;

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
bool g_soundInFlight = false;

uint64_t g_renderFrameSeq = 0;
uint64_t g_lastSoundFrameSeq = 0;
bool g_stage2LaunchedThisFrame = false;
bool g_renderEndBarrierActive = false;

// Telemetry
int64_t g_qpcFreq = 1;
uint64_t g_statPsmAsync = 0;
uint64_t g_statPsmJoinWaits = 0;
int64_t  g_ticksPsmJoinWait = 0;
int64_t  g_ticksPsmWorker = 0;

uint64_t g_statSoundAsync = 0;
uint64_t g_statSoundSync = 0;
uint64_t g_statSoundJoinWaits = 0;
int64_t  g_ticksSoundJoinWait = 0;
int64_t  g_ticksSoundWorker = 0;

inline int64_t qpcNow() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

void runPsmJob(void* raw) {
    auto* job = static_cast<PsmJobCtx*>(raw);
    const int64_t t0 = qpcNow();
    g_origPsmUpdate(job->self, job->dt);
    g_ticksPsmWorker += (qpcNow() - t0);
}

void runSoundJob(void* raw) {
    auto* job = static_cast<SoundJobCtx*>(raw);
    const int64_t t0 = qpcNow();
    if (job->isDemo) {
        g_origSoundUpdateDemo(job->self, job->steps, &job->listener, &job->velocity, job->windActive);
    } else {
        g_origSoundUpdateLive(job->self, job->steps);
    }
    g_ticksSoundWorker += (qpcNow() - t0);
}

inline void joinPsmIfNeeded() {
    if (!g_psmInFlight) return;
    const int64_t t0 = qpcNow();
    const int res = g_psmLane.join();
    if (res < 0) return;
    if (res > 0) {
        ++g_statPsmJoinWaits;
        g_ticksPsmJoinWait += (qpcNow() - t0);
    }
    g_psmInFlight = false;
}

inline void joinSoundIfNeeded() {
    if (!g_soundInFlight) return;
    const int64_t t0 = qpcNow();
    const int res = g_soundLane.join();
    if (res < 0) return;
    if (res > 0) {
        ++g_statSoundJoinWaits;
        g_ticksSoundJoinWait += (qpcNow() - t0);
    }
    g_soundInFlight = false;
}

void launchPendingSoundAsync() {
    if (!g_pendingSound.valid || g_stage2LaunchedThisFrame) return;
    joinSoundIfNeeded();
    g_activeSound = g_pendingSound;
    g_pendingSound.valid = false;
    g_stage2LaunchedThisFrame = true;
    g_soundInFlight = true;
    g_soundLane.submit(&runSoundJob, &g_activeSound);
    ++g_statSoundAsync;
}

void flushPendingSoundSync() {
    joinSoundIfNeeded();
    if (!g_pendingSound.valid) return;
    SoundJobCtx job = g_pendingSound;
    g_pendingSound.valid = false;
    if (job.isDemo) {
        g_origSoundUpdateDemo(job.self, job.steps, &job.listener, &job.velocity, job.windActive);
    } else {
        g_origSoundUpdateLive(job.self, job.steps);
    }
    ++g_statSoundSync;
}

// ---------------------------------------------------------------------------
// Lazy Terrain::worldBegin hook (guarantees Stage 1 join + Stage 2 launch
// even when mt_enqueue=0 and mt_overlap=1!)
// ---------------------------------------------------------------------------

void __attribute__((thiscall)) hookTerrainWorldBegin(void* self) {
    if (g_enabled) {
        launchPendingSoundAsync();
    }
    // Let Terrain::worldBegin run concurrently with async ParticleMgr::update and BfSound::update,
    // then join PSM strictly before OverGrowth::render touches WindManager.
    g_origTerrainWorldBegin(self);
    if (!g_enabled) return;
    joinPsmIfNeeded();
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
    if (cur != expectedFn) {
        if (g_logFn) {
            g_logFn("skip Terrain::worldBegin hook: vtbl=%p (base=%p) slot[%d]=%p != expected %p",
                    vtbl, g_rendBase + proffsets::renddx9::kVtable_Terrain, slot, cur, expectedFn);
        }
        g_lastRejectedTerrainVtbl = vtbl;
        g_terrainHooked = false;
        return;
    }

    DWORD oldProt = 0;
    if (!VirtualProtect(&vtbl[slot], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        if (g_logFn) {
            g_logFn("skip Terrain::worldBegin hook: VirtualProtect failed (vtbl=%p)", vtbl);
        }
        g_lastRejectedTerrainVtbl = vtbl;
        g_terrainHooked = false;
        return;
    }
    g_origTerrainWorldBegin = reinterpret_cast<FnTerrainWorldBegin>(cur);
    InterlockedExchangePointer(&vtbl[slot], reinterpret_cast<void*>(&hookTerrainWorldBegin));
    VirtualProtect(&vtbl[slot], sizeof(void*), oldProt, &oldProt);
    g_hookedTerrainVtbl = vtbl;
    g_terrainHooked = true;
    if (g_logFn) {
        g_logFn("Terrain::worldBegin hook installed (vtbl=%p orig=%p)", vtbl, cur);
    }
}

// ---------------------------------------------------------------------------
// ParticleSystemManager hooks
// ---------------------------------------------------------------------------

void __attribute__((thiscall)) hookPsmUpdate(void* self, float dt) {
    ensureTerrainHooked();
    ++g_renderFrameSeq;
    g_stage2LaunchedThisFrame = false;

    joinPsmIfNeeded();
    if (g_psmLane.active()) {
        g_psmJob.self = self;
        g_psmJob.dt = dt;
        g_psmInFlight = true;
        g_psmLane.submit(&runPsmJob, &g_psmJob);
        ++g_statPsmAsync;
    } else {
        g_origPsmUpdate(self, dt);
    }
}

void __attribute__((thiscall)) hookPsmOnPathDraw(void* self, bool firstPerson, bool secondPass) {
    // Stage 1 (ParticleMgr::update) must complete before particles draw.
    joinPsmIfNeeded();
    // When frame_opt's end-of-renderFrame barrier is active, let Stage 2 (BfSound::update) keep
    // overlapping ParticleMgr::draw + PostProduction + HudMgr::render + Present!
    if (!g_renderEndBarrierActive) {
        joinSoundIfNeeded();
    }
    g_origPsmOnPathDraw(self, firstPerson, secondPass);
}

void* __attribute__((thiscall)) hookPsmCreateInstance(void* self, void* tmpl) {
    joinPsmIfNeeded();
    return g_origPsmCreateInst(self, tmpl);
}

void __attribute__((thiscall)) hookPsmRemoveInstance(void* self, void* inst) {
    joinPsmIfNeeded();
    g_origPsmRemoveInst(self, inst);
}

void __attribute__((thiscall)) hookPsmClearAll(void* self) {
    joinPsmIfNeeded();
    g_origPsmClearAll(self);
}

void __attribute__((thiscall)) hookPsmTogglePause(void* self) {
    joinPsmIfNeeded();
    g_origPsmTogglePause(self);
}

void __attribute__((thiscall)) hookPsmApplySettings(void* self, const void* cfg) {
    joinPsmIfNeeded();
    g_origPsmApplySettings(self, cfg);
}

void __attribute__((thiscall)) hookPsmClearMeshList(void* self) {
    joinPsmIfNeeded();
    g_origPsmClearMeshList(self);
}

// ---------------------------------------------------------------------------
// BfSound hooks
// ---------------------------------------------------------------------------

void __attribute__((thiscall)) hookSoundUpdateDemo(void* self, int steps, const Mat4* listener,
                                                   const Vec3* velocity, bool windActive) {
    joinSoundIfNeeded();
    if (g_pendingSound.valid) {
        flushPendingSoundSync();
    }

    // Only defer when renderFrame is actively running every frame (not during skip_render/loading/menus).
    if (g_soundLane.active() && listener && velocity && g_renderFrameSeq > 0 &&
        g_renderFrameSeq != g_lastSoundFrameSeq) {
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
    g_origSoundUpdateDemo(self, steps, listener, velocity, windActive);
    ++g_statSoundSync;
}

void __attribute__((thiscall)) hookSoundUpdateLive(void* self, int steps) {
    joinSoundIfNeeded();
    if (g_pendingSound.valid) {
        flushPendingSoundSync();
    }

    if (g_soundLane.active() && g_renderFrameSeq > 0 && g_renderFrameSeq != g_lastSoundFrameSeq) {
        g_lastSoundFrameSeq = g_renderFrameSeq;
        g_pendingSound.valid = true;
        g_pendingSound.isDemo = false;
        g_pendingSound.self = self;
        g_pendingSound.steps = steps;
        return;
    }

    g_lastSoundFrameSeq = g_renderFrameSeq;
    g_origSoundUpdateLive(self, steps);
    ++g_statSoundSync;
}

bool patchVtableSlot(uint8_t* base, uintptr_t vtableRva, int slotIdx, uintptr_t expectedFnRva,
                     void* replacement, void** outOrig, const char* label, LogFn logFn) {
    void** vtbl = reinterpret_cast<void**>(base + vtableRva);
    void* expectedFn = base + expectedFnRva;
    if (vtbl[slotIdx] != expectedFn) {
        logFn("skip vslot %s[%d]: actual %p != expected %p", label, slotIdx, vtbl[slotIdx], expectedFn);
        return false;
    }
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtbl[slotIdx], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        logFn("skip vslot %s[%d]: VirtualProtect failed", label, slotIdx);
        return false;
    }
    if (outOrig) *outOrig = vtbl[slotIdx];
    vtbl[slotIdx] = replacement;
    VirtualProtect(&vtbl[slotIdx], sizeof(void*), oldProt, &oldProt);
    return true;
}

} // namespace

bool installOverlapHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LogFn logFn) {
    if (!cfg.mtOverlap || !rendMod) return false;

    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    g_qpcFreq = (freq.QuadPart > 0) ? freq.QuadPart : 1;

    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_logFn = logFn;
    uint8_t* exeBase = reinterpret_cast<uint8_t*>(exeMod);

    int psmOk = 0;
    using namespace proffsets::renddx9;
    void* orig = nullptr;

    if (patchVtableSlot(g_rendBase, kVtable_ParticleManager, kSlot_ParticleMgr_Update,
                        kFn_PSM_Update, reinterpret_cast<void*>(&hookPsmUpdate), &orig, "PSM::update", logFn)) {
        g_origPsmUpdate = reinterpret_cast<FnPsmUpdate>(orig);
        ++psmOk;
    }
    if (patchVtableSlot(g_rendBase, kVtable_ParticleManager, kSlot_ParticleMgr_Draw,
                        kFn_PSM_OnPathDraw, reinterpret_cast<void*>(&hookPsmOnPathDraw), &orig, "PSM::onPathDraw", logFn)) {
        g_origPsmOnPathDraw = reinterpret_cast<FnPsmOnPathDraw>(orig);
        ++psmOk;
    }
    if (patchVtableSlot(g_rendBase, kVtable_ParticleManager, kSlot_PSM_CreateInstance,
                        kFn_PSM_CreateInstance, reinterpret_cast<void*>(&hookPsmCreateInstance), &orig, "PSM::createInst", logFn)) {
        g_origPsmCreateInst = reinterpret_cast<FnPsmCreateInst>(orig);
        ++psmOk;
    }
    if (patchVtableSlot(g_rendBase, kVtable_ParticleManager, kSlot_PSM_RemoveInstance,
                        kFn_PSM_RemoveInstance, reinterpret_cast<void*>(&hookPsmRemoveInstance), &orig, "PSM::removeInst", logFn)) {
        g_origPsmRemoveInst = reinterpret_cast<FnPsmRemoveInst>(orig);
        ++psmOk;
    }
    if (patchVtableSlot(g_rendBase, kVtable_ParticleManager, kSlot_PSM_ClearAll,
                        kFn_PSM_ClearAll, reinterpret_cast<void*>(&hookPsmClearAll), &orig, "PSM::clearAll", logFn)) {
        g_origPsmClearAll = reinterpret_cast<FnPsmVoid>(orig);
        ++psmOk;
    }
    if (patchVtableSlot(g_rendBase, kVtable_ParticleManager, kSlot_PSM_TogglePause,
                        kFn_PSM_TogglePause, reinterpret_cast<void*>(&hookPsmTogglePause), &orig, "PSM::togglePause", logFn)) {
        g_origPsmTogglePause = reinterpret_cast<FnPsmVoid>(orig);
        ++psmOk;
    }
    if (patchVtableSlot(g_rendBase, kVtable_ParticleManager, kSlot_PSM_ApplySettings,
                        kFn_PSM_ApplySettings, reinterpret_cast<void*>(&hookPsmApplySettings), &orig, "PSM::applySettings", logFn)) {
        g_origPsmApplySettings = reinterpret_cast<FnPsmApplySettings>(orig);
        ++psmOk;
    }
    if (patchVtableSlot(g_rendBase, kVtable_ParticleManager, kSlot_PSM_ClearMeshList,
                        kFn_PSM_ClearMeshList, reinterpret_cast<void*>(&hookPsmClearMeshList), &orig, "PSM::clearMeshList", logFn)) {
        g_origPsmClearMeshList = reinterpret_cast<FnPsmVoid>(orig);
        ++psmOk;
    }

    if (psmOk == 8) {
        g_psmLane.start();
    }

    int soundOk = 0;
    if (exeBase) {
        using namespace proffsets::exe;
        if (patchVtableSlot(exeBase, kVtable_BF2Sound, kSlot_BF2Sound_UpdateDemo,
                            kFn_BF2Sound_UpdateDemo, reinterpret_cast<void*>(&hookSoundUpdateDemo),
                            &orig, "BfSound::updateDemo", logFn)) {
            g_origSoundUpdateDemo = reinterpret_cast<FnSoundUpdateDemo>(orig);
            ++soundOk;
        }
        if (patchVtableSlot(exeBase, kVtable_BF2Sound, kSlot_BF2Sound_UpdateLive,
                            kFn_BF2Sound_UpdateLive, reinterpret_cast<void*>(&hookSoundUpdateLive),
                            &orig, "BfSound::updateLive", logFn)) {
            g_origSoundUpdateLive = reinterpret_cast<FnSoundUpdateLive>(orig);
            ++soundOk;
        }
        if (soundOk == 2) {
            g_soundLane.start();
        }
    }

    g_enabled = (psmOk == 8) || (soundOk == 2);
    logFn("overlap hooks installed: psm=%d/8 (lane=%d) sound=%d/2 (lane=%d)",
          psmOk, g_psmLane.active() ? 1 : 0, soundOk, g_soundLane.active() ? 1 : 0);
    return g_enabled;
}

void onEnqueueEndOverlapHook() {
    if (!g_enabled) return;
    // When Terrain::worldBegin is hooked, defer Stage 1 join until right after Terrain::worldBegin
    // (strictly before OverGrowth::render) for +0.2-0.4ms extra ParticleMgr::update overlap.
    if (g_terrainHooked) return;
    joinPsmIfNeeded();
    launchPendingSoundAsync();
}

void setRenderEndBarrierActive(bool active) {
    g_renderEndBarrierActive = active;
}

void onRenderFrameEndOverlapHook() {
    if (!g_enabled) return;
    if (g_pendingSound.valid) {
        flushPendingSoundSync();
    }
    joinSoundIfNeeded();
}

void shutdownOverlapHooks() {
    g_enabled = false;
    g_psmLane.stop();
    g_soundLane.stop();
    g_psmInFlight = false;
    g_soundInFlight = false;
    g_pendingSound = SoundJobCtx{};
}

void logOverlapStats(LogFn logFn) {
    if (!logFn || !g_enabled) return;
    const double toMs = 1000.0 / static_cast<double>(g_qpcFreq);
    const double psmAvgWorker = g_statPsmAsync
        ? (g_ticksPsmWorker * toMs / g_statPsmAsync) : 0.0;
    const double psmAvgWait   = g_statPsmAsync
        ? (g_ticksPsmJoinWait * toMs / g_statPsmAsync) : 0.0;
    const double sndAvgWorker = g_statSoundAsync
        ? (g_ticksSoundWorker * toMs / g_statSoundAsync) : 0.0;
    const double sndAvgWait   = g_statSoundAsync
        ? (g_ticksSoundJoinWait * toMs / g_statSoundAsync) : 0.0;
    logFn("overlap stats: psmAsync=%llu (worker=%.3fms wait=%.3fms waits=%llu) soundAsync=%llu sync=%llu (worker=%.3fms wait=%.3fms waits=%llu)",
          static_cast<unsigned long long>(g_statPsmAsync), psmAvgWorker, psmAvgWait,
          static_cast<unsigned long long>(g_statPsmJoinWaits),
          static_cast<unsigned long long>(g_statSoundAsync),
          static_cast<unsigned long long>(g_statSoundSync),
          sndAvgWorker, sndAvgWait,
          static_cast<unsigned long long>(g_statSoundJoinWaits));
}

} // namespace propti
