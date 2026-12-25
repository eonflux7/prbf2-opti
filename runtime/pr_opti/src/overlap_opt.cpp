#include "overlap_opt.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>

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

    void start(int threadPriority = THREAD_PRIORITY_NORMAL) {
        if (thread_) return;
        const int64_t f = qpcFreq();
        // ~150us main-thread join spin avoids kernel sleep under Wine when an async job is nearly done.
        spinTicks_ = std::max<int64_t>(1, f / 6667);
        // Reuse process-wide calibrated TSC ticks/us; fall back to QPC if unavailable.
        const uint64_t tscPerUs = calibrateTscPerUs();
        if (tscPerUs > 1u) {
            const double ticksPerSec = static_cast<double>(tscPerUs) * 1000000.0;
            tscSpinTicks_ = std::max<uint64_t>(1u, static_cast<uint64_t>(ticksPerSec / 6667.0));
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

        const uint64_t start = useTsc_ ? rdtscNow() : static_cast<uint64_t>(qpcNow());
        const uint64_t limit = useTsc_ ? tscSpinTicks_ : static_cast<uint64_t>(spinTicks_);
        while (busy_.load(std::memory_order_acquire)) {
            for (int p = 0; p < 64; ++p) {
                _mm_pause();
                if ((p & 15) == 15 && !busy_.load(std::memory_order_acquire)) break;
            }
            if (!busy_.load(std::memory_order_acquire)) break;
            const uint64_t now = useTsc_ ? rdtscNow() : static_cast<uint64_t>(qpcNow());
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
bool g_enqueueBarrierActive = false;
bool g_renderEndBarrierActive = false;

// Telemetry
uint64_t g_statPsmAsync = 0;
uint64_t g_statPsmJoinWaits = 0;
int64_t  g_ticksPsmJoinWait = 0;
int64_t  g_maxTicksPsmJoinWait = 0;
int64_t  g_ticksPsmWorker = 0;
int64_t  g_maxTicksPsmWorker = 0;

uint64_t g_statSoundAsync = 0;
uint64_t g_statSoundSync = 0;
uint64_t g_statSoundJoinWaits = 0;
int64_t  g_ticksSoundJoinWait = 0;
int64_t  g_maxTicksSoundJoinWait = 0;
int64_t  g_ticksSoundWorker = 0;
int64_t  g_maxTicksSoundWorker = 0;

void runPsmJob(void* raw) {
    auto* job = static_cast<PsmJobCtx*>(raw);
    const int64_t t0 = qpcNow();
    g_origPsmUpdate(job->self, job->dt);
    const int64_t dt = qpcNow() - t0;
    g_ticksPsmWorker += dt;
    if (dt > g_maxTicksPsmWorker) g_maxTicksPsmWorker = dt;
}

void runSoundJob(void* raw) {
    auto* job = static_cast<SoundJobCtx*>(raw);
    const int64_t t0 = qpcNow();
    if (job->isDemo) {
        g_origSoundUpdateDemo(job->self, job->steps, &job->listener, &job->velocity, job->windActive);
    } else {
        g_origSoundUpdateLive(job->self, job->steps);
    }
    const int64_t dt = qpcNow() - t0;
    g_ticksSoundWorker += dt;
    if (dt > g_maxTicksSoundWorker) g_maxTicksSoundWorker = dt;
}

inline void joinPsmIfNeeded() {
    if (!g_psmInFlight) return;
    if (!g_psmLane.active() || g_psmLane.isSameThread()) return;
    if (!g_psmLane.isBusy()) {
        g_psmInFlight = false;
        return;
    }
    const int64_t t0 = qpcNow();
    const int res = g_psmLane.join();
    if (res < 0) return;
    if (res > 0) {
        const int64_t dt = qpcNow() - t0;
        ++g_statPsmJoinWaits;
        g_ticksPsmJoinWait += dt;
        if (dt > g_maxTicksPsmJoinWait) g_maxTicksPsmJoinWait = dt;
    }
    g_psmInFlight = false;
}

inline void joinSoundIfNeeded() {
    if (!g_soundInFlight) return;
    if (!g_soundLane.active() || g_soundLane.isSameThread()) return;
    if (!g_soundLane.isBusy()) {
        g_soundInFlight = false;
        return;
    }
    const int64_t t0 = qpcNow();
    const int res = g_soundLane.join();
    if (res < 0) return;
    if (res > 0) {
        const int64_t dt = qpcNow() - t0;
        ++g_statSoundJoinWaits;
        g_ticksSoundJoinWait += dt;
        if (dt > g_maxTicksSoundJoinWait) g_maxTicksSoundJoinWait = dt;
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

void __attribute__((thiscall)) hookPsmUpdate(void* self, float dt) {
    ensureTerrainHooked();
    ++g_renderFrameSeq;
    g_stage2LaunchedThisFrame = false;

    joinPsmIfNeeded();
    // Only run PSM::update asynchronously when ObjectDrawer::enqueue guarantees a pre-enqueue
    // join barrier (PSM::update shares ObjectManager+0x60 raycasts, WindManager, and LightManager
    // with ObjectDrawer::enqueue's height probes and snapshot capture).
    if (g_psmLane.active() && g_enqueueBarrierActive) {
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

bool patchVtableSlotRva(uint8_t* base, uintptr_t vtableRva, int slotIdx, uintptr_t expectedFnRva,
                        void* replacement, void** outOrig, const char* label, LogFn logFn) {
    return patchVtableSlot(reinterpret_cast<void**>(base + vtableRva),
                           static_cast<size_t>(slotIdx),
                           reinterpret_cast<uintptr_t>(base + expectedFnRva),
                           replacement, outOrig, logFn, label);
}

} // namespace

bool installOverlapHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LogFn logFn) {
    if (!cfg.mtOverlap || !rendMod) return false;

    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_logFn = logFn;
    uint8_t* exeBase = reinterpret_cast<uint8_t*>(exeMod);

    int psmOk = 0;
    using namespace proffsets::renddx9;
    void* orig = nullptr;

    if (patchVtableSlotRva(g_rendBase, kVtable_ParticleManager, kSlot_ParticleMgr_Update,
                           kFn_PSM_Update, reinterpret_cast<void*>(&hookPsmUpdate), &orig, "PSM::update", logFn)) {
        g_origPsmUpdate = reinterpret_cast<FnPsmUpdate>(orig);
        ++psmOk;
    }
    if (patchVtableSlotRva(g_rendBase, kVtable_ParticleManager, kSlot_ParticleMgr_Draw,
                           kFn_PSM_OnPathDraw, reinterpret_cast<void*>(&hookPsmOnPathDraw), &orig, "PSM::onPathDraw", logFn)) {
        g_origPsmOnPathDraw = reinterpret_cast<FnPsmOnPathDraw>(orig);
        ++psmOk;
    }
    if (patchVtableSlotRva(g_rendBase, kVtable_ParticleManager, kSlot_PSM_CreateInstance,
                           kFn_PSM_CreateInstance, reinterpret_cast<void*>(&hookPsmCreateInstance), &orig, "PSM::createInst", logFn)) {
        g_origPsmCreateInst = reinterpret_cast<FnPsmCreateInst>(orig);
        ++psmOk;
    }
    if (patchVtableSlotRva(g_rendBase, kVtable_ParticleManager, kSlot_PSM_RemoveInstance,
                           kFn_PSM_RemoveInstance, reinterpret_cast<void*>(&hookPsmRemoveInstance), &orig, "PSM::removeInst", logFn)) {
        g_origPsmRemoveInst = reinterpret_cast<FnPsmRemoveInst>(orig);
        ++psmOk;
    }
    if (patchVtableSlotRva(g_rendBase, kVtable_ParticleManager, kSlot_PSM_ClearAll,
                           kFn_PSM_ClearAll, reinterpret_cast<void*>(&hookPsmClearAll), &orig, "PSM::clearAll", logFn)) {
        g_origPsmClearAll = reinterpret_cast<FnPsmVoid>(orig);
        ++psmOk;
    }
    if (patchVtableSlotRva(g_rendBase, kVtable_ParticleManager, kSlot_PSM_TogglePause,
                           kFn_PSM_TogglePause, reinterpret_cast<void*>(&hookPsmTogglePause), &orig, "PSM::togglePause", logFn)) {
        g_origPsmTogglePause = reinterpret_cast<FnPsmVoid>(orig);
        ++psmOk;
    }
    if (patchVtableSlotRva(g_rendBase, kVtable_ParticleManager, kSlot_PSM_ApplySettings,
                           kFn_PSM_ApplySettings, reinterpret_cast<void*>(&hookPsmApplySettings), &orig, "PSM::applySettings", logFn)) {
        g_origPsmApplySettings = reinterpret_cast<FnPsmApplySettings>(orig);
        ++psmOk;
    }
    if (patchVtableSlotRva(g_rendBase, kVtable_ParticleManager, kSlot_PSM_ClearMeshList,
                           kFn_PSM_ClearMeshList, reinterpret_cast<void*>(&hookPsmClearMeshList), &orig, "PSM::clearMeshList", logFn)) {
        g_origPsmClearMeshList = reinterpret_cast<FnPsmVoid>(orig);
        ++psmOk;
    }

    if (psmOk == 8) {
        g_psmLane.start(THREAD_PRIORITY_NORMAL);
    }

    int soundOk = 0;
    if (exeBase) {
        using namespace proffsets::exe;
        if (patchVtableSlotRva(exeBase, kVtable_BF2Sound, kSlot_BF2Sound_UpdateDemo,
                               kFn_BF2Sound_UpdateDemo, reinterpret_cast<void*>(&hookSoundUpdateDemo),
                               &orig, "BfSound::updateDemo", logFn)) {
            g_origSoundUpdateDemo = reinterpret_cast<FnSoundUpdateDemo>(orig);
            ++soundOk;
        }
        if (patchVtableSlotRva(exeBase, kVtable_BF2Sound, kSlot_BF2Sound_UpdateLive,
                               kFn_BF2Sound_UpdateLive, reinterpret_cast<void*>(&hookSoundUpdateLive),
                               &orig, "BfSound::updateLive", logFn)) {
            g_origSoundUpdateLive = reinterpret_cast<FnSoundUpdateLive>(orig);
            ++soundOk;
        }
        if (soundOk == 2) {
            g_soundLane.start(THREAD_PRIORITY_NORMAL);
        }
    }

    g_enabled = (psmOk == 8) || (soundOk == 2);
    logFn("overlap hooks installed: psm=%d/8 (lane=%d) sound=%d/2 (lane=%d)",
          psmOk, g_psmLane.active() ? 1 : 0, soundOk, g_soundLane.active() ? 1 : 0);
    return g_enabled;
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
    const double toMs = 1000.0 / static_cast<double>(qpcFreq());
    const double psmAvgWorker = g_statPsmAsync
        ? (g_ticksPsmWorker * toMs / g_statPsmAsync) : 0.0;
    const double psmAvgWait   = g_statPsmAsync
        ? (g_ticksPsmJoinWait * toMs / g_statPsmAsync) : 0.0;
    const double sndAvgWorker = g_statSoundAsync
        ? (g_ticksSoundWorker * toMs / g_statSoundAsync) : 0.0;
    const double sndAvgWait   = g_statSoundAsync
        ? (g_ticksSoundJoinWait * toMs / g_statSoundAsync) : 0.0;
    logFn("overlap stats: psmAsync=%llu (worker=%.3fms maxW=%.2fms wait=%.3fms maxWait=%.2fms waits=%llu) "
          "soundAsync=%llu sync=%llu (worker=%.3fms maxW=%.2fms wait=%.3fms maxWait=%.2fms waits=%llu)",
          static_cast<unsigned long long>(g_statPsmAsync), psmAvgWorker, g_maxTicksPsmWorker * toMs,
          psmAvgWait, g_maxTicksPsmJoinWait * toMs,
          static_cast<unsigned long long>(g_statPsmJoinWaits),
          static_cast<unsigned long long>(g_statSoundAsync),
          static_cast<unsigned long long>(g_statSoundSync),
          sndAvgWorker, g_maxTicksSoundWorker * toMs,
          sndAvgWait, g_maxTicksSoundJoinWait * toMs,
          static_cast<unsigned long long>(g_statSoundJoinWaits));
}

} // namespace propti
