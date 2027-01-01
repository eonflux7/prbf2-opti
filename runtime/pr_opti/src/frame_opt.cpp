#include "frame_internal.h"
#include "overlap_opt.h"

#include <cstdint>
#include <vector>

#include "pr_offsets.h"
#include "timing.h"

namespace propti {

// Main-thread-only shared cache for template -> (classId, isRotationalBundle).
TmplRotCacheEntry g_sharedTmplRotCache[256]{};

namespace frame {

bool g_logEnabled = false;
double g_qpcFreqMs = 1000.0;
void** g_psmGlobalPtr = nullptr;
bool g_skelExecAnimsHooked = false;

// Cross-TU Wave B4 hooks implemented in anim_lod_opt.cpp and frame_interp_opt.cpp
int installAnimLodExtraHooks(uint8_t* exeBase, LogFn logFn);
void logAnimLodExtraStats(LogFn logFn);
int installFrameInterpExtraHooks(uint8_t* exeBase, LogFn logFn);
void logFrameInterpExtraStats(LogFn logFn);

namespace {

int64_t g_qpcFreq = 1000000;
double g_qpcToMs = 0.001;
int64_t g_geomStreamMinIntervalTicks = 60000;
bool g_geomStreamCadenceEnabled = false;
bool g_skipGeomPreload = false;

// ---------------------------------------------------------------------------
// 1. Player::handleGasClouds once-per-frame active-cloud cache
// ---------------------------------------------------------------------------
using FnPlayerFloat = void (__attribute__((thiscall)) *)(void*, float);
using FnPlayerBool = uint8_t (__attribute__((thiscall)) *)(void*);

struct GasCloudCached {
    int gasType;
    Vec3 pos;
    float radSq;
    float radSq5;
    float damage;
    float holdTime;
    float blurTime;
};

FnPlayerFloat g_origHandleGasClouds = nullptr;
FnPlayerFloat g_fnHandleBlurryVision = nullptr;
FnPlayerBool g_fnHasGasCloudImmunity = nullptr;
void** g_rendererGlobalPtr = nullptr;
void* g_fnObjGetAbsPos = nullptr;

uint32_t g_lastGasScanFrame = 0xFFFFFFFFu;
void* g_lastGasVecFirst = nullptr;
void* g_lastGasVecLast = nullptr;
std::vector<GasCloudCached> g_gasClouds;

uint64_t g_statGasCalls = 0;
uint64_t g_statGasScans = 0;
uint64_t g_statGasEmptySkips = 0;
uint64_t g_statGasCachedRuns = 0;
uint64_t g_statGasBlursTriggered = 0;

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPlayerHandleGasClouds(void* player, float dt) {
    ++g_statGasCalls;
    void* psm = g_psmGlobalPtr ? *g_psmGlobalPtr : nullptr;
    void* renderer = g_rendererGlobalPtr ? *g_rendererGlobalPtr : nullptr;
    if (!psm || !renderer || !g_fnHandleBlurryVision || !g_fnHasGasCloudImmunity) {
        g_origHandleGasClouds(player, dt);
        return;
    }

    // 1. Always run handleBlurryVision(dt) verbatim (matches retail 0x00501DB0).
    g_fnHandleBlurryVision(player, dt);

    // 2. Refresh the compact list of active gas-cloud instances once per frame.
    propti::joinOverlapPsm();
    using FnGetInstances = const VC71Vector<void*>* (__attribute__((thiscall)) *)(void*);
    const VC71Vector<void*>* systems = reinterpret_cast<FnGetInstances>(vtblOf(psm)[0x38 / 4])(psm);
    if (!systems) {
        ++g_statGasEmptySkips;
        return;
    }

    const uint32_t frame = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(renderer) + 0x104);
    void* const first = systems->first;
    void* const last = systems->last;

