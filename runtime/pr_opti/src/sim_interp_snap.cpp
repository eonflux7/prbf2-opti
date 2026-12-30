#include "sim_opt_internal.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <iterator>

#include "frame_opt.h"

namespace propti::sim {

uint8_t* g_exeBase = nullptr;
uint8_t* g_rendBase = nullptr;
bool g_logEnabled = false;
FnVecResize g_fnPtrVecResize = nullptr;
void** g_gameLogicPtr = nullptr;
uint32_t* g_cidSoldierPtr = nullptr;

namespace {

// ===========================================================================
// 3. Option 4B: Fast BF2FrameInterpolator::update + snapshotObject
// ===========================================================================

struct ExeFlagPredicator {
    void* vptr;
    uint32_t mask;
    uint32_t mode;
};

using FnExeOpNew = void* (__cdecl *)(size_t);
FnExeOpNew g_fnExeOpNew = nullptr;

void** g_playerMgrPtr = nullptr;
void** g_objectMgrPtr = nullptr;
void** g_rendererPtr = nullptr;
void*  g_exeFlagPredVtbl = nullptr;
uint32_t* g_cidCamPtr = nullptr;
uint32_t* g_cidFreeCamPtr = nullptr;
uint32_t* g_cidRotBundlePtr = nullptr;
uint32_t* g_iidIObjectPtr = nullptr;

uint64_t g_statFiUpdates = 0;
uint64_t g_statFiNodes = 0;
uint64_t g_statFiSnapshots = 0;
uint64_t g_statFiParentSoldiers = 0;
uint64_t g_statFiStationaryPcos = 0;
int64_t  g_ticksFiTotal = 0;
// Default false: pr_opti stays 100% vanilla retail unless pr_qol explicitly opts in
// via PrOpti_SetFrameInterpGuards(1) when fix_frame_interp_guards = 1.
std::atomic<bool> g_simFrameInterpGuards{false};

inline Mat4* ensureInterpMat(uint8_t* objBytes) {
    Mat4* dst = *reinterpret_cast<Mat4**>(objBytes + 0x08);
    if (!dst && g_fnExeOpNew) {
        dst = static_cast<Mat4*>(g_fnExeOpNew(sizeof(Mat4)));
        *reinterpret_cast<Mat4**>(objBytes + 0x08) = dst;
    }
    return dst;
}

void snapshotObjectFast(void* object, uint32_t cidCam, uint32_t cidFreeCam,
                        uint32_t cidRotBundle, uint32_t cidSoldier) {
    using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
    using FnGetMat = const Mat4* (__attribute__((thiscall)) *)(void*);

    for (void* cur = object; cur != nullptr; ) {
        ++g_statFiNodes;
        auto* ob = static_cast<uint8_t*>(cur);
        void** oVt = vtblOf(cur);
        void* child = reinterpret_cast<FnGetPtr>(oVt[0xEC / 4])(cur);
        void* sibling = *reinterpret_cast<void* const*>(ob + 0x2C);
        void* geom = *reinterpret_cast<void* const*>(ob + 0x38);
        void* tmpl = *reinterpret_cast<void* const*>(ob + 0x14);
        const TmplRotCacheEntry* tc = tmpl
            ? &lookupTmplRotCached(g_sharedTmplRotCache, tmpl, cidRotBundle)
            : nullptr;

        if (!child && !sibling && !geom) {
            if (!tc || (tc->classId != cidCam && tc->classId != cidFreeCam)) {
                return; // matches retail early return
            }
        }

        void* parent = *reinterpret_cast<void* const*>(ob + 0x28);
        if (parent) {
            if (tc) {
                const bool isParentSoldier = (cidSoldier != 0 && tc->classId == cidSoldier);
                if (tc->isRotBundle || isParentSoldier) {
                    if (Mat4* dst = ensureInterpMat(ob)) {
                        const Mat4* rel = reinterpret_cast<FnGetMat>(oVt[0xE4 / 4])(cur);
                        copyMat4Sse(dst, rel);
                        ++g_statFiSnapshots;
                        if (isParentSoldier) ++g_statFiParentSoldiers;
                    }
                }
            }
        } else {
            if (Mat4* dst = ensureInterpMat(ob)) {
                const Mat4* absMat = reinterpret_cast<FnGetMat>(oVt[0x80 / 4])(cur);
                copyMat4Sse(dst, absMat);
                ++g_statFiSnapshots;
            }
        }

        if (child) {
            snapshotObjectFast(child, cidCam, cidFreeCam, cidRotBundle, cidSoldier);
        }
        cur = sibling;
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookFrameInterpUpdate(FrameInterpRaw* self, int ticks) {
    if (!self || !self->enabled) return;

    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    self->ticks = ticks;
    g_fnPtrVecResize(&self->objects, 0u, 0u);

    using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
    using FnGetU32 = uint32_t (__attribute__((thiscall)) *)(void*);

    void* pm = g_playerMgrPtr ? *g_playerMgrPtr : nullptr;
    void* localPlayer = pm ? reinterpret_cast<FnGetPtr>(vtblOf(pm)[0x30 / 4])(pm) : nullptr;
    void* localVeh = localPlayer ? reinterpret_cast<FnGetPtr>(vtblOf(localPlayer)[0x44 / 4])(localPlayer) : nullptr;
    void* localVehicleRoot = localVeh ? getRootParentInline(localVeh) : nullptr;

    void* renderer = g_rendererPtr ? *g_rendererPtr : nullptr;
    void* view = renderer ? reinterpret_cast<FnGetPtr>(vtblOf(renderer)[0x48 / 4])(renderer) : nullptr;
    void* objMgr = g_objectMgrPtr ? *g_objectMgrPtr : nullptr;
    if (!view || !objMgr) return;

    ExeFlagPredicator pred{g_exeFlagPredVtbl, 0x0100000Au, 0u};
    void* frustum = reinterpret_cast<FnGetPtr>(vtblOf(view)[0x74 / 4])(view);
    using FnGetFromGrid = void (__attribute__((thiscall)) *)(void*, void*, void*, void*, uint8_t, float, float);
    reinterpret_cast<FnGetFromGrid>(vtblOf(objMgr)[0x40 / 4])(objMgr, frustum, &self->objects, &pred, 1u, 0.0f, 0.0f);

    const uint32_t cidCam = g_cidCamPtr ? *g_cidCamPtr : 0u;
    const uint32_t cidFreeCam = g_cidFreeCamPtr ? *g_cidFreeCamPtr : 0u;
    const uint32_t cidRotBundle = g_cidRotBundlePtr ? *g_cidRotBundlePtr : 0u;
    const bool useInterpGuards = g_simFrameInterpGuards.load(std::memory_order_relaxed);
    const uint32_t cidSoldier = (useInterpGuards && g_cidSoldierPtr) ? *g_cidSoldierPtr : 0u;

    for (void** it = self->objects.first; it != self->objects.last; ++it) {
        if (*it != localVehicleRoot) {
            snapshotObjectFast(*it, cidCam, cidFreeCam, cidRotBundle, cidSoldier);
        }
    }

    // Retail BF2FrameInterpolator queries ObjectFlagPredicator(0x0100000A), which requires
    // OFHasMobilePhysics (0x8) and therefore excludes 134/135 PR fixed weapons / emplacements
    // (root PCO hasMobilePhysics 0). When fix_frame_interp_guards is active, snapshot remote
    // occupied stationary roots (root + visible + !disabled + !OFHasMobilePhysics) so their
    // child RotationalBundles and seated soldiers interpolate smoothly at render framerate.
    if (useInterpGuards && pm) {
        struct PlayerListNode {
            PlayerListNode* next;
            PlayerListNode* prev;
            void* player;
        };
        const auto* pmBytes = static_cast<const uint8_t*>(pm);
        const PlayerListNode* head = *reinterpret_cast<PlayerListNode* const*>(
            pmBytes + proffsets::exe::kPlayerMgr_PlayersHeadOff);
        const uint32_t listSize = *reinterpret_cast<const uint32_t*>(
            pmBytes + proffsets::exe::kPlayerMgr_PlayersSizeOff);
        if (head && listSize > 0u && listSize <= 256u) {
            void* seenRoots[32];
            uint32_t seenCount = 0u;
            uint32_t guard = 0u;
            for (const PlayerListNode* cur = head->next;
                 cur && cur != head && guard < listSize;
                 cur = cur->next, ++guard) {
                void* p = cur->player;
                if (!p || p == localPlayer) continue;
                void* veh = reinterpret_cast<FnGetPtr>(vtblOf(p)[0x44 / 4])(p);
                if (!veh) continue;
                void* root = getRootParentInline(veh);
                if (!root || root == localVehicleRoot) continue;
                const uint32_t rFlags = *reinterpret_cast<const uint32_t*>(
                    static_cast<const uint8_t*>(root) + 0x04);
                // Strictly stationary (!0x8) visible (0x2) live (!0x1) root (0x01000000) -> disjoint from self->objects
                if ((rFlags & 0x0100000Bu) != 0x01000002u) continue;
                bool dup = false;
                for (uint32_t s = 0u; s < seenCount; ++s) {
                    if (seenRoots[s] == root) { dup = true; break; }
                }
                if (dup) continue;
                if (seenCount < 32u) seenRoots[seenCount++] = root;
                snapshotObjectFast(root, cidCam, cidFreeCam, cidRotBundle, cidSoldier);
                ++g_statFiStationaryPcos;
            }
        }
    }

    if (localPlayer) {
        bool isFreeCam = false;
        if (localVeh) {
            void* tmpl = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(localVeh) + 0x14);
            if (tmpl && reinterpret_cast<FnGetU32>(vtblOf(tmpl)[0x10 / 4])(tmpl) == cidFreeCam) {
                isFreeCam = true;
            }
        }
        if (isFreeCam) {
            void* cam = reinterpret_cast<FnGetPtr>(vtblOf(localPlayer)[0x17C / 4])(localPlayer);
            if (cam) {
                using FnQI = void* (__attribute__((thiscall)) *)(void*, uint32_t);
                const uint32_t iidObj = g_iidIObjectPtr ? *g_iidIObjectPtr : 0;
                void* camObj = reinterpret_cast<FnQI>(vtblOf(cam)[0x0C / 4])(cam, iidObj);
                if (camObj) snapshotObjectFast(camObj, cidCam, cidFreeCam, cidRotBundle, cidSoldier);
            }
        } else if (localVehicleRoot) {
            snapshotObjectFast(localVehicleRoot, cidCam, cidFreeCam, cidRotBundle, cidSoldier);
        }
    }

    ++g_statFiUpdates;
    if (g_logEnabled) g_ticksFiTotal += (qpcNow() - t0);
}

bool installFrameInterpUpdateDetour(uint8_t* exeBase, SimOptLogFn logFn) {
    static const uint8_t kExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x04, 0x01, 0x00, 0x00};
    return patchRel32Jump(exeBase + proffsets::exe::kFn_FrameInterpUpdate,
                          kExpected, sizeof(kExpected),
                          reinterpret_cast<const void*>(&hookFrameInterpUpdate),
                          logFn, "FrameInterp::update");
}

} // namespace

} // namespace propti::sim