    if (frame != g_lastGasScanFrame || first != g_lastGasVecFirst || last != g_lastGasVecLast) {
        g_lastGasScanFrame = frame;
        g_lastGasVecFirst = first;
        g_lastGasVecLast = last;
        ++g_statGasScans;
        g_gasClouds.clear();

        if (first && last > first) {
            using FnGetTmpl = void* (__attribute__((thiscall)) *)(void*);
            using FnGetGasType = int (__attribute__((thiscall)) *)(void*);
            using FnGetPos = const Vec3& (__attribute__((thiscall)) *)(void*);
            using FnGetRadius = float (__attribute__((thiscall)) *)(void*);
            void* const* cur = static_cast<void* const*>(first);
            void* const* end = static_cast<void* const*>(last);
            for (; cur != end; ++cur) {
                void* sys = *cur;
                if (!sys) continue;
                void* tmpl = reinterpret_cast<FnGetTmpl>(vtblOf(sys)[0x8C / 4])(sys);
                if (!tmpl) continue;
                const int gasType = reinterpret_cast<FnGetGasType>(vtblOf(tmpl)[0x130 / 4])(tmpl);
                if (gasType != 0) {
                    const Vec3& pos = reinterpret_cast<FnGetPos>(vtblOf(sys)[0xA0 / 4])(sys);
                    const float r = reinterpret_cast<FnGetRadius>(vtblOf(sys)[0xAC / 4])(sys);
                    const float rSq = r * r;
                    float damage = 0.0f, holdTime = 0.0f, blurTime = 0.0f;
                    if (gasType == 1) {
                        using FnGetFloat = float (__attribute__((thiscall)) *)(void*);
                        void** tv = vtblOf(tmpl);
                        damage = reinterpret_cast<FnGetFloat>(tv[0x160 / 4])(tmpl);
                        holdTime = reinterpret_cast<FnGetFloat>(tv[0x140 / 4])(tmpl);
                        blurTime = reinterpret_cast<FnGetFloat>(tv[0x138 / 4])(tmpl);
                    }
                    g_gasClouds.push_back(GasCloudCached{gasType, pos, rSq, rSq * 5.0f, damage, holdTime, blurTime});
                }
            }
        }
    }

    if (g_gasClouds.empty()) {
        ++g_statGasEmptySkips;
        return;
    }

    if (g_fnHasGasCloudImmunity(player)) {
        return;
    }

    // 3. Evaluate only the cached gas-cloud instances (typically 1-3 vs ~800 total particle systems).
    ++g_statGasCachedRuns;
    auto* pb = static_cast<uint8_t*>(player);
    void* const weak = *reinterpret_cast<void**>(pb + 0xCC);
    if (!weak) return;
    void* const veh = *reinterpret_cast<void**>(static_cast<uint8_t*>(weak) + 0x04);
    if (!veh) return;

    const Vec3 here = getObjAbsPosFast(veh, cfieldAt<uint32_t>(veh, 0x04), g_fnObjGetAbsPos);