namespace propti {

bool installSimOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, SimOptLogFn logFn) {
    if (!cfg.optSimOpt || !exeMod || !rendMod) return false;

    using namespace sim;
    using namespace proffsets::exe;

    g_logEnabled = cfg.logEnabled;
    g_exeBase = reinterpret_cast<uint8_t*>(exeMod);
    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);

    g_fnPtrVecResize  = reinterpret_cast<FnVecResize>(g_exeBase + kFn_PtrVec_Resize);
    g_fnExeOpNew      = reinterpret_cast<FnExeOpNew>(g_exeBase + kFn_Exe_OpNew);
    g_gameLogicPtr    = reinterpret_cast<void**>(g_exeBase + kGlobal_GameLogic);
    g_cidSoldierPtr   = reinterpret_cast<uint32_t*>(g_exeBase + kGlobal_CID_SoldierTemplate);

    g_playerMgrPtr    = reinterpret_cast<void**>(g_exeBase + kGlobal_PlayerManager);
    g_objectMgrPtr    = reinterpret_cast<void**>(g_exeBase + kGlobal_ObjectManager);
    g_rendererPtr     = reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_RendererBase);
    g_exeFlagPredVtbl = g_exeBase + kVtable_ExeFlagPredicator;
    g_cidCamPtr       = reinterpret_cast<uint32_t*>(g_exeBase + kGlobal_CID_CameraTemplate);
    g_cidFreeCamPtr   = reinterpret_cast<uint32_t*>(g_exeBase + kGlobal_CID_FreeCamTemplate);
    g_cidRotBundlePtr = reinterpret_cast<uint32_t*>(g_exeBase + kGlobal_CID_RotBundleTmpl);
    g_iidIObjectPtr   = reinterpret_cast<uint32_t*>(g_exeBase + kGlobal_IID_IObject);

    initSimPhysNodes(g_exeBase);

    const int omOk = installObjMgrUpdateHooks(g_exeBase, logFn);
    const int pnOk = installPhysNodeMgrHooks(g_exeBase, logFn);
    const int fiOk = installFrameInterpUpdateDetour(g_exeBase, logFn) ? 1 : 0;

    if (logFn) {
        logFn("sim_opt Wave 5 hooks installed: objMgr=%d/5 physNode=%d/3 frameInterpUpd=%d/1",
              omOk, pnOk, fiOk);
    }
    return (omOk > 0 || pnOk > 0 || fiOk > 0);
}

void setSimFrameInterpGuards(bool enabled) {
    sim::g_simFrameInterpGuards.store(enabled, std::memory_order_release);
}

void resetSimCaches() {
    sim::resetSimPhysNodeCaches();
}

void logSimOptStats(SimOptLogFn logFn) {
    if (!logFn || (!sim::hasSimPhysNodeStats() && sim::g_statFiUpdates == 0)) return;
    const double toMs = 1000.0 / static_cast<double>(qpcFreq());
    sim::logSimPhysNodeStats(logFn, toMs);
    sim::logSimPhysNodeAndFiStats(logFn, toMs,
                                  sim::g_statFiUpdates, sim::g_ticksFiTotal,
                                  sim::g_statFiNodes, sim::g_statFiSnapshots,
                                  sim::g_statFiParentSoldiers,
                                  sim::g_statFiStationaryPcos);
}

} // namespace propti