    for (const GasCloudCached& gc : g_gasClouds) {
        const float dx = gc.pos.x - here.x;
        const float dy = gc.pos.y - here.y;
        const float dz = gc.pos.z - here.z;
        const float distSq = dx * dx + dy * dy + dz * dz;
        if (distSq < gc.radSq5) {
            pb[0x34D] = 1u; // m_isNearGasCloud
        }
        if (distSq >= gc.radSq) continue;
        if (gc.gasType != 1) continue;

        // Exact retail parameter order: setBlurryVision(blurTime, holdTime, damage) (+0x2B0)
        using FnSetBlurry = void (__attribute__((thiscall)) *)(void*, float, float, float);
        reinterpret_cast<FnSetBlurry>(vtblOf(player)[0x2B0 / 4])(player, gc.blurTime, gc.holdTime, gc.damage);
        ++g_statGasBlursTriggered;
    }
}

// ---------------------------------------------------------------------------
// 2. Renderer::geometryStreamTick cadence gate
// ---------------------------------------------------------------------------
using FnGeomStreamTick = void (__attribute__((thiscall)) *)(void*);
FnGeomStreamTick g_origGeomStreamTick = nullptr;

bool g_streamHasLast = false;
uint64_t g_lastStreamTs = 0;
bool g_streamUseTsc = false;
uint64_t g_geomStreamMinIntervalTsc = 0;
float g_lastCamPos[3] = {0.0f, 0.0f, 0.0f};
float g_lastCamFwd[3] = {0.0f, 0.0f, 1.0f};

uint64_t g_statStreamRun = 0;
uint64_t g_statStreamSkip = 0;
int64_t g_ticksOrigGeomStream = 0;
int64_t g_maxTicksOrigGeomStream = 0;

PR_HOOK_ALIGN void __attribute__((thiscall)) hookGeomStreamTick(void* renderer) {
    // Join deferred Stage 2 audio lane strictly at the end of Renderer::renderFrame()
    // (after ParticleMgr::draw + PostProduction + HudMgr::render + EndScene + Present).
    const bool waitedLongForSound = onRenderFrameEndOverlapHook();
    if (!renderer) return;
    if (g_skipGeomPreload) {
        ++g_statStreamSkip;
        return;
    }
    if (!g_geomStreamCadenceEnabled) {
        g_origGeomStreamTick(renderer);
        return;
    }

    const uint64_t nowTs = g_streamUseTsc ? rdtscNow() : static_cast<uint64_t>(qpcNow());
    const uint64_t minIntervalTicks = g_streamUseTsc
        ? g_geomStreamMinIntervalTsc
        : static_cast<uint64_t>(g_geomStreamMinIntervalTicks);
    const uint64_t whipCooldownTicks = minIntervalTicks / 3u; // ~20ms minimum whip cooldown

    // Avoid stacking a synchronous geomStreamTick stall directly on top of a >500us sound join.
    if (waitedLongForSound && g_streamHasLast) {
        ++g_statStreamSkip;
        return;
    }

    // Fetch camera transform via Renderer::getRenderViewDup (+0x50) -> getViewMatrixPtr (+0x64)
    using FnGetView = void* (__attribute__((thiscall)) *)(void*);
    using FnGetMat = const Mat4* (__attribute__((thiscall)) *)(void*);
    void* view = reinterpret_cast<FnGetView>(vtblOf(renderer)[0x50 / 4])(renderer);
    const Mat4* vm = view ? reinterpret_cast<FnGetMat>(vtblOf(view)[0x64 / 4])(view) : nullptr;

    const uint64_t elapsed = (g_streamHasLast && nowTs >= g_lastStreamTs) ? (nowTs - g_lastStreamTs) : minIntervalTicks;
    bool shouldRun = !g_streamHasLast || nowTs < g_lastStreamTs || elapsed >= minIntervalTicks || !vm;
    if (!shouldRun && vm && elapsed >= whipCooldownTicks) {
        const float dx = vm->m[12] - g_lastCamPos[0];
        const float dy = vm->m[13] - g_lastCamPos[1];
        const float dz = vm->m[14] - g_lastCamPos[2];
        const float moveSq = dx * dx + dy * dy + dz * dz;
        const float fwdDot = vm->m[8] * g_lastCamFwd[0] + vm->m[9] * g_lastCamFwd[1] + vm->m[10] * g_lastCamFwd[2];
        if (moveSq > 16.0f || fwdDot < 0.94f) {
            shouldRun = true;
        }
    }

    if (!shouldRun) {
        ++g_statStreamSkip;
        return;
    }

    g_streamHasLast = true;
    g_lastStreamTs = nowTs;
    if (vm) {
        g_lastCamPos[0] = vm->m[12];
        g_lastCamPos[1] = vm->m[13];
        g_lastCamPos[2] = vm->m[14];
        g_lastCamFwd[0] = vm->m[8];
        g_lastCamFwd[1] = vm->m[9];
        g_lastCamFwd[2] = vm->m[10];
    }
    ++g_statStreamRun;
    if (g_logEnabled) {
        const int64_t t0 = qpcNow();
        g_origGeomStreamTick(renderer);
        const int64_t dt = qpcNow() - t0;
        g_ticksOrigGeomStream += dt;
        if (dt > g_maxTicksOrigGeomStream) g_maxTicksOrigGeomStream = dt;
    } else {
        g_origGeomStreamTick(renderer);
    }
}

// ---------------------------------------------------------------------------
// Wave B4: Player::handleFrameUpdate (0x00502540) per-frame hoisted context
// ---------------------------------------------------------------------------
// Retail Player::handleFrameUpdate runs ~82-99x/frame (once per player), doing
// redundant virtual calls for getLocalHumanPlayer(), isCommanderShown(),
// getExactTime(), and postProductionFrameWork()->getNightVisionMaxPower().
// Hoist those once per render frame and fast-path steady-state remote players;
// fall back verbatim to g_origPlayerFrameUpdate for local player, dedicated server,
// commander-state transitions, active NV, or the 1 Hz NV update tick.
constexpr uintptr_t kFn_Player_FrameUpdate = 0x102540; // 0x00502540
constexpr uintptr_t kGlobal_IsDedicated    = 0x5A4381; // 0x009A4381 (uint8_t)
constexpr uintptr_t kGlobal_System         = 0x59E2B8; // 0x0099E2B8 (System*)
constexpr uintptr_t kGlobal_PostProcFW     = 0x5A5580; // 0x009A5580 (PostProductionFrameWork*)

using FnPlayerFrameUpdate = void (__attribute__((thiscall)) *)(void*, float);
FnPlayerFrameUpdate g_origPlayerFrameUpdate = nullptr;
uint8_t* g_playerStubPage = nullptr;
size_t   g_playerStubUsed = 0u;

void**   g_pfuPlayerMgrPtr = nullptr;
void**   g_pfuHudMgrPtr    = nullptr;
void**   g_pfuSystemPtr    = nullptr;
void**   g_pfuPostProcPtr  = nullptr;
uint8_t* g_pfuIsDedPtr     = nullptr;

uint32_t g_pfuCacheFrame     = 0xFFFFFFFFu;
bool     g_pfuIsDed          = false;
bool     g_pfuContextReady   = false;
bool     g_pfuCommanderShown = false;
bool     g_pfuHasNvMax       = false;
void*    g_pfuLocalPlayer    = nullptr;
double   g_pfuExactTime      = 0.0;
float    g_pfuNvMaxPower     = 0.0f;

uint64_t g_statPfuCalls    = 0;
uint64_t g_statPfuFastPath = 0;
uint64_t g_statPfuFallback = 0;

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPlayerFrameUpdate(void* player, float dt) {
    ++g_statPfuCalls;
    void* renderer = g_rendererGlobalPtr ? *g_rendererGlobalPtr : nullptr;
    if (!player || !renderer || !g_origPlayerFrameUpdate) {
        ++g_statPfuFallback;
        if (g_origPlayerFrameUpdate) g_origPlayerFrameUpdate(player, dt);
        return;
    }

    const uint32_t frame = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(renderer) + 0x104);
    if (frame != g_pfuCacheFrame) {
        g_pfuCacheFrame = frame;
        g_pfuIsDed = (g_pfuIsDedPtr && *g_pfuIsDedPtr != 0u);
        g_pfuLocalPlayer = nullptr;
        g_pfuCommanderShown = false;
        g_pfuHasNvMax = false;
        g_pfuNvMaxPower = 0.0f;
        g_pfuExactTime = 0.0;
        bool hasExactTime = false;
        bool hasHudMgr = false;
        if (!g_pfuIsDed) {
            using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
            using FnGetBool = uint8_t (__attribute__((thiscall)) *)(void*);
            using FnGetTime = double (__attribute__((thiscall)) *)(void*);
            using FnGetFloat = float (__attribute__((thiscall)) *)(void*);
            if (g_pfuPlayerMgrPtr && *g_pfuPlayerMgrPtr) {
                void* pm = *g_pfuPlayerMgrPtr;
                g_pfuLocalPlayer = reinterpret_cast<FnGetPtr>(vtblOf(pm)[0x30 / 4])(pm);
            }
            if (g_pfuHudMgrPtr && *g_pfuHudMgrPtr) {
                void* hm = *g_pfuHudMgrPtr;
                g_pfuCommanderShown = (reinterpret_cast<FnGetBool>(vtblOf(hm)[0x1EC / 4])(hm) != 0u);
                hasHudMgr = true;
            }
            if (g_pfuSystemPtr && *g_pfuSystemPtr) {
                void* sys = *g_pfuSystemPtr;
                g_pfuExactTime = reinterpret_cast<FnGetTime>(vtblOf(sys)[0x14 / 4])(sys);
                hasExactTime = true;
            }
            if (g_pfuPostProcPtr && *g_pfuPostProcPtr) {
                void* pp = *g_pfuPostProcPtr;
                void* nv = reinterpret_cast<FnGetPtr>(vtblOf(pp)[0x34 / 4])(pp);
                if (nv) {
                    g_pfuNvMaxPower = reinterpret_cast<FnGetFloat>(vtblOf(nv)[0x54 / 4])(nv);
                    g_pfuHasNvMax = true;
                }
            }
        }
        g_pfuContextReady = (!g_pfuIsDed && hasExactTime && hasHudMgr);
    }

    auto* pb = static_cast<uint8_t*>(player);
    const uint8_t cmdByte = g_pfuCommanderShown ? 1u : 0u;
    const float lastNvTime = *reinterpret_cast<const float*>(pb + 0x364);
    if (!g_pfuContextReady || (g_pfuLocalPlayer != nullptr && player == g_pfuLocalPlayer) ||
        pb[0x370] != cmdByte || pb[0x368] != 0u || pb[0x371] != 0u ||
        (g_pfuExactTime - static_cast<double>(lastNvTime)) >= 1.0) {
        ++g_statPfuFallback;
        g_origPlayerFrameUpdate(player, dt);
        return;
    }

    // Check Player::isNightVisionEnabled (+0x2E4) before skipping handleNightVision's tail.
    if (reinterpret_cast<FnPlayerBool>(vtblOf(player)[0x2E4 / 4])(player) != 0u) {
        ++g_statPfuFallback;
        g_origPlayerFrameUpdate(player, dt);
        return;
    }

    ++g_statPfuFastPath;

    // 1. Decay m_28c (0x00502575..0x0050259E)
    float& f28c = *reinterpret_cast<float*>(pb + 0x28C);
    f28c -= dt * 3.0f;
    if (f28c <= 0.0001f) f28c = 0.0f;

    // 2. Ramp m_c4 toward m_c0 at rate dt * m_c8 (0x005025A1..0x00502625)
    float& curC4 = *reinterpret_cast<float*>(pb + 0xC4);
    const float tgtC0 = *reinterpret_cast<const float*>(pb + 0xC0);
    const float rateC8 = *reinterpret_cast<const float*>(pb + 0xC8);
    if (curC4 > tgtC0) {
        curC4 -= dt * rateC8;
        if (curC4 <= tgtC0) curC4 = tgtC0;
    } else if (curC4 < tgtC0) {
        curC4 += dt * rateC8;
        if (curC4 >= tgtC0) curC4 = tgtC0;
    }

    // 3. Cached gas clouds (0x00502810)
    hookPlayerHandleGasClouds(player, dt);

    // 4. Steady-state handleNightVision clamps & timer (0x004FAC44..0x004FAD99)
    float& nvPower = *reinterpret_cast<float*>(pb + 0x36C);
    if (nvPower <= 0.0f) {
        nvPower = 0.0f;
    } else if (g_pfuHasNvMax && nvPower >= g_pfuNvMaxPower) {
        nvPower = g_pfuNvMaxPower;
    }
    float& f354 = *reinterpret_cast<float*>(pb + 0x354);
    if (f354 > 0.0f) f354 -= dt;

    // 5. Trailing timers (0x0050281D..0x00502861)
    float& f350 = *reinterpret_cast<float*>(pb + 0x350);
    if (f350 > 0.0f) f350 -= dt;
    float& f358 = *reinterpret_cast<float*>(pb + 0x358);
    if (f358 > 0.0f) f358 -= dt;
}

} // namespace

} // namespace frame

bool installFrameOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LogFn logFn) {
    const bool needGeomStream = (cfg.optCullPrep || cfg.mtOverlap || cfg.optSkipGeomPreload);
    if ((!needGeomStream && !cfg.mtEnqueue) || !exeMod || !rendMod) return false;

    frame::g_logEnabled = cfg.logEnabled;
    frame::g_geomStreamCadenceEnabled = cfg.optCullPrep;
    frame::g_skipGeomPreload = cfg.optSkipGeomPreload;

    // Hoist QPC frequency & TSC calibration once at init for geomStreamTick & ragdoll deadline checks.
    frame::g_qpcFreq = qpcFreq();
    frame::g_qpcFreqMs = static_cast<double>(frame::g_qpcFreq) / 1000.0;
    frame::g_qpcToMs = 1000.0 / static_cast<double>(frame::g_qpcFreq);
    frame::g_geomStreamMinIntervalTicks = (frame::g_qpcFreq * 60) / 1000;
    const uint64_t tscPerUs = calibrateTscPerUs();
    if (tscPerUs > 1u) {
        frame::g_streamUseTsc = true;
        frame::g_geomStreamMinIntervalTsc = tscPerUs * 60000ULL;
    } else {
        frame::g_streamUseTsc = false;
        frame::g_geomStreamMinIntervalTsc = 0u;
    }

    uint8_t* exeBase = reinterpret_cast<uint8_t*>(exeMod);
    uint8_t* rendBase = reinterpret_cast<uint8_t*>(rendMod);
    frame::g_origGeomStreamTick =
        reinterpret_cast<frame::FnGeomStreamTick>(rendBase + proffsets::renddx9::kFn_GeomStreamTick);

    int geomStreamOk = 0;
    if (needGeomStream) {
        geomStreamOk = patchRel32CallRva(
            rendBase,
            proffsets::renddx9::kCallSite_GeomStreamTick,
            proffsets::renddx9::kFn_GeomStreamTick,
            reinterpret_cast<const void*>(&frame::hookGeomStreamTick),
            nullptr,
            logFn,
            "Renderer::geomStreamTick") ? 1 : 0;
        if (geomStreamOk) {
            setRenderEndBarrierActive(true);
        }
    }

    if (!cfg.optCullPrep) {
        int okSkel = 0;
        if (cfg.mtEnqueue) {
            frame::initInterpSkel(exeBase);
            okSkel = patchRel32CallRva(
                exeBase,
                proffsets::exe::kCallSite_Skel_ExecAnims,
                proffsets::exe::kFn_Skel_ExecuteAnimations,
                reinterpret_cast<const void*>(&frame::hookSkeletonExecuteAnimations),
                nullptr,
                logFn,
                "Skeleton::executeAnimations") ? 1 : 0;
            frame::g_skelExecAnimsHooked = (okSkel != 0);
        }
        if (logFn) {
            logFn("frame_opt minimal hooks installed: geomStreamTick=%d/1 skelExec=%d/1 (cull=0 mt_enqueue=%d skip_geom_preload=%d)",
                  geomStreamOk, okSkel, cfg.mtEnqueue ? 1 : 0, frame::g_skipGeomPreload ? 1 : 0);
        }
        return (geomStreamOk + okSkel) > 0;
    }

    frame::g_psmGlobalPtr          = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_ParticleManager);
    frame::g_rendererGlobalPtr     = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_Renderer);
    frame::g_fnObjGetAbsPos        = exeBase + proffsets::exe::kFn_Obj_GetAbsPos;
    frame::g_origHandleGasClouds   = reinterpret_cast<frame::FnPlayerFloat>(exeBase + proffsets::exe::kFn_Player_HandleGasClouds);
    frame::g_fnHandleBlurryVision  = reinterpret_cast<frame::FnPlayerFloat>(exeBase + proffsets::exe::kFn_Player_HandleBlurryVis);
    frame::g_fnHasGasCloudImmunity = reinterpret_cast<frame::FnPlayerBool>(exeBase + proffsets::exe::kFn_Player_HasGasImmunity);
    frame::g_gasClouds.reserve(16);

    frame::initInterpSkel(exeBase);

    int ok = geomStreamOk;
    ok += patchRel32CallRva(
        exeBase,
        proffsets::exe::kCallSite_PlayerGasClouds,
        proffsets::exe::kFn_Player_HandleGasClouds,
        reinterpret_cast<const void*>(&frame::hookPlayerHandleGasClouds),
        nullptr,
        logFn,
        "Player::handleGasClouds") ? 1 : 0;

    int okInterp = 0;
    const uintptr_t interpSites[4] = {
        proffsets::exe::kCallSite_FrameInterp_Obj1,
        proffsets::exe::kCallSite_FrameInterp_Obj2,
        proffsets::exe::kCallSite_FrameInterp_Obj3,
        proffsets::exe::kCallSite_FrameInterp_Obj4,
    };
    for (int i = 0; i < 4; ++i) {
        okInterp += patchRel32CallRva(
            exeBase,
            interpSites[i],
            proffsets::exe::kFn_FrameInterp_InterpObj,
            reinterpret_cast<const void*>(&frame::hookFrameInterpObject),
            nullptr,
            logFn,
            "FrameInterp::interpObj") ? 1 : 0;
    }

    const int okSkel = patchRel32CallRva(
        exeBase,
        proffsets::exe::kCallSite_Skel_ExecAnims,
        proffsets::exe::kFn_Skel_ExecuteAnimations,
        reinterpret_cast<const void*>(&frame::hookSkeletonExecuteAnimations),
        nullptr,
        logFn,
        "Skeleton::executeAnimations") ? 1 : 0;
    frame::g_skelExecAnimsHooked = (okSkel != 0);

    // Wave 3B: SpriteParticleRenderer::prepare + flat LSD radix sort
    frame::initSpriteOpt(rendBase);

    int okSprite = 0;
    okSprite += patchRel32CallRva(
        rendBase,
        proffsets::renddx9::kCallSite_PSM_SpritePrep1,
        proffsets::renddx9::kFn_PSM_SpritePrep,
        reinterpret_cast<const void*>(&frame::hookSpriteParticlePrep),
        nullptr,
        logFn,
        "PSM::spritePrep1") ? 1 : 0;
    okSprite += patchRel32CallRva(
        rendBase,
        proffsets::renddx9::kCallSite_PSM_SpritePrep2,
        proffsets::renddx9::kFn_PSM_SpritePrep,
        reinterpret_cast<const void*>(&frame::hookSpriteParticlePrep),
        nullptr,
        logFn,
        "PSM::spritePrep2") ? 1 : 0;

    // Wave 3C & Wave 4A: Soldier animation throttle + RagDoll zero-alloc updateInstances
    frame::initAnimLodOpt(exeBase);

    const int okSoldAnim = patchRel32CallRva(
        exeBase,
        proffsets::exe::kCallSite_Soldier_UpdAnim,
        proffsets::exe::kFn_Soldier_UpdAnimSystems,
        reinterpret_cast<const void*>(&frame::hookSoldierUpdateAnimSystems),
        nullptr,
        logFn,
        "Soldier::updateAnimSystems") ? 1 : 0;

    // Detour directly at function entry (0x007EB560) with a 5-byte JMP so external call-site
    // profilers (bench/hook at 0x0040D2AE) continue to compose cleanly.
    static const uint8_t kRagExpected[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x40};
    const int okRag = patchRel32Jump(
        exeBase + proffsets::exe::kFn_RagDollUpdate,
        kRagExpected, sizeof(kRagExpected),
        reinterpret_cast<const void*>(&frame::hookRagDollUpdateInstances),
        logFn,
        "RagDollTmpl::updateInstances") ? 1 : 0;

    // Wave B4: Sleeping RagDoll quadtree-only + sleeping corpse setAbsTrans skip +
    // Player::handleFrameUpdate hoisted context + FrameInterp postRender/updateGrid fix.
    const int okAnimExtra = frame::installAnimLodExtraHooks(exeBase, logFn);
    const int okFiExtra = frame::installFrameInterpExtraHooks(exeBase, logFn);

    frame::g_pfuPlayerMgrPtr = reinterpret_cast<void**>(exeBase + proffsets::exe::kGlobal_PlayerManager);
    frame::g_pfuHudMgrPtr    = reinterpret_cast<void**>(exeBase + proffsets::exe::kGlobal_HudManager);
    frame::g_pfuSystemPtr    = reinterpret_cast<void**>(exeBase + frame::kGlobal_System);
    frame::g_pfuPostProcPtr  = reinterpret_cast<void**>(exeBase + frame::kGlobal_PostProcFW);
    frame::g_pfuIsDedPtr     = exeBase + frame::kGlobal_IsDedicated;
    static const uint8_t kPfuExpected[5] = {0x55, 0x8B, 0xEC, 0x53, 0x56};
    const int okPfu = patchDetourWithTrampoline(
        exeBase + frame::kFn_Player_FrameUpdate,
        kPfuExpected, sizeof(kPfuExpected),
        reinterpret_cast<const void*>(&frame::hookPlayerFrameUpdate),
        reinterpret_cast<void**>(&frame::g_origPlayerFrameUpdate),
        frame::g_playerStubPage, frame::g_playerStubUsed,
        logFn,
        "Player::handleFrameUpdate") ? 1 : 0;
    if (frame::g_playerStubPage) {
        protectExecStubReadOnly(frame::g_playerStubPage);
    }

    logFn("frame_opt hooks installed: %d/2 (gasClouds + geomStreamTick, skip_geom_preload=%d), interpObj=%d/4, skelExec=%d/1, spritePrep=%d/2, soldAnim=%d/1, ragUpd=%d/1, waveB4(animExtra=%d/2 fiExtra=%d/3 pfu=%d/1)",
          ok, frame::g_skipGeomPreload ? 1 : 0, okInterp, okSkel, okSprite, okSoldAnim, okRag, okAnimExtra, okFiExtra, okPfu);
    return (ok + okInterp + okSkel + okSprite + okSoldAnim + okRag + okAnimExtra + okFiExtra + okPfu) > 0;
}

void shutdownFrameOpt() {
    frame::shutdownInterpSkel();
}

bool isSkelExecAnimsHooked() noexcept {
    return frame::g_skelExecAnimsHooked;
}

void setFrameOptInterpGuards(bool enabled) {
    frame::setInterpGuards(enabled);
}

void resetFrameCaches() {
    frame::resetInterpSkelCaches();
    frame::resetAnimLodCaches();
    frame::resetSpriteOptCaches();
    frame::g_streamHasLast = false;
    frame::g_lastStreamTs = 0u;
    frame::g_gasClouds.clear();
    frame::g_lastGasScanFrame = 0xFFFFFFFFu;
    frame::g_lastGasVecFirst = nullptr;
    frame::g_lastGasVecLast = nullptr;
    frame::g_pfuCacheFrame = 0xFFFFFFFFu;
    frame::g_pfuContextReady = false;
    frame::g_pfuLocalPlayer = nullptr;
}

void logFrameOptStats(LogFn logFn) {
    const frame::InterpSkelStats is = frame::getInterpSkelStats();
    if (!logFn || (frame::g_statGasCalls == 0 && frame::g_statStreamRun == 0 &&
                   frame::g_statStreamSkip == 0 && is.interpVisited == 0)) return;
    const double origGsMs = frame::g_qpcToMs;
    const double origGsAvg = frame::g_statStreamRun ? (frame::g_ticksOrigGeomStream * origGsMs / frame::g_statStreamRun) : 0.0;
    const double origGsMax = frame::g_maxTicksOrigGeomStream * origGsMs;
    logFn("frame_opt stats: gasClouds(calls=%llu scans=%llu empty=%llu cached=%llu blurs=%llu) "
          "geomStream(run=%llu skip=%llu skip_geom_preload=%d origAvg=%.3fms origMax=%.3fms) interpObj(vis=%llu skipSame=%llu transOnly=%llu slerp=%llu tp3d=%llu fastVert=%llu) "
          "skelExec(calls=%u bones=%u cSkip=%u nlerp=%u slerp=%u)",
          static_cast<unsigned long long>(frame::g_statGasCalls),
          static_cast<unsigned long long>(frame::g_statGasScans),
          static_cast<unsigned long long>(frame::g_statGasEmptySkips),
          static_cast<unsigned long long>(frame::g_statGasCachedRuns),
          static_cast<unsigned long long>(frame::g_statGasBlursTriggered),
          static_cast<unsigned long long>(frame::g_statStreamRun),
          static_cast<unsigned long long>(frame::g_statStreamSkip),
          frame::g_skipGeomPreload ? 1 : 0,
          origGsAvg, origGsMax,
          static_cast<unsigned long long>(is.interpVisited),
          static_cast<unsigned long long>(is.interpSkipSame),
          static_cast<unsigned long long>(is.interpTransOnly),
          static_cast<unsigned long long>(is.interpFullSlerp),
          static_cast<unsigned long long>(is.interp3dTeleports),
          static_cast<unsigned long long>(is.interpFastVertSaved),
          is.skelExecCalls,
          is.skelBones,
          is.skelConstSkip,
          is.skelNlerp,
          is.skelFullSlerp);
    const frame::SpriteStats sp = frame::getSpriteStats();
    const frame::AnimLodStats al = frame::getAnimLodStats();
    const double spriteTotalMs = static_cast<double>(sp.ticksPrep) * frame::g_qpcToMs;
    logFn("frame_opt wave3/4 stats: spritePrep(calls=%llu totalMs=%.1f visEmits=%llu particles=%llu) soldAnim(run=%llu skip=%llu ragSkip=%llu) ragDoll(calls=%llu runA=%llu runS=%llu skipA=%llu skipS=%llu)",
          static_cast<unsigned long long>(sp.prepCalls),
          spriteTotalMs,
          static_cast<unsigned long long>(sp.emittersVis),
          static_cast<unsigned long long>(sp.particles),
          static_cast<unsigned long long>(al.soldRun),
          static_cast<unsigned long long>(al.soldSkip),
          static_cast<unsigned long long>(al.soldRagSkip),
          static_cast<unsigned long long>(al.ragCalls),
          static_cast<unsigned long long>(al.ragRunAwake),
          static_cast<unsigned long long>(al.ragRunSleep),
          static_cast<unsigned long long>(al.ragSkipAwake),
          static_cast<unsigned long long>(al.ragSkipSleep));
    frame::logAnimLodExtraStats(logFn);
    frame::logFrameInterpExtraStats(logFn);
    frame::logSpriteOptStats(logFn);
    logFn("waveB4 playerFrameUpdate stats: calls=%llu fast=%llu fallback=%llu",
          static_cast<unsigned long long>(frame::g_statPfuCalls),
          static_cast<unsigned long long>(frame::g_statPfuFastPath),
          static_cast<unsigned long long>(frame::g_statPfuFallback));
}

} // namespace propti
