#include "sim_opt_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "lifecycle.h"

namespace propti::sim {

namespace {

struct RbNode {
    RbNode* left;
    RbNode* parent;
    RbNode* right;
    uint32_t key;
    void* value;
    uint8_t color;
    uint8_t isnil;
};

struct ListNode {
    ListNode* next;
    ListNode* prev;
    void* value;
};

// ===========================================================================
// 1. ObjectManager::updateObjects flat dense array + dormant EffectBundle skip
// ===========================================================================

using FnObjMgrUpdateObjects = void (__attribute__((thiscall)) *)(void*, float, uint32_t, uint32_t);
using FnObjMgrObjArg        = void (__attribute__((thiscall)) *)(void*, void*);
using FnObjMgrVoid          = void (__attribute__((thiscall)) *)(void*);
using FnObjMgrCheckMsgs     = void (__attribute__((thiscall)) *)(void*, float);
using FnGetTickCount        = uint32_t (__cdecl *)();
using FnEbTmplPropsUsed     = uint8_t (__attribute__((thiscall)) *)(const void*);

// Verified retail PRBF2.exe v1.9.0.1 RVAs (Wave C4 + Wave D4)
constexpr uintptr_t kFn_EbTmpl_PropsUsedRva            = 0x27EB30u; // 0x0067EB30
constexpr uintptr_t kFn_FindOwningPCORva               = 0x040060u; // 0x00440060
constexpr uintptr_t kFn_ObjMgr_FrameUpdatesRva         = 0x3266F0u; // 0x007266F0 (vtable +0x2C)
constexpr uintptr_t kFn_ObjMgr_FrameUpdateHelperRva    = 0x326140u; // 0x00726140 ([om+0x14C] > 0)
constexpr int       kSlot_ObjMgr_AddFrameUpdate        = 0xF8 / 4;
constexpr uintptr_t kFn_ObjMgr_AddFrameUpdateRva       = 0x324720u; // 0x00724720
constexpr int       kSlot_ObjMgr_RemFrameUpdate        = 0xFC / 4;
constexpr uintptr_t kFn_ObjMgr_RemFrameUpdateRva       = 0x324760u; // 0x00724760
constexpr int       kSlot_PhysNodeMgr_PostFrameUpdate  = 0x24 / 4;
constexpr uintptr_t kFn_PhysNodeMgr_PostFrameUpdateRva = 0x2FED50u; // 0x006FED50
constexpr uintptr_t kGlobal_PhysPostFrameFlagRva       = 0x579B8Cu; // 0x00979B8C (uint8_t)
constexpr uintptr_t kGlobal_PhysPostFrameAuxMgrRva     = 0x605F90u; // 0x00A05F90 (void*)
constexpr uintptr_t kFn_NullPredict1Rva                = 0x1AB2A0u; // 0x005AB2A0 (ICF ret 4: 0x008C7024, 0x008FCCFC)
constexpr uintptr_t kFn_NullPredict2Rva                = 0x17F33Au; // 0x0057F33A (ICF ret 4: 0x008C718C)
constexpr uintptr_t kGlobal_GameClockRva               = 0x5A7420u; // 0x009A7420 (double)

// Verified retail concrete PhysicsNode vtables (PRBF2.exe v1.9.0.1)
constexpr uintptr_t kVt_PhysNode_0Rva      = 0x50A788u; // 0x0090A788
constexpr uintptr_t kVt_PhysNode_1Rva      = 0x50AB10u; // 0x0090AB10
constexpr uintptr_t kVt_PhysNode_2Rva      = 0x50B050u; // 0x0090B050
constexpr uintptr_t kVt_PhysNode_3Rva      = 0x517578u; // 0x00917578
constexpr uintptr_t kVt_PhysNode_BaseRva   = 0x517DF8u; // 0x00917DF8 (Static/base: sep=0, upd=ret4)
constexpr uintptr_t kVt_PhysNode_StdRva    = 0x517FD8u; // 0x00917FD8 (PhysicsNode)
constexpr uintptr_t kVt_PhysNode_RotRva    = 0x518278u; // 0x00918278 (RotationalPointPhysicsNode)
constexpr uintptr_t kVt_PhysNode_SolRva    = 0x5184D0u; // 0x009184D0 (Point/SoldierPhysicsNode)
constexpr uintptr_t kFn_PhysGetEnabledRva  = 0x282A70u; // 0x00682A70: mov al, [ecx+0x0C]; ret
constexpr uintptr_t kFn_PhysGetObjectRva   = 0x28ABC0u; // 0x0068ABC0: mov eax, [ecx+0x10]; ret
constexpr uintptr_t kFn_PhysGetSepRva      = 0x282B40u; // 0x00682B40: mov al, [ecx+0x60]; ret
constexpr uintptr_t kFn_PhysRetFalseRva    = 0x1AB2B0u; // 0x005AB2B0: xor al, al; ret
constexpr uintptr_t kFn_PhysRetNoopRva     = 0x43D270u; // 0x0083D270: ret

using FnFindOwningPCO = void* (__attribute__((thiscall)) *)(void*);

FnObjMgrUpdateObjects g_origUpdateObjects = nullptr;
FnObjMgrObjArg        g_origAddToUpdate = nullptr;
FnObjMgrObjArg        g_origRemFromUpdate = nullptr;
FnObjMgrObjArg        g_origUnregister = nullptr;
FnObjMgrVoid          g_origDeleteAllReg = nullptr;
FnObjMgrCheckMsgs     g_fnCheckMessages = nullptr;
FnGetTickCount        g_fnGetTickCount = nullptr;
FnEbTmplPropsUsed     g_fnEbTmplPropsUsed = nullptr;
FnFindOwningPCO       g_fnFindOwningPCO = nullptr;

void* g_effectBundleVtbl = nullptr;
void* g_fnObjGetAbsPos = nullptr;
void* g_fnObjGetUpdateFreqType = nullptr;
void** g_exeTerrainPtr = nullptr;
float** g_cullUpdateFactorPtr = nullptr;
uint32_t g_cidEngine = 0;
uint32_t g_cidFireArm = 0;
uint32_t g_cidEffectBundle = 0;
uint32_t g_cidAirDraftEff = 0;
uint32_t g_cidWheelEff = 0;

struct HotUpdateEntry {
    void* obj;                  // +0x00 (nullptr indicates tombstone)
    uint32_t id;                // +0x04
    uint32_t metaIdx;           // +0x08 (index into g_ebMeta, or 0xFFFFFFFFu for non-EBs)
    uint8_t isEb;               // +0x0C
    uint8_t usesBaseFreqGetter; // +0x0D (1 if vtable[+0xBC] == Object::getUpdateFrequencyType -> [obj+0x128])
    uint8_t isExemptFar;        // +0x0E
    uint8_t ebCanBeDormant;     // +0x0F (mirrored from EbMeta for prefetch without cold load)
};
static_assert(sizeof(HotUpdateEntry) == 16, "HotUpdateEntry must be 16 bytes");

struct EbMeta {
    void* ebExpectedParent; // for EffectBundle reparent guard
    const void* ebConstTmpl;
    void* ebConstInstFirst;
    void* ebConstInstLast;
    uintptr_t ebConstInstHash;
    float ebWaterMin;       // tmpl +0x388 (valid when ebWaterMode == 2)
    float ebWaterMax;       // tmpl +0x38C
    float ebLastX;          // cached dry-land position
    float ebLastY;
    float ebLastZ;
    uint8_t ebCanBeDormant; // 0=never, 1=water disabled (waterMin<0), 2=water enabled + !tmpl[0x3F0]
    uint8_t ebParentIsSoldier;
    uint8_t ebWaterDryCached;
    uint8_t ebConstState;   // 0=unknown, 1=not eligible, 2=eligible (need 1 init tick), 3=eligible & applied
};

struct EbTmplPropsCacheSlot {
    const void* tmpl;
    uint8_t canSkipConst; // 1 iff waterMin < 0.0f && tmpl[0x3F0] == 0 && !effectPropertiesUsed(tmpl+0x22C)
};

std::vector<EbTmplPropsCacheSlot> g_ebTmplPropsCache;
size_t g_ebTmplPropsCacheCount = 0;

bool queryEbTmplConstSkip(const void* tmpl) {
    if (!tmpl || !g_fnEbTmplPropsUsed) return false;
    if (g_ebTmplPropsCache.empty()) {
        g_ebTmplPropsCache.resize(256u);
        g_ebTmplPropsCacheCount = 0;
    } else if (g_ebTmplPropsCacheCount * 2u >= g_ebTmplPropsCache.size()) {
        const size_t newCap = g_ebTmplPropsCache.size() * 2u;
        std::vector<EbTmplPropsCacheSlot> grown(newCap);
        const size_t newMask = newCap - 1u;
        for (const auto& s : g_ebTmplPropsCache) {
            if (!s.tmpl) continue;
            size_t idx = ((reinterpret_cast<uintptr_t>(s.tmpl) >> 4) * 2654435761u) & newMask;
            while (grown[idx].tmpl) idx = (idx + 1u) & newMask;
            grown[idx] = s;
        }
        g_ebTmplPropsCache.swap(grown);
    }

    const size_t mask = g_ebTmplPropsCache.size() - 1u;
    size_t idx = ((reinterpret_cast<uintptr_t>(tmpl) >> 4) * 2654435761u) & mask;
    while (g_ebTmplPropsCache[idx].tmpl != nullptr) {
        if (g_ebTmplPropsCache[idx].tmpl == tmpl) {
            return g_ebTmplPropsCache[idx].canSkipConst != 0u;
        }
        idx = (idx + 1u) & mask;
    }

    const auto* tb = static_cast<const uint8_t*>(tmpl);
    const float waterMin = *reinterpret_cast<const float*>(tb + 0x388);
    const bool ok = (waterMin < 0.0f) && (tb[0x3F0] == 0u) && (g_fnEbTmplPropsUsed(tb + 0x22C) == 0u);
    g_ebTmplPropsCache[idx].tmpl = tmpl;
    g_ebTmplPropsCache[idx].canSkipConst = ok ? 1u : 0u;
    ++g_ebTmplPropsCacheCount;
    return ok;
}

struct PendingMidAdd {
    uint32_t id;
    uint32_t seq;
    void* obj;
};

void* g_trackedObjMgr = nullptr;
std::vector<HotUpdateEntry> g_flatUpdate;
std::vector<HotUpdateEntry> g_mergeUpdateBuf;
std::vector<EbMeta> g_ebMeta;
std::vector<EbMeta> g_compactMetaBuf;
std::vector<uint32_t> g_nonEbIndices;
std::vector<PendingMidAdd> g_pendingMidAdds;
uint32_t g_pendingMidAddSeq = 0;
uint32_t g_sweepPhase = 0u;
uint32_t g_simResetGen = 0u;
bool g_flatDirty = true;
bool g_nonEbDirty = false;
uint32_t g_flatLiveCount = 0;
uint32_t g_flatTombstones = 0;

// Telemetry
uint64_t g_statUpdTicks = 0;
uint64_t g_statUpdRebuilds = 0;
uint64_t g_statUpdIncAdd = 0;
uint64_t g_statUpdIncRem = 0;
uint64_t g_statUpdEbDormantSkip = 0;
uint64_t g_statUpdEbConstSkip = 0;
uint64_t g_statUpdEbConstRejWater = 0;
uint64_t g_statUpdEbConstRejProps = 0;
uint64_t g_statUpdEbConstRejKeep = 0;
uint64_t g_statUpdEbConstRejTtl = 0;
uint64_t g_statUpdEbConstRejCache = 0;
uint64_t g_statUpdEbConstRejInit = 0;
uint64_t g_statUpdEbActiveCall = 0;
uint64_t g_statUpdEbActWater = 0;
uint64_t g_statUpdEbActKeep = 0;
uint64_t g_statUpdEbActTtl = 0;
uint64_t g_statUpdEbActInst = 0;
uint64_t g_statUpdEbActPlay = 0;
uint64_t g_statUpdOtherCall = 0;
uint64_t g_statUpdDistSkip = 0;
uint64_t g_statUpdFlag1Skip = 0;
int64_t  g_ticksUpdTotal = 0;

HotUpdateEntry buildFlatEntry(uint32_t id, void* obj, uint32_t reuseMetaIdx = 0xFFFFFFFFu) {
    HotUpdateEntry e{};
    e.obj = obj;
    e.id = id;
    e.metaIdx = 0xFFFFFFFFu;
    e.isEb = 0u;
    e.usesBaseFreqGetter = 0u;
    e.isExemptFar = 0u;
    e.ebCanBeDormant = 0u;

    void** oVt = vtblOf(obj);
    e.usesBaseFreqGetter = (g_fnObjGetUpdateFreqType && oVt[0xBC / 4] == g_fnObjGetUpdateFreqType) ? 1u : 0u;
    void* tmpl = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(obj) + 0x14);
    uint32_t cid = 0;
    if (tmpl) {
        using FnGetU32 = uint32_t (__attribute__((thiscall)) *)(void*);
        cid = reinterpret_cast<FnGetU32>(vtblOf(tmpl)[0x10 / 4])(tmpl);
    }

    e.isExemptFar = (cid == g_cidEngine || cid == g_cidFireArm || cid == g_cidEffectBundle ||
                     cid == g_cidAirDraftEff || cid == g_cidWheelEff) ? 1u : 0u;

    if (oVt == g_effectBundleVtbl && tmpl) {
        e.isEb = 1u;
        EbMeta meta{};
        // Water-depth trigger: tmpl->m_field2D8 (+0x388) < 0.0f disables water check;
        // when >= 0.0f and tmpl[0x3F0] == 0, dormant dry-land bundles can be skipped safely
        // by verifying waterDepth = g_terrain->getWaterLevel(pos) - pos.y outside [waterMin, waterMax]
        // (verified PRBF2.exe 0x006434DE..0x00643625).
        const auto* tmplBytes = static_cast<const uint8_t*>(tmpl);
        const float waterMin = *reinterpret_cast<const float*>(tmplBytes + 0x388);
        const float waterMax = *reinterpret_cast<const float*>(tmplBytes + 0x38C);
        const uint8_t hasTail3F0 = tmplBytes[0x3F0];
        if (waterMin < 0.0f || hasTail3F0 == 0) {
            meta.ebCanBeDormant = (waterMin < 0.0f) ? 1u : 2u;
            meta.ebWaterMin = waterMin;
            meta.ebWaterMax = waterMax;
            void* parent = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(obj) + 0x28);
            meta.ebExpectedParent = parent;
            if (meta.ebCanBeDormant == 2u && parent && g_cidSoldierPtr) {
                void* pTmpl = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(parent) + 0x14);
                if (pTmpl) {
                    using FnGetU32 = uint32_t (__attribute__((thiscall)) *)(void*);
                    if (reinterpret_cast<FnGetU32>(vtblOf(pTmpl)[0x10 / 4])(pTmpl) == *g_cidSoldierPtr) {
                        meta.ebParentIsSoldier = 1u;
                    }
                }
            }
        }
        e.ebCanBeDormant = meta.ebCanBeDormant;
        if (reuseMetaIdx != 0xFFFFFFFFu && reuseMetaIdx < g_ebMeta.size()) {
            g_ebMeta[reuseMetaIdx] = meta;
            e.metaIdx = reuseMetaIdx;
        } else {
            e.metaIdx = static_cast<uint32_t>(g_ebMeta.size());
            g_ebMeta.push_back(meta);
        }
    }
    return e;
}

inline void rebuildNonEbIndices() {
    g_nonEbIndices.clear();
    const size_t n = g_flatUpdate.size();
    for (size_t i = 0; i < n; ++i) {
        if (g_flatUpdate[i].obj != nullptr && !g_flatUpdate[i].isEb) {
            g_nonEbIndices.push_back(static_cast<uint32_t>(i));
        }
    }
}

void rebuildFlatUpdate(void* objMgr) {
    g_trackedObjMgr = objMgr;
    g_flatUpdate.clear();
    g_ebMeta.clear();
    g_ebTmplPropsCache.clear();
    g_ebTmplPropsCacheCount = 0;
    g_nonEbIndices.clear();
    const uint8_t* om = static_cast<const uint8_t*>(objMgr);
    RbNode* head = *reinterpret_cast<RbNode* const*>(om + 0x4C);
    const uint32_t mapSize = *reinterpret_cast<const uint32_t*>(om + 0x50);
    if (g_flatUpdate.capacity() < mapSize + 128u) {
        g_flatUpdate.reserve(mapSize + 256u);
    }
    if (g_ebMeta.capacity() < mapSize + 64u) {
        g_ebMeta.reserve(mapSize + 128u);
    }
    if (g_nonEbIndices.capacity() < (mapSize / 4u) + 64u) {
        g_nonEbIndices.reserve((mapSize / 4u) + 128u);
    }

    const uint32_t maxIter = std::min<uint32_t>(
        std::max<uint32_t>(mapSize * 2u + 64u, 4096u), 1048576u);
    uint32_t guard = 0u;
    RbNode* it = head ? head->left : nullptr;
    while (it && it != head && guard < maxIter) {
        ++guard;
        if (it->value) {
            const uint32_t idx = static_cast<uint32_t>(g_flatUpdate.size());
            HotUpdateEntry e = buildFlatEntry(it->key, it->value);
            if (!e.isEb) {
                g_nonEbIndices.push_back(idx);
            }
            g_flatUpdate.push_back(e);
        }
        if (!it->isnil) {
            it = vc71NextNode<RbNode, &RbNode::isnil>(it);
        } else {
            break;
        }
    }
    g_flatLiveCount = static_cast<uint32_t>(g_flatUpdate.size());
    g_flatTombstones = 0;
    g_pendingMidAdds.clear();
    g_pendingMidAddSeq = 0;
    g_flatDirty = false;
    g_nonEbDirty = false;
    ++g_statUpdRebuilds;
}

void compactFlatUpdate() {
    g_compactMetaBuf.clear();
    if (g_compactMetaBuf.capacity() < g_ebMeta.size()) {
        g_compactMetaBuf.reserve(g_ebMeta.size());
    }
    g_nonEbIndices.clear();
    size_t dst = 0;
    const size_t n = g_flatUpdate.size();
    for (size_t i = 0; i < n; ++i) {
        HotUpdateEntry& src = g_flatUpdate[i];
        if (src.obj != nullptr) {
            if (src.metaIdx != 0xFFFFFFFFu && src.metaIdx < g_ebMeta.size()) {
                const uint32_t newIdx = static_cast<uint32_t>(g_compactMetaBuf.size());
                g_compactMetaBuf.push_back(g_ebMeta[src.metaIdx]);
                src.metaIdx = newIdx;
            }
            if (!src.isEb) {
                g_nonEbIndices.push_back(static_cast<uint32_t>(dst));
            }
            if (dst != i) g_flatUpdate[dst] = src;
            ++dst;
        }
    }
    g_flatUpdate.resize(dst);
    g_ebMeta.swap(g_compactMetaBuf);
    g_flatLiveCount = static_cast<uint32_t>(dst);
    g_flatTombstones = 0;
    g_nonEbDirty = false;
}

inline void tombstoneById(uint32_t id) {
    auto it = std::lower_bound(g_flatUpdate.begin(), g_flatUpdate.end(), id,
                               [](const HotUpdateEntry& e, uint32_t key) { return e.id < key; });
    if (it != g_flatUpdate.end() && it->id == id && it->obj != nullptr) {
        it->obj = nullptr;
        if (g_flatLiveCount > 0) --g_flatLiveCount;
        ++g_flatTombstones;
        ++g_statUpdIncRem;
    }
}

inline bool ebCacheIdRequiresRetailTick(void* obj, const uint8_t* eb) {
    // Retail 0x00643483..0x006434DE: getObjectCacheID() ([eb+0x24]) > 0 with m_numEmittersPlaying == 0
    // sets m_timeToLive = -1.0f (already verified by caller) and only calls updateFlags(1, 0) when
    // findOwningPCO(root) != nullptr && !pco->isOccupied() && root->m_physicsNode->getIsSleeping().
    if (*reinterpret_cast<const uint32_t*>(eb + 0x24) == 0u ||
        *reinterpret_cast<const int32_t*>(eb + 0x160) != 0) {
        return false;
    }
    if (!g_fnFindOwningPCO) return true;
    void* root = getRootParentInline(obj);
    void* pco = g_fnFindOwningPCO(root);
    if (!pco) return false;
    using FnGetBool = uint8_t (__attribute__((thiscall)) *)(void*);
    if (reinterpret_cast<FnGetBool>(vtblOf(pco)[0x18 / 4])(pco) != 0u) return false;
    void* node = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(root) + 0x44);
    return (!node || reinterpret_cast<FnGetBool>(vtblOf(node)[0x118 / 4])(node) != 0u);
}

inline bool isEffectBundleDormant(void* obj, EbMeta& e, uint32_t objFlags) {
    if (!e.ebCanBeDormant) {
        if (g_logEnabled) ++g_statUpdEbActWater;
        return false;
    }
    const auto* eb = static_cast<const uint8_t*>(obj);
    // Refresh cached parent / PCO metadata if EffectBundle was reparented (pooled objects reuse slots)
    void* curParent = *reinterpret_cast<void* const*>(eb + 0x28);
    if (curParent != e.ebExpectedParent) {
        e.ebExpectedParent = curParent;
        e.ebWaterDryCached = 0u;
        e.ebParentIsSoldier = 0u;
        if (e.ebConstState == 3u) e.ebConstState = 2u;
        if (e.ebCanBeDormant == 2u && curParent && g_cidSoldierPtr) {
            void* pTmpl = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(curParent) + 0x14);
            if (pTmpl) {
                using FnGetU32 = uint32_t (__attribute__((thiscall)) *)(void*);
                if (reinterpret_cast<FnGetU32>(vtblOf(pTmpl)[0x10 / 4])(pTmpl) == *g_cidSoldierPtr) {
                    e.ebParentIsSoldier = 1u;
                }
            }
        }
        return false; // run one retail tick on reparent transition, then resume fast-skipping
    }
    if (eb[0x15C] != 0) return false; // m_startOnNextUpdate
    if (eb[0x15D] == 0) { if (g_logEnabled) ++g_statUpdEbActKeep; return false; } // !m_keepUpdating
    if (*reinterpret_cast<const int32_t*>(eb + 0x160) != 0) { if (g_logEnabled) ++g_statUpdEbActPlay; return false; } // m_numEmittersPlaying
    if (*reinterpret_cast<const uint32_t*>(eb + 0x164) != 0xBF800000u) { if (g_logEnabled) ++g_statUpdEbActTtl; return false; } // m_timeToLive != -1.0f
    // m_instances VC7.1 vector (+0x170): _First at +0x174, _Last at +0x178
    if (*reinterpret_cast<void* const*>(eb + 0x174) != *reinterpret_cast<void* const*>(eb + 0x178)) { if (g_logEnabled) ++g_statUpdEbActInst; return false; }
    // m_startSound (+0x168): stopEffects() stops sound & clears m_effectsPlaying; only active when m_effectsPlaying != 0
    if (*reinterpret_cast<void* const*>(eb + 0x168) != nullptr && eb[0x15E] != 0) { if (g_logEnabled) ++g_statUpdEbActPlay; return false; }
    // Match retail EffectBundle::handleUpdate sleep-disable check when getObjectCacheID() > 0.
    if (ebCacheIdRequiresRetailTick(obj, eb)) {
        return false;
    }
    // Water-trigger enabled bundles (ebCanBeDormant == 2): dormant if !m_effectsPlaying AND outside water depth range
    if (e.ebCanBeDormant == 2u) {
        if (eb[0x15E] != 0) { if (g_logEnabled) ++g_statUpdEbActWater; return false; } // currently playing water effects
        if (e.ebParentIsSoldier && e.ebExpectedParent != nullptr &&
            *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(e.ebExpectedParent) + 0x28) != nullptr) {
            // Retail 0x643515..0x64351C: soldier inside vehicle skips water trigger -> no-op when !m_effectsPlaying
            return true;
        }
        const Vec3& posVec = getObjAbsPosFast(obj, objFlags, g_fnObjGetAbsPos);
        const float px = posVec.x, py = posVec.y, pz = posVec.z;
        if (e.ebWaterDryCached && px == e.ebLastX && py == e.ebLastY && pz == e.ebLastZ) {
            return true;
        }
        void* terrain = g_exeTerrainPtr ? *g_exeTerrainPtr : nullptr;
        if (!terrain) { if (g_logEnabled) ++g_statUpdEbActWater; return false; }
        using FnGetWaterLevel = float (__attribute__((thiscall)) *)(void*, const float*);
        const float waterLevel = reinterpret_cast<FnGetWaterLevel>(vtblOf(terrain)[0x94 / 4])(terrain, &posVec.x);
        const float depth = waterLevel - py;
        if (depth > 0.0f && depth >= e.ebWaterMin && depth <= e.ebWaterMax) {
            e.ebWaterDryCached = 0u;
            if (g_logEnabled) ++g_statUpdEbActWater;
            return false;
        }
        e.ebLastX = px;
        e.ebLastY = py;
        e.ebLastZ = pz;
        e.ebWaterDryCached = 1u;
        return true;
    }
    return true;
}

// 100% lossless fast-skip for permanent playing EffectBundles whose template has
// waterMin < 0, tmpl[0x3F0] == 0, and !effectPropertiesUsed(tmpl+0x22C).
// Verified against PRBF2.exe EffectBundle::handleUpdate (0x00643400..0x0064362F)
// and updateEffectProperties (0x00641BE0..0x00641CA8): after one retail tick applies
// the compile-time constant range[i].x values, subsequent ticks are pure no-ops.
inline bool trySkipConstantEffectBundle(void* obj, EbMeta& e, uint32_t flags, uint32_t objFlags) {
    if (e.ebCanBeDormant != 1u) {
        if (g_logEnabled) ++g_statUpdEbConstRejWater;
        return false;
    }
    if (e.ebConstState == 1u) {
        if (g_logEnabled) ++g_statUpdEbConstRejProps;
        return false;
    }
    const auto* eb = static_cast<const uint8_t*>(obj);
    if (eb[0x15C] != 0u) return false; // m_startOnNextUpdate
    if (*reinterpret_cast<const uint32_t*>(eb + 0x164) != 0xBF800000u) {
        if (g_logEnabled) ++g_statUpdEbConstRejTtl;
        return false; // m_timeToLive != -1.0f
    }

    const void* tmpl = *reinterpret_cast<const void* const*>(eb + 0x14);
    if (!tmpl) return false;
    if (eb[0x15D] == 0u) {
        // Retail 0x00643436..0x00643461: when !m_keepUpdating,
        //   if (!tmpl[0x3C4]) updateFlags(1, 0);
        //   updateFlags(0, 0x800);
        // Pure no-op iff tmpl[0x3C4] != 0 && (objFlags & 0x800) == 0.
        const auto* tb = static_cast<const uint8_t*>(tmpl);
        if (tb[0x3C4] == 0u || (objFlags & 0x800u) != 0u) {
            if (g_logEnabled) ++g_statUpdEbConstRejKeep;
            return false;
        }
    }

    // Retail 0x00643483..0x006434DE: getObjectCacheID() ([eb+0x24]) > 0 with m_numEmittersPlaying == 0
    // sets m_timeToLive = -1.0f (already verified) and only calls updateFlags(1, 0) when
    // findOwningPCO(root) != nullptr && !pco->isOccupied() && root->m_physicsNode->getIsSleeping().
    if (ebCacheIdRequiresRetailTick(obj, eb)) {
        if (g_logEnabled) ++g_statUpdEbConstRejCache;
        return false;
    }

    if (e.ebConstState == 0u || e.ebConstTmpl != tmpl) {
        e.ebConstTmpl = tmpl;
        e.ebConstInstFirst = nullptr;
        e.ebConstInstLast = nullptr;
        if (!queryEbTmplConstSkip(tmpl)) {
            e.ebConstState = 1u;
            if (g_logEnabled) ++g_statUpdEbConstRejProps;
            return false;
        }
        e.ebConstState = 2u;
    }

    void* const instFirst = *reinterpret_cast<void* const*>(eb + 0x174);
    void* const instLast  = *reinterpret_cast<void* const*>(eb + 0x178);
    if (instFirst == instLast) {
        if (e.ebConstState == 3u) e.ebConstState = 2u;
        return false;
    }

    if ((flags & 4u) != 0u) {
        // Retail 0x00643404: handleUpdate returns immediately when (flags & 4).
        return true;
    }

    uintptr_t instHash = 0u;
    auto* const pBegin = reinterpret_cast<void* const*>(instFirst);
    auto* const pEnd   = reinterpret_cast<void* const*>(instLast);
    if (pEnd <= pBegin || static_cast<size_t>(pEnd - pBegin) > 64u) {
        return false;
    }
    for (void* const* p = pBegin; p != pEnd; ++p) {
        instHash = (instHash * 1315423911u) ^ reinterpret_cast<uintptr_t>(*p);
    }

    if (e.ebConstState == 3u &&
        e.ebConstInstFirst == instFirst &&
        e.ebConstInstLast == instLast &&
        e.ebConstInstHash == instHash) {
        return true;
    }

    // Run one retail tick to guarantee all constant properties are applied to this instance set.
    e.ebConstInstFirst = instFirst;
    e.ebConstInstLast = instLast;
    e.ebConstInstHash = instHash;
    e.ebConstState = 3u;
    if (g_logEnabled) ++g_statUpdEbConstRejInit;
    return false;
}

inline void insertSortedFlatEntry(uint32_t id, void* obj) {
    if (g_flatUpdate.empty() || id > g_flatUpdate.back().id) {
        const uint32_t idx = static_cast<uint32_t>(g_flatUpdate.size());
        HotUpdateEntry ne = buildFlatEntry(id, obj);
        if (!g_nonEbDirty && !ne.isEb) g_nonEbIndices.push_back(idx);
        g_flatUpdate.push_back(ne);
        ++g_flatLiveCount;
        ++g_statUpdIncAdd;
        return;
    }
    auto it = std::lower_bound(g_flatUpdate.begin(), g_flatUpdate.end(), id,
                               [](const HotUpdateEntry& e, uint32_t key) { return e.id < key; });
    if (it != g_flatUpdate.end() && it->id == id) {
        const uint32_t reuseMetaIdx = it->metaIdx;
        const bool wasLive = (it->obj != nullptr);
        const bool wasNonEb = (wasLive && !it->isEb);
        if (!wasLive) {
            ++g_flatLiveCount;
            if (g_flatTombstones > 0) --g_flatTombstones;
        }
        HotUpdateEntry ne = buildFlatEntry(id, obj, reuseMetaIdx);
        *it = ne;
        if (wasNonEb != (ne.isEb == 0u)) {
            g_nonEbDirty = true;
        }
        ++g_statUpdIncAdd;
    } else {
        g_flatUpdate.insert(it, buildFlatEntry(id, obj));
        ++g_flatLiveCount;
        g_nonEbDirty = true;
        ++g_statUpdIncAdd;
    }
}

inline void erasePendingMidAdd(uint32_t id) {
    if (g_pendingMidAdds.empty()) return;
    g_pendingMidAdds.erase(
        std::remove_if(g_pendingMidAdds.begin(), g_pendingMidAdds.end(),
                       [id](const PendingMidAdd& pa) { return pa.id == id; }),
        g_pendingMidAdds.end());
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookAddObjectToUpdate(void* objMgr, void* obj) {
    const uint32_t before = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(objMgr) + 0x50);
    g_origAddToUpdate(objMgr, obj);
    if (!obj || objMgr != g_trackedObjMgr || g_flatDirty) return;
    const uint32_t after = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(objMgr) + 0x50);
    if (after != before + 1u) {
        if (after == before) {
            // Same-ID overwrite (m_updateObjects[id] = obj): refresh matching flat entry if pointer changed.
            const uint32_t id = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x10);
            auto it = std::lower_bound(g_flatUpdate.begin(), g_flatUpdate.end(), id,
                                       [](const HotUpdateEntry& e, uint32_t key) { return e.id < key; });
            if (it != g_flatUpdate.end() && it->id == id) {
                if (it->obj != obj) {
                    erasePendingMidAdd(id);
                    const uint32_t reuseMetaIdx = it->metaIdx;
                    const bool wasLive = (it->obj != nullptr);
                    const bool wasNonEb = (wasLive && !it->isEb);
                    if (!wasLive) {
                        ++g_flatLiveCount;
                        if (g_flatTombstones > 0) --g_flatTombstones;
                    }
                    HotUpdateEntry ne = buildFlatEntry(id, obj, reuseMetaIdx);
                    *it = ne;
                    if (wasNonEb != (ne.isEb == 0u)) {
                        g_nonEbDirty = true;
                    }
                }
            } else {
                g_flatDirty = true;
            }
        } else {
            g_flatDirty = true;
        }
        return;
    }

    const uint32_t id = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x10);
    const bool inLoop = (static_cast<const uint8_t*>(objMgr)[0x30] != 0);

    if (g_flatUpdate.empty() || id > g_flatUpdate.back().id) {
        const uint32_t idx = static_cast<uint32_t>(g_flatUpdate.size());
        HotUpdateEntry ne = buildFlatEntry(id, obj);
        if (!g_nonEbDirty && !ne.isEb) g_nonEbIndices.push_back(idx);
        g_flatUpdate.push_back(ne);
        ++g_flatLiveCount;
        ++g_statUpdIncAdd;
        return;
    }

    if (inLoop) {
        // Defer mid-update smaller-ID insert until end of tick (avoids full 2,300-node RB-tree rebuild!)
        g_pendingMidAdds.push_back(PendingMidAdd{id, g_pendingMidAddSeq++, obj});
        return;
    }

    insertSortedFlatEntry(id, obj);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookRemoveObjectFromUpdate(void* objMgr, void* obj) {
    const bool inLoop = (static_cast<const uint8_t*>(objMgr)[0x30] != 0);
    g_origRemFromUpdate(objMgr, obj);
    if (!obj || objMgr != g_trackedObjMgr || g_flatUpdate.empty()) return;
    const uint32_t id = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x10);
    erasePendingMidAdd(id);
    if (inLoop) return;
    tombstoneById(id);
}

// Forward declaration for flat m_frameUpdateObjects tombstone in hookUnregisterObject
void tombstoneFrameIfTracked(void* objMgr, uint32_t id);

PR_HOOK_ALIGN void __attribute__((thiscall)) hookUnregisterObject(void* objMgr, void* obj) {
    // Always tombstone even if g_flatDirty became true mid-hookUpdateObjects / hookFrameUpdates
    // so remaining iterations of the active tick/frame can never dereference a freed object!
    if (obj) {
        const uint32_t id = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x10);
        if (objMgr == g_trackedObjMgr && !g_flatUpdate.empty()) {
            erasePendingMidAdd(id);
            tombstoneById(id);
        }
        tombstoneFrameIfTracked(objMgr, id);
    }
    g_origUnregister(objMgr, obj);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookDeleteAllRegisteredObjects(void* objMgr) {
    propti::notifyLevelReset();
    g_origDeleteAllReg(objMgr);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookUpdateObjects(void* objMgr, float dt, uint32_t type, uint32_t flags) {
    // Server path: always delegate verbatim to retail
    void* gameLogic = g_gameLogicPtr ? *g_gameLogicPtr : nullptr;
    if (gameLogic) {
        using FnIsServer = uint8_t (__attribute__((thiscall)) *)(void*);
        if (reinterpret_cast<FnIsServer>(vtblOf(gameLogic)[0x13C / 4])(gameLogic) != 0) {
            g_origUpdateObjects(objMgr, dt, type, flags);
            return;
        }
    }

    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    uint8_t* om = static_cast<uint8_t*>(objMgr);
    const uint32_t mapSize = *reinterpret_cast<const uint32_t*>(om + 0x50);

    if (objMgr != g_trackedObjMgr || g_flatDirty || mapSize != g_flatLiveCount) {
        rebuildFlatUpdate(objMgr);
    } else if (g_flatTombstones >= 128u) {
        compactFlatUpdate();
    }

    om[0x30] = 1; // m_isUpdatingObjects = true

    const uint32_t tick = g_fnGetTickCount();
    Mat4 camera = {{1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1}};
    float viewDist = 0.0f;
    void** omVt = vtblOf(objMgr);
    using FnGetCam = void (__attribute__((thiscall)) *)(void*, Mat4*, void*, float*);
    reinterpret_cast<FnGetCam>(omVt[0x10C / 4])(objMgr, &camera, nullptr, &viewDist);

    const float factor = (g_cullUpdateFactorPtr && *g_cullUpdateFactorPtr) ? **g_cullUpdateFactorPtr : 0.5f;
    float radius = factor * viewDist;
    if (radius < 200.0f) radius = 200.0f;
    if (radius > 2000.0f) radius = 2000.0f;
    const float radiusSq = radius * radius;
    const float camX = camera.m[12];
    const float camY = camera.m[13];
    const float camZ = camera.m[14];

    uint32_t& clientUpdateTick = *reinterpret_cast<uint32_t*>(om + 0x13C);
    const bool is2HzSweep = (tick >= clientUpdateTick);
    const uint32_t curSweepBucket = g_sweepPhase & 7u;

    using FnGetU32    = uint32_t (__attribute__((thiscall)) *)(void*);
    using FnHandleUpd = void (__attribute__((thiscall)) *)(void*, float, uint32_t);

    uint64_t localEbSkip = 0;
    uint64_t localEbConstSkip = 0;
    uint64_t localEbCall = 0;
    uint64_t localOtherCall = 0;
    uint64_t localDistSkip = 0;
    uint64_t localFlag1Skip = 0;

    auto getLiveFreqType = [](void* obj, uint8_t usesBase) -> uint32_t {
        if (usesBase) {
            return *reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(obj) + proffsets::exe::kObj_UpdateFreqTypeOff);
        }
        return reinterpret_cast<FnGetU32>(vtblOf(obj)[0xBC / 4])(obj);
    };

    auto processNonEb = [&](const HotUpdateEntry& e, void* obj, uint32_t objFlags) {
        const uint8_t isExemptFar = e.isExemptFar;
        // Always read live m_updateFrequencyType because GameClient::enterVehicle / disablePhysics
        // mutates it in place (0 <-> 10) without removing the vehicle or its children from m_updateObjects.
        if (getLiveFreqType(obj, e.usesBaseFreqGetter) != type) {
            return;
        }

        // Stagger distant non-EB updates across 8 sweep buckets to avoid all-at-once tick spikes.
        bool shouldCall = (isExemptFar != 0u) || (is2HzSweep && ((e.id & 7u) == curSweepBucket));
        if (!shouldCall) {
            const Vec3& p = getObjAbsPosFast(obj, objFlags, g_fnObjGetAbsPos);
            const float dx = camX - p.x;
            const float dy = camY - p.y;
            const float dz = camZ - p.z;
            shouldCall = (radiusSq > dx * dx + dy * dy + dz * dz);
        }

        if (shouldCall) {
            reinterpret_cast<FnHandleUpd>(vtblOf(obj)[0xAC / 4])(obj, dt, flags);
            ++localOtherCall;
        } else {
            ++localDistSkip;
        }
    };

    // Freeze upper bound so mid-loop tail inserts don't double-tick newly spawned objects on the same tick.
    // Index loop tolerates O(1) push_back reallocation if handleUpdate spawns a new object.
    // For type != 0, iterate only g_nonEbIndices (~17% non-EB objects) since EffectBundles only transition 0 <-> 10
    // (ObjectManager::updateObjects is only called for type 0/1/2; occupied vehicles run via performHandleUpdate).
    const uint32_t resetGen = g_simResetGen;
    if (type == 0u) {
        const size_t n = g_flatUpdate.size();
        for (size_t i = 0; i < n && g_simResetGen == resetGen && i < g_flatUpdate.size(); ++i) {
            if (i + 4u < n && i + 4u < g_flatUpdate.size()) {
                const HotUpdateEntry& pe = g_flatUpdate[i + 4u];
                if (pe.obj) {
                    __builtin_prefetch(pe.obj, 0, 1);
                    if (pe.ebCanBeDormant) {
                        __builtin_prefetch(static_cast<const uint8_t*>(pe.obj) + 0x15C, 0, 1);
                        if (pe.ebCanBeDormant == 2u) {
                            __builtin_prefetch(static_cast<const uint8_t*>(pe.obj) + 0xB8, 0, 1);
                        }
                    }
                }
            }

            const HotUpdateEntry& e = g_flatUpdate[i];
            void* obj = e.obj;
            if (!obj) continue;

            const uint32_t objFlags = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x04);
            if (objFlags & 1u) {
                ++localFlag1Skip;
                continue;
            }

            // Fast zero-vcall EffectBundle path: still check live m_updateFrequencyType (+0x128)
            // because disablePhysics(localVehicle, false) sets it to 10 on vehicle child EffectBundles
            // (afterburner exhaust, smoke, wheel dust) so performHandleUpdate ticks them once.
            if (e.isEb) {
                if (getLiveFreqType(obj, e.usesBaseFreqGetter) != 0u) {
                    continue;
                }
                const uint32_t metaIdx = e.metaIdx;
                if (metaIdx < g_ebMeta.size()) {
                    EbMeta& meta = g_ebMeta[metaIdx];
                    if (isEffectBundleDormant(obj, meta, objFlags)) {
                        ++localEbSkip;
                        continue;
                    }
                    if (trySkipConstantEffectBundle(obj, meta, flags, objFlags)) {
                        ++localEbConstSkip;
                        continue;
                    }
                }
                // EffectBundle is exempt from client distance culling -> dispatch directly
                reinterpret_cast<FnHandleUpd>(vtblOf(obj)[0xAC / 4])(obj, dt, flags);
                ++localEbCall;
                continue;
            }

            processNonEb(e, obj, objFlags);
        }
    } else {
        if (g_nonEbDirty) {
            rebuildNonEbIndices();
            g_nonEbDirty = false;
        }
        const size_t nNonEb = g_nonEbIndices.size();
        for (size_t k = 0; k < nNonEb && g_simResetGen == resetGen && k < g_nonEbIndices.size(); ++k) {
            if (k + 4u < nNonEb && k + 4u < g_nonEbIndices.size()) {
                const uint32_t pIdx = g_nonEbIndices[k + 4u];
                if (pIdx < g_flatUpdate.size()) {
                    void* prefObj = g_flatUpdate[pIdx].obj;
                    if (prefObj) __builtin_prefetch(prefObj, 0, 1);
                }
            }

            const uint32_t idx = g_nonEbIndices[k];
            if (idx >= g_flatUpdate.size()) continue;
            const HotUpdateEntry& e = g_flatUpdate[idx];
            void* obj = e.obj;
            if (!obj) continue;

            const uint32_t objFlags = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x04);
            if (objFlags & 1u) {
                ++localFlag1Skip;
                continue;
            }

            processNonEb(e, obj, objFlags);
        }
    }

    if (is2HzSweep) {
        // 8 staggered buckets × 2 ticks = 16 ticks (~0.53s at 30 Hz), preserving retail ~2 Hz distant cadence.
        clientUpdateTick = tick + 2u;
        ++g_sweepPhase;
    }

    // Drain mid-loop smaller-ID adds before m_removeFromUpdateList (preserves add+remove in same tick!)
    om[0x30] = 0; // m_isUpdatingObjects = false
    if (!g_pendingMidAdds.empty()) {
        if (!g_flatDirty) {
            if (g_pendingMidAdds.size() == 1u) {
                insertSortedFlatEntry(g_pendingMidAdds[0].id, g_pendingMidAdds[0].obj);
            } else {
                // Batch-sort & merge in O(N + M) with zero temp heap allocation (seq preserves last-write-wins).
                std::sort(g_pendingMidAdds.begin(), g_pendingMidAdds.end(),
                          [](const PendingMidAdd& a, const PendingMidAdd& b) {
                              if (a.id != b.id) return a.id < b.id;
                              return a.seq < b.seq;
                          });
                // Deduplicate keeping latest obj per ID.
                size_t uniq = 0;
                for (size_t i = 0; i < g_pendingMidAdds.size(); ++i) {
                    if (uniq > 0 && g_pendingMidAdds[uniq - 1].id == g_pendingMidAdds[i].id) {
                        g_pendingMidAdds[uniq - 1].obj = g_pendingMidAdds[i].obj;
                    } else {
                        g_pendingMidAdds[uniq++] = g_pendingMidAdds[i];
                    }
                }
                g_pendingMidAdds.resize(uniq);

                g_mergeUpdateBuf.clear();
                if (g_mergeUpdateBuf.capacity() < g_flatUpdate.size() + uniq) {
                    g_mergeUpdateBuf.reserve(g_flatUpdate.size() + uniq + 64u);
                }

                size_t fi = 0, pi = 0;
                const size_t fn = g_flatUpdate.size();
                while (fi < fn && pi < uniq) {
                    const uint32_t fid = g_flatUpdate[fi].id;
                    const uint32_t pid = g_pendingMidAdds[pi].id;
                    if (fid < pid) {
                        g_mergeUpdateBuf.push_back(g_flatUpdate[fi++]);
                    } else if (fid == pid) {
                        const uint32_t reuseMetaIdx = g_flatUpdate[fi].metaIdx;
                        if (g_flatUpdate[fi].obj == nullptr) {
                            ++g_flatLiveCount;
                            if (g_flatTombstones > 0) --g_flatTombstones;
                        }
                        g_mergeUpdateBuf.push_back(buildFlatEntry(pid, g_pendingMidAdds[pi].obj, reuseMetaIdx));
                        ++g_statUpdIncAdd;
                        ++fi;
                        ++pi;
                    } else {
                        g_mergeUpdateBuf.push_back(buildFlatEntry(pid, g_pendingMidAdds[pi].obj));
                        ++g_flatLiveCount;
                        ++g_statUpdIncAdd;
                        ++pi;
                    }
                }
                while (fi < fn) g_mergeUpdateBuf.push_back(g_flatUpdate[fi++]);
                while (pi < uniq) {
                    g_mergeUpdateBuf.push_back(buildFlatEntry(g_pendingMidAdds[pi].id, g_pendingMidAdds[pi].obj));
                    ++g_flatLiveCount;
                    ++g_statUpdIncAdd;
                    ++pi;
                }
                g_flatUpdate.swap(g_mergeUpdateBuf);
                g_nonEbDirty = true;
            }
        }
        g_pendingMidAdds.clear();
        g_pendingMidAddSeq = 0;
    }
    void** remFirst = *reinterpret_cast<void***>(om + 0x38);
    void** remLast  = *reinterpret_cast<void***>(om + 0x3C);
    for (void** p = remFirst; p != remLast; ++p) {
        reinterpret_cast<FnObjMgrObjArg>(omVt[0xF4 / 4])(objMgr, *p);
    }
    g_fnPtrVecResize(om + 0x34, 0u, 0u);

    // destroyObjects() (+0x98) & checkMessages(dt)
    reinterpret_cast<FnObjMgrVoid>(omVt[0x98 / 4])(objMgr);
    g_fnCheckMessages(objMgr, dt);

    ++g_statUpdTicks;
    g_statUpdEbDormantSkip += localEbSkip;
    g_statUpdEbConstSkip   += localEbConstSkip;
    g_statUpdEbActiveCall  += localEbCall;
    g_statUpdOtherCall     += localOtherCall;
    g_statUpdDistSkip      += localDistSkip;
    g_statUpdFlag1Skip     += localFlag1Skip;
    if (g_logEnabled) g_ticksUpdTotal += (qpcNow() - t0);
}

// ===========================================================================
// 1b. Wave D4: Flat-array ObjectManager::handleFrameUpdates (0x007266F0)
// ===========================================================================
// Mirrors m_frameUpdateObjects (VC7.1 std::map at om+0x54, head=+0x58, size=+0x5C)
// in ascending object-ID order. Detoured at entry so bench/hook's vtable slot
// +0x2C hook (cpu_profiler ObjectMgr::frameUpdates) chains cleanly behind it.
using FnObjMgrFrameUpdates = void (__attribute__((thiscall)) *)(void*, float);

struct HotFrameEntry {
    void* obj;
    uint32_t id;
};
static_assert(sizeof(HotFrameEntry) == 8, "HotFrameEntry must be 8 bytes");

FnObjMgrFrameUpdates g_origFrameUpdates = nullptr;
FnObjMgrObjArg       g_origAddFrameUpdate = nullptr;
FnObjMgrObjArg       g_origRemFrameUpdate = nullptr;
FnObjMgrVoid         g_fnObjMgrFrameHelper = nullptr;
uint8_t*             g_frameUpdStubPage = nullptr;
size_t               g_frameUpdStubUsed = 0u;

void* g_trackedFrameObjMgr = nullptr;
std::vector<HotFrameEntry> g_flatFrameUpdate;
bool g_flatFrameDirty = true;
uint32_t g_flatFrameLiveCount = 0;
uint32_t g_flatFrameTombstones = 0;

uint64_t g_statFrameUpdTicks = 0;
uint64_t g_statFrameUpdRebuilds = 0;
uint64_t g_statFrameUpdObjs = 0;
int64_t  g_ticksFrameUpdTotal = 0;

void tombstoneFrameById(uint32_t id) {
    if (g_flatFrameUpdate.empty()) return;
    auto it = std::lower_bound(g_flatFrameUpdate.begin(), g_flatFrameUpdate.end(), id,
                               [](const HotFrameEntry& e, uint32_t key) { return e.id < key; });
    if (it != g_flatFrameUpdate.end() && it->id == id && it->obj != nullptr) {
        it->obj = nullptr;
        if (g_flatFrameLiveCount > 0) --g_flatFrameLiveCount;
        ++g_flatFrameTombstones;
    }
}

void tombstoneFrameIfTracked(void* objMgr, uint32_t id) {
    if (objMgr == g_trackedFrameObjMgr && !g_flatFrameUpdate.empty()) {
        tombstoneFrameById(id);
    }
}

void rebuildFlatFrameUpdate(void* objMgr) {
    g_trackedFrameObjMgr = objMgr;
    g_flatFrameUpdate.clear();
    const uint8_t* om = static_cast<const uint8_t*>(objMgr);
    RbNode* head = *reinterpret_cast<RbNode* const*>(om + 0x58);
    const uint32_t mapSize = *reinterpret_cast<const uint32_t*>(om + 0x5C);
    if (!head) {
        g_flatFrameDirty = true;
        return;
    }
    if (g_flatFrameUpdate.capacity() < mapSize + 64u) {
        g_flatFrameUpdate.reserve(mapSize + 128u);
    }

    const uint32_t maxIter = std::min<uint32_t>(
        std::max<uint32_t>(mapSize * 2u + 64u, 4096u), 1048576u);
    uint32_t guard = 0u;
    RbNode* it = head->left;
    while (it && it != head && guard < maxIter) {
        ++guard;
        if (it->value) {
            g_flatFrameUpdate.push_back(HotFrameEntry{it->value, it->key});
        }
        if (!it->isnil) {
            it = vc71NextNode<RbNode, &RbNode::isnil>(it);
        } else {
            break;
        }
    }
    g_flatFrameLiveCount = static_cast<uint32_t>(g_flatFrameUpdate.size());
    g_flatFrameTombstones = 0;
    g_flatFrameDirty = false;
    ++g_statFrameUpdRebuilds;
}

void compactFlatFrameUpdate() {
    size_t dst = 0;
    const size_t n = g_flatFrameUpdate.size();
    for (size_t i = 0; i < n; ++i) {
        if (g_flatFrameUpdate[i].obj != nullptr) {
            if (dst != i) g_flatFrameUpdate[dst] = g_flatFrameUpdate[i];
            ++dst;
        }
    }
    g_flatFrameUpdate.resize(dst);
    g_flatFrameLiveCount = static_cast<uint32_t>(dst);
    g_flatFrameTombstones = 0;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookAddFrameUpdate(void* objMgr, void* obj) {
    const uint32_t before = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(objMgr) + 0x5C);
    g_origAddFrameUpdate(objMgr, obj);
    if (!obj || objMgr != g_trackedFrameObjMgr || g_flatFrameDirty) return;
    const uint8_t* om = static_cast<const uint8_t*>(objMgr);
    const uint32_t after = *reinterpret_cast<const uint32_t*>(om + 0x5C);
    if (after == before) {
        // When om[0x70] != 0, retail deferred into om+0x74; map unchanged.
        if (om[0x70] != 0u) return;
        const uint32_t id = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x10);
        auto it = std::lower_bound(g_flatFrameUpdate.begin(), g_flatFrameUpdate.end(), id,
                                   [](const HotFrameEntry& e, uint32_t key) { return e.id < key; });
        if (it != g_flatFrameUpdate.end() && it->id == id) {
            if (it->obj == nullptr) {
                ++g_flatFrameLiveCount;
                if (g_flatFrameTombstones > 0) --g_flatFrameTombstones;
            }
            it->obj = obj;
        } else {
            g_flatFrameDirty = true;
        }
        return;
    }
    if (after != before + 1u) {
        g_flatFrameDirty = true;
        return;
    }

    const uint32_t id = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x10);
    if (g_flatFrameUpdate.empty() || id > g_flatFrameUpdate.back().id) {
        g_flatFrameUpdate.push_back(HotFrameEntry{obj, id});
        ++g_flatFrameLiveCount;
        return;
    }
    auto it = std::lower_bound(g_flatFrameUpdate.begin(), g_flatFrameUpdate.end(), id,
                               [](const HotFrameEntry& e, uint32_t key) { return e.id < key; });
    if (it != g_flatFrameUpdate.end() && it->id == id) {
        if (it->obj == nullptr) {
            ++g_flatFrameLiveCount;
            if (g_flatFrameTombstones > 0) --g_flatFrameTombstones;
        }
        it->obj = obj;
    } else {
        g_flatFrameUpdate.insert(it, HotFrameEntry{obj, id});
        ++g_flatFrameLiveCount;
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookRemoveFrameUpdate(void* objMgr, void* obj) {
    const bool inLoop = (static_cast<const uint8_t*>(objMgr)[0x70] != 0u);
    g_origRemFrameUpdate(objMgr, obj);
    if (!obj || objMgr != g_trackedFrameObjMgr || g_flatFrameUpdate.empty()) return;
    if (inLoop) return; // deferred into om+0x84, drained at end of hookFrameUpdates
    const uint32_t id = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x10);
    tombstoneFrameById(id);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookFrameUpdates(void* objMgr, float dt) {
    void* gameLogic = g_gameLogicPtr ? *g_gameLogicPtr : nullptr;
    if (gameLogic) {
        using FnIsServer = uint8_t (__attribute__((thiscall)) *)(void*);
        if (reinterpret_cast<FnIsServer>(vtblOf(gameLogic)[0x13C / 4])(gameLogic) != 0) {
            g_origFrameUpdates(objMgr, dt);
            return;
        }
    }

    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    uint8_t* om = static_cast<uint8_t*>(objMgr);
    if (*reinterpret_cast<const int32_t*>(om + 0x14C) > 0 && g_fnObjMgrFrameHelper) {
        g_fnObjMgrFrameHelper(objMgr);
    }

    const uint32_t mapSize = *reinterpret_cast<const uint32_t*>(om + 0x5C);
    if (objMgr != g_trackedFrameObjMgr || g_flatFrameDirty || mapSize != g_flatFrameLiveCount) {
        rebuildFlatFrameUpdate(objMgr);
    } else if (g_flatFrameTombstones >= 64u) {
        compactFlatFrameUpdate();
    }

    om[0x70] = 1u; // m_isFrameUpdatingObjects = true
    uint64_t localObjs = 0u;
    using FnHandleFrameUpd = void (__attribute__((thiscall)) *)(void*, float);

    if (!g_flatFrameDirty) {
        const uint32_t resetGen = g_simResetGen;
        const size_t n = g_flatFrameUpdate.size();
        for (size_t i = 0; i < n && g_simResetGen == resetGen && i < g_flatFrameUpdate.size(); ++i) {
            if (i + 4u < n && i + 4u < g_flatFrameUpdate.size()) {
                void* pObj = g_flatFrameUpdate[i + 4u].obj;
                if (pObj) __builtin_prefetch(pObj, 0, 1);
            }
            void* obj = g_flatFrameUpdate[i].obj;
            if (!obj) continue;
            if ((*reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x04) & 1u) != 0u) {
                continue;
            }
            reinterpret_cast<FnHandleFrameUpd>(vtblOf(obj)[0xA8 / 4])(obj, dt);
            ++localObjs;
        }
    } else {
        // Unlikely fallback if head == nullptr during rebuild
        RbNode* head = *reinterpret_cast<RbNode* const*>(om + 0x58);
        RbNode* it = head ? head->left : nullptr;
        while (it && it != head) {
            void* obj = it->value;
            if (obj && (*reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x04) & 1u) == 0u) {
                reinterpret_cast<FnHandleFrameUpd>(vtblOf(obj)[0xA8 / 4])(obj, dt);
                ++localObjs;
            }
            if (!it->isnil) {
                it = vc71NextNode<RbNode, &RbNode::isnil>(it);
            } else {
                break;
            }
        }
    }

    om[0x70] = 0u; // m_isFrameUpdatingObjects = false

    // Drain m_addToFrameUpdateList (+0x74)
    void** omVt = vtblOf(objMgr);
    void** addFirst = *reinterpret_cast<void***>(om + 0x78);
    void** addLast  = *reinterpret_cast<void***>(om + 0x7C);
    for (void** p = addFirst; p != addLast; ++p) {
        reinterpret_cast<FnObjMgrObjArg>(omVt[0xF8 / 4])(objMgr, *p);
    }
    g_fnPtrVecResize(om + 0x74, 0u, 0u);

    // Drain m_removeFromFrameUpdateList (+0x84)
    void** remFirst = *reinterpret_cast<void***>(om + 0x88);
    void** remLast  = *reinterpret_cast<void***>(om + 0x8C);
    for (void** p = remFirst; p != remLast; ++p) {
        reinterpret_cast<FnObjMgrObjArg>(omVt[0xFC / 4])(objMgr, *p);
    }
    g_fnPtrVecResize(om + 0x84, 0u, 0u);

    ++g_statFrameUpdTicks;
    g_statFrameUpdObjs += localObjs;
    if (g_logEnabled) g_ticksFrameUpdTotal += (qpcNow() - t0);
}

// ===========================================================================
// 2. Option 4A: Flat-array PhysicsNodeManager::update (devirtualized filters)
// ===========================================================================

using FnPhysNodeAddRem = void (__attribute__((thiscall)) *)(void*, void*);
using FnPhysNodeUpdate = void (__attribute__((thiscall)) *)(void*, float, int, void*);
using FnPhysNodeVoid   = void (__attribute__((thiscall)) *)(void*);

FnPhysNodeAddRem g_origPhysAdd = nullptr;
FnPhysNodeAddRem g_origPhysRem = nullptr;
FnPhysNodeUpdate g_origPhysUpdate = nullptr;
FnPhysNodeVoid   g_origPhysPostFrameUpdate = nullptr;
void** g_basicPhysSysPtr = nullptr;
uint8_t* g_physPostFrameFlagPtr = nullptr;
void** g_physPostFrameAuxMgrPtr = nullptr;

void* g_trackedPhysMgr = nullptr;
std::vector<void*> g_flatPhysNodes;
bool g_physDirty = true;
uint32_t g_physLiveCount = 0;
uint32_t g_physTombstones = 0;

uint64_t g_statPhysTicks = 0;
uint64_t g_statPhysRebuilds = 0;
uint64_t g_statPhysUpdated = 0;
uint64_t g_statPhysSkipped = 0;
uint64_t g_statPhysDevirt = 0;
uint64_t g_statPhysVcall = 0;
int64_t  g_ticksPhysTotal = 0;

// Verified concrete PhysicsNode vtable pointers for zero-vcall filter reads
void** g_vtPhys0 = nullptr;
void** g_vtPhys1 = nullptr;
void** g_vtPhys2 = nullptr;
void** g_vtPhys3 = nullptr;
void** g_vtPhysBase = nullptr;
void** g_vtPhysStd = nullptr;
void** g_vtPhysRot = nullptr;
void** g_vtPhysSol = nullptr;
bool   g_physVtblDevirtOk = false;

inline bool isKnownStdPhysVtbl(void** vt) noexcept {
    return vt == g_vtPhysStd || vt == g_vtPhysSol || vt == g_vtPhysRot ||
           vt == g_vtPhys0   || vt == g_vtPhys1   || vt == g_vtPhys2   ||
           vt == g_vtPhys3;
}

void rebuildFlatPhysNodes(void* mgr) {
    g_trackedPhysMgr = mgr;
    g_flatPhysNodes.clear();
    const uint8_t* m = static_cast<const uint8_t*>(mgr);
    ListNode* head = *reinterpret_cast<ListNode* const*>(m + 0x0C);
    if (!head) {
        g_physDirty = true;
        return;
    }
    const uint32_t sz = *reinterpret_cast<const uint32_t*>(m + 0x10);
    if (g_flatPhysNodes.capacity() < sz + 64u) {
        g_flatPhysNodes.reserve(sz + 128u);
    }
    // Store oldest-to-newest so push_back + reverse iteration preserves exact retail LIFO order in O(1).
    for (ListNode* cur = head->prev; cur != head; cur = cur->prev) {
        g_flatPhysNodes.push_back(cur->value);
    }
    g_physLiveCount = static_cast<uint32_t>(g_flatPhysNodes.size());
    g_physTombstones = 0;
    g_physDirty = false;
    ++g_statPhysRebuilds;
}

void compactFlatPhysNodes() {
    size_t dst = 0;
    const size_t n = g_flatPhysNodes.size();
    for (size_t i = 0; i < n; ++i) {
        if (g_flatPhysNodes[i] != nullptr) {
            g_flatPhysNodes[dst++] = g_flatPhysNodes[i];
        }
    }
    g_flatPhysNodes.resize(dst);
    g_physLiveCount = static_cast<uint32_t>(dst);
    g_physTombstones = 0;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPhysAdd(void* mgr, void* node) {
    const uint32_t before = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mgr) + 0x10);
    g_origPhysAdd(mgr, node);
    if (mgr != g_trackedPhysMgr || g_physDirty) return;
    const uint32_t after = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mgr) + 0x10);
    if (after == before + 1u) {
        // PhysicsNodeManager::addPhysicsNode inserts at front of m_physicsNodeList;
        // push_back + reverse iteration in hookPhysUpdate preserves exact LIFO order in O(1).
        g_flatPhysNodes.push_back(node);
        ++g_physLiveCount;
    } else if (after != before) {
        g_physDirty = true;
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPhysRem(void* mgr, void* node) {
    const uint32_t before = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mgr) + 0x10);
    g_origPhysRem(mgr, node);
    if (mgr != g_trackedPhysMgr || g_flatPhysNodes.empty()) return;
    // Always null out the removed node even if g_physDirty is already true so an active
    // hookPhysUpdate reverse loop can never dereference a freed IPhysicsNode*.
    bool found = false;
    if (node) {
        for (size_t i = g_flatPhysNodes.size(); i-- > 0; ) {
            if (g_flatPhysNodes[i] == node) {
                g_flatPhysNodes[i] = nullptr;
                if (g_physLiveCount > 0) --g_physLiveCount;
                ++g_physTombstones;
                found = true;
                break;
            }
        }
    }
    if (g_physDirty) return;
    const uint32_t after = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mgr) + 0x10);
    if (after + 1u == before) {
        if (!found) {
            g_physDirty = true;
        }
    } else if (after != before) {
        g_physDirty = true;
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookPhysUpdate(void* mgr, float dt, int unused, void* singleNode) {
    // Server path: always delegate verbatim to retail
    void* gameLogic = g_gameLogicPtr ? *g_gameLogicPtr : nullptr;
    if (gameLogic) {
        using FnIsServer = uint8_t (__attribute__((thiscall)) *)(void*);
        if (reinterpret_cast<FnIsServer>(vtblOf(gameLogic)[0x13C / 4])(gameLogic) != 0) {
            g_origPhysUpdate(mgr, dt, unused, singleNode);
            return;
        }
    }

    if (singleNode != nullptr) {
        g_origPhysUpdate(mgr, dt, unused, singleNode);
        return;
    }

    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    uint8_t* m = static_cast<uint8_t*>(mgr);
    // ++m_updateCount (+0x14)
    *reinterpret_cast<uint32_t*>(m + 0x14) += 1u;
    // basicPhysicsSystem->update(dt) (slot +0x14)
    void* bps = g_basicPhysSysPtr ? *g_basicPhysSysPtr : nullptr;
    if (bps) {
        using FnBpsUpdate = void (__attribute__((thiscall)) *)(void*, float);
        reinterpret_cast<FnBpsUpdate>(vtblOf(bps)[0x14 / 4])(bps, dt);
    }

    const uint32_t listSize = *reinterpret_cast<const uint32_t*>(m + 0x10);
    if (mgr != g_trackedPhysMgr || g_physDirty || listSize != g_physLiveCount) {
        rebuildFlatPhysNodes(mgr);
    } else if (g_physTombstones >= 64u && g_physTombstones * 2u >= g_flatPhysNodes.size()) {
        compactFlatPhysNodes();
    }

    using FnGetObj  = void* (__attribute__((thiscall)) *)(void*);
    using FnGetBool = uint8_t (__attribute__((thiscall)) *)(void*);
    using FnUpdPhys = void (__attribute__((thiscall)) *)(void*, float);

    uint64_t updated = 0;
    uint64_t skipped = 0;
    uint64_t localDevirt = 0;
    uint64_t localVcall = 0;
    const uint32_t resetGen = g_simResetGen;
    for (size_t i = g_flatPhysNodes.size(); i-- > 0; ) {
        if (g_simResetGen != resetGen || i >= g_flatPhysNodes.size()) break;
        if (i >= 4u) {
            void* pNode = g_flatPhysNodes[i - 4u];
            if (pNode) __builtin_prefetch(pNode, 0, 1);
        }
        void* node = g_flatPhysNodes[i];
        if (!node) continue;
        void** nVt = vtblOf(node);
        const uint8_t* nb = static_cast<const uint8_t*>(node);
        const bool isStd  = g_physVtblDevirtOk && isKnownStdPhysVtbl(nVt);
        const bool isBase = g_physVtblDevirtOk && (nVt == g_vtPhysBase);
        if (isStd || isBase) {
            ++localDevirt;
        } else {
            ++localVcall;
        }
        void* obj = (isStd || isBase)
            ? *reinterpret_cast<void* const*>(nb + 0x10)
            : reinterpret_cast<FnGetObj>(nVt[0x28 / 4])(node);
        if (!obj) {
            ++skipped;
            continue;
        }
        void* root = getRootParentInline(obj);
        if ((*reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(root) + 0x04) & 1u) != 0) {
            ++skipped;
            continue;
        }
        if ((*reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x04) & 1u) != 0) {
            ++skipped;
            continue;
        }
        if (isBase) {
            // Static/base PhysicsNode: getHasSeparatePhysicsUpdate()==0, updatePhysics()==ret 4 no-op.
            if (nb[0x0C] == 0u) {
                ++skipped;
                continue;
            }
            ++updated;
            continue;
        }
        const uint8_t hasSep = isStd
            ? nb[0x60]
            : reinterpret_cast<FnGetBool>(nVt[0x100 / 4])(node);
        if (hasSep != 0u) {
            ++skipped;
            continue;
        }
        const uint8_t enabled = isStd
            ? nb[0x0C]
            : reinterpret_cast<FnGetBool>(nVt[0x18 / 4])(node);
        if (enabled == 0u) {
            ++skipped;
            continue;
        }
        reinterpret_cast<FnUpdPhys>(nVt[0xB8 / 4])(node, dt);
        ++updated;
    }

    ++g_statPhysTicks;
    g_statPhysUpdated += updated;
    g_statPhysSkipped += skipped;
    g_statPhysDevirt += localDevirt;
    g_statPhysVcall += localVcall;
    if (g_logEnabled) g_ticksPhysTotal += (qpcNow() - t0);
}

// Flat PhysicsNodeManager::postFrameUpdate (0x006FED50, vtable 0x009193B0 slot +0x24).
// Retail walks m_physicsNodeList forward (head->next = newest-to-oldest). Since
// g_flatPhysNodes stores oldest-to-newest (push_back on front-insert), reverse iteration
// preserves the exact retail node order. Falls back verbatim when g_physDirty is set.
PR_HOOK_ALIGN void __attribute__((thiscall)) hookPhysPostFrameUpdate(void* mgr) {
    void* gameLogic = g_gameLogicPtr ? *g_gameLogicPtr : nullptr;
    if (gameLogic) {
        using FnIsServer = uint8_t (__attribute__((thiscall)) *)(void*);
        if (reinterpret_cast<FnIsServer>(vtblOf(gameLogic)[0x13C / 4])(gameLogic) != 0) {
            g_origPhysPostFrameUpdate(mgr);
            return;
        }
    }

    const uint32_t listSize = mgr
        ? *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mgr) + 0x10)
        : 0u;
    if (!mgr || mgr != g_trackedPhysMgr || g_physDirty || listSize != g_physLiveCount) {
        g_origPhysPostFrameUpdate(mgr);
        return;
    }

    const uint8_t flag = g_physPostFrameFlagPtr ? *g_physPostFrameFlagPtr : 0u;
    using FnGetObj = void* (__attribute__((thiscall)) *)(void*);
    using FnVoid   = void (__attribute__((thiscall)) *)(void*);

    const uint32_t resetGen = g_simResetGen;
    const size_t n = g_flatPhysNodes.size();
    for (size_t i = n; i-- > 0; ) {
        if (g_simResetGen != resetGen || i >= g_flatPhysNodes.size()) break;
        if (i >= 4u) {
            void* pNode = g_flatPhysNodes[i - 4u];
            if (pNode) __builtin_prefetch(pNode, 0, 1);
        }
        void* node = g_flatPhysNodes[i];
        if (!node) continue;
        void** nVt = vtblOf(node);
        const bool isStd  = g_physVtblDevirtOk && isKnownStdPhysVtbl(nVt);
        const bool isBase = g_physVtblDevirtOk && (nVt == g_vtPhysBase);
        void* obj = (isStd || isBase)
            ? *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(node) + 0x10)
            : reinterpret_cast<FnGetObj>(nVt[0x28 / 4])(node);
        if (!obj) continue;
        if ((*reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(obj) + 0x04) & 1u) != 0u) {
            continue;
        }
        if (isBase) {
            continue; // verified slots +0x140 and +0x180 are both ret no-ops
        }
        if (flag != 0u) {
            reinterpret_cast<FnVoid>(nVt[0x140 / 4])(node);
        }
        reinterpret_cast<FnVoid>(nVt[0x180 / 4])(node);
    }

    void* auxMgr = g_physPostFrameAuxMgrPtr ? *g_physPostFrameAuxMgrPtr : nullptr;
    if (auxMgr) {
        reinterpret_cast<FnVoid>(vtblOf(auxMgr)[0x34 / 4])(auxMgr);
    }
}

// ===========================================================================
// 2b. Wave C4: GameClient::predictRemoteObjects (0x004D5460) nullsub skips
// ===========================================================================
// Walks NetworkManager::m_activeDescriptors (+0x44) in exact VC7.1 RB-tree order,
// clearing netObj[0x0C] identically, and skips indirect calls to verified ICF-folded
// `ret 4` nullsub ::predict implementations (0x005AB2A0, 0x0057F33A).
// Detoured at function entry so bench/hook's callsite hook at 0x1C060E chains cleanly.
using FnPredictRemote = uint8_t (__attribute__((thiscall)) *)(void*, float);
using FnNetObjPredict = void (__attribute__((thiscall)) *)(void*, float);

FnPredictRemote g_origPredictRemote = nullptr;
uint8_t* g_predRemoteStubPage = nullptr;
size_t   g_predRemoteStubUsed = 0u;
void**   g_netMgrPtr = nullptr;
void**   g_playerMgrPtrPred = nullptr;
double*  g_gameClockPtr = nullptr;
void*    g_nullPredictFn1 = nullptr;
void*    g_nullPredictFn2 = nullptr;

uint64_t g_statPredRemoteTicks = 0;
uint64_t g_statPredNullSkip = 0;

PR_HOOK_ALIGN uint8_t __attribute__((thiscall)) hookPredictRemoteObjects(void* gameClient, float unusedDt) {
    void* netMgr = g_netMgrPtr ? *g_netMgrPtr : nullptr;
    void* playerMgr = g_playerMgrPtrPred ? *g_playerMgrPtrPred : nullptr;
    if (!netMgr || !playerMgr || !g_gameClockPtr) {
        return g_origPredictRemote(gameClient, unusedDt);
    }

    const float now = static_cast<float>((*g_gameClockPtr) * 1000.0);
    uint16_t skipId1 = 0u;
    uint16_t skipId2 = 0u;

    using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
    void* localPlayer = reinterpret_cast<FnGetPtr>(vtblOf(playerMgr)[0x30 / 4])(playerMgr);
    if (localPlayer) {
        void** pVt = vtblOf(localPlayer);
        void* veh1 = reinterpret_cast<FnGetPtr>(pVt[0x44 / 4])(localPlayer);
        if (veh1) {
            void* no1 = reinterpret_cast<FnGetPtr>(vtblOf(veh1)[0xD4 / 4])(veh1);
            if (no1) skipId1 = *reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(no1) + 0x04);
        }
        void* veh2 = reinterpret_cast<FnGetPtr>(pVt[0xA0 / 4])(localPlayer);
        if (veh2) {
            void* no2 = reinterpret_cast<FnGetPtr>(vtblOf(veh2)[0xD4 / 4])(veh2);
            if (no2) skipId2 = *reinterpret_cast<const uint16_t*>(static_cast<const uint8_t*>(no2) + 0x04);
        }
    }

    const auto* mapBase = static_cast<const uint8_t*>(netMgr) + 0x44;
    RbNode* head = *reinterpret_cast<RbNode* const*>(mapBase + 0x04);
    RbNode* it = head ? head->left : nullptr;
    uint64_t localNullSkip = 0;

    while (it && it != head) {
        const auto* desc = static_cast<const uint8_t*>(it->value);
        if (desc) {
            const uint8_t* grpBegin = *reinterpret_cast<const uint8_t* const*>(desc + 0x10);
            const uint8_t* grpEnd   = *reinterpret_cast<const uint8_t* const*>(desc + 0x14);
            if (grpBegin && grpBegin != grpEnd) {
                void* const* firstVec    = *reinterpret_cast<void* const* const*>(grpBegin + 0x04);
                void* const* firstVecEnd = *reinterpret_cast<void* const* const*>(grpBegin + 0x08);
                if (firstVec && firstVec != firstVecEnd && *firstVec &&
                    static_cast<const uint8_t*>(*firstVec)[0x0C] != 0u) {
                    const uint16_t gid = *reinterpret_cast<const uint16_t*>(desc + 0x04);
                    if (gid != skipId1 && gid != skipId2) {
                        for (const uint8_t* grp = grpBegin; grp != grpEnd; grp += 0x10) {
                            void* const* cur  = *reinterpret_cast<void* const* const*>(grp + 0x04);
                            void* const* last = *reinterpret_cast<void* const* const*>(grp + 0x08);
                            for (; cur != last; ++cur) {
                                auto* obj = static_cast<uint8_t*>(*cur);
                                auto* netObj = *reinterpret_cast<uint8_t* const*>(obj + 0x18);
                                if (!netObj) continue;
                                netObj[0x0C] = 0u;
                                void* predFn = vtblOf(netObj)[0x14 / 4];
                                if (predFn == g_nullPredictFn1 || predFn == g_nullPredictFn2) {
                                    ++localNullSkip;
                                    continue;
                                }
                                reinterpret_cast<FnNetObjPredict>(predFn)(netObj, now);
                            }
                        }
                    }
                }
            }
        }
        if (!it->isnil) {
            it = vc71NextNode<RbNode, &RbNode::isnil>(it);
        } else {
            break;
        }
    }

    ++g_statPredRemoteTicks;
    g_statPredNullSkip += localNullSkip;
    return 1u;
}

// ===========================================================================
// 3. Wave A3: PlayerManager::getPlayersSortedByScore / getPlayersSortedByRank
//    O(N^3) linked-list selection sort -> O(N log N) flat sort with in-place
//    VC7.1 std::list node overwrite (zero heap allocations on steady state).
// ===========================================================================

// Verified against PRBF2.exe v1.9.0.1:
// - ctor 0x004D9399 / dtor 0x004D922B store vtable 0x008AA5A8 (RVA 0x4AA5A8)
// - slot +0x48 (idx 18): 0x004D8EF0 getPlayersSortedByScore() -> calls sortByScore (0x004D8CB0)
// - slot +0x50 (idx 20): 0x004D8F10 getPlayersSortedByRank()  -> calls sortByRank  (0x004D8A30)
// - Both helpers clear/refill & return this + 0x24 (m_playersByRank), NOT this + 0x18.
constexpr uintptr_t kVtable_PlayerManagerRva      = 0x4AA5A8u;
constexpr int       kSlot_Pm_GetSortedByScore     = 0x48 / 4;
constexpr int       kSlot_Pm_GetSortedByRank      = 0x50 / 4;
constexpr uintptr_t kFn_Pm_GetSortedByScoreRva    = 0x0D8EF0u;
constexpr uintptr_t kFn_Pm_GetSortedByRankRva     = 0x0D8F10u;
constexpr uintptr_t kPm_PlayersOff                = 0x0Cu;
constexpr uintptr_t kPm_PlayersByRankOff          = 0x24u;
constexpr int       kPlayer_Vtbl_GetScoreData     = 0x170 / 4;
constexpr int       kPlayer_Vtbl_GetTimeConnected = 0x188 / 4;

struct VC71PlayerList {
    uint32_t allocPad; // +0x00
    ListNode* head;    // +0x04
    uint32_t size;     // +0x08
};
static_assert(sizeof(VC71PlayerList) == 0x0C, "VC7.1 std::list must be 12 bytes on x86-32");

struct PlayerSortEntry {
    void* player;
    double timeConnected;
    uint32_t rank;
    int32_t score;
    int32_t field08;
    int32_t field10;
    uint32_t origIdx;
};

using FnPmGetSortedList = VC71PlayerList* (__attribute__((thiscall)) *)(void*);
using FnPlayerGetScoreData = const uint8_t* (__attribute__((thiscall)) *)(void*);
using FnPlayerGetTimeConn  = double (__attribute__((thiscall)) *)(void*);

FnPmGetSortedList g_origPmGetSortedByScore = nullptr;
FnPmGetSortedList g_origPmGetSortedByRank  = nullptr;

std::vector<PlayerSortEntry> g_playerSortBuf;
uint64_t g_statSortByScoreFast = 0;
uint64_t g_statSortByScoreFb   = 0;
uint64_t g_statSortByRankFast  = 0;
uint64_t g_statSortByRankFb    = 0;

inline bool beatsRankSentinel(const PlayerSortEntry& e) noexcept {
    if (e.rank > 0u) return true;
    if (e.score > -999999) return true;
    if (e.score != -999999) return false;
    if (e.field08 < -999999) return true;
    if (e.field08 != -999999) return false;
    if (e.field10 < 999999) return true;
    if (e.field10 != 999999) return false;
    return e.timeConnected > 999999.0;
}

inline bool beatsScoreSentinel(const PlayerSortEntry& e) noexcept {
    if (e.score > -999999) return true;
    if (e.score != -999999) return false;
    if (e.field08 > -999999) return true;
    if (e.field08 != -999999) return false;
    if (e.field10 < 999999) return true;
    if (e.field10 != 999999) return false;
    return e.timeConnected > 999999.0;
}

template <bool ByRank>
VC71PlayerList* sortPlayersFast(void* pm, FnPmGetSortedList origFn,
                                uint64_t& statFast, uint64_t& statFb) {
    auto* pmBytes = static_cast<uint8_t*>(pm);
    const auto* inList = reinterpret_cast<const VC71PlayerList*>(pmBytes + kPm_PlayersOff);
    auto* outList = reinterpret_cast<VC71PlayerList*>(pmBytes + kPm_PlayersByRankOff);

    const uint32_t inSize = inList->size;
    const uint32_t outSize = outList->size;
    ListNode* inHead = inList->head;
    ListNode* outHead = outList->head;

    if (!inHead || !outHead || inSize != outSize) {
        ++statFb;
        return origFn(pm);
    }
    if (inSize == 0u) {
        ++statFast;
        return outList;
    }

    g_playerSortBuf.clear();
    if (g_playerSortBuf.capacity() < inSize) {
        g_playerSortBuf.reserve(std::max<size_t>(inSize, 128u));
    }

    uint32_t idx = 0u;
    for (ListNode* cur = inHead->next; cur != inHead; cur = cur->next, ++idx) {
        if (!cur || idx >= inSize) {
            ++statFb;
            return origFn(pm);
        }
        void* player = cur->value;
        if (!player) {
            ++statFb;
            return origFn(pm);
        }
        void** pVt = vtblOf(player);
        const uint8_t* sd = reinterpret_cast<FnPlayerGetScoreData>(pVt[kPlayer_Vtbl_GetScoreData])(player);
        if (!sd) {
            ++statFb;
            return origFn(pm);
        }
        const double tc = reinterpret_cast<FnPlayerGetTimeConn>(pVt[kPlayer_Vtbl_GetTimeConnected])(player);
        if (!std::isfinite(tc)) {
            ++statFb;
            return origFn(pm);
        }
        PlayerSortEntry e{};
        e.player = player;
        e.timeConnected = tc;
        e.rank = *reinterpret_cast<const uint32_t*>(sd + 0x20);
        e.score = *reinterpret_cast<const int32_t*>(sd + 0x00);
        e.field08 = *reinterpret_cast<const int32_t*>(sd + 0x08);
        e.field10 = *reinterpret_cast<const int32_t*>(sd + 0x10);
        e.origIdx = idx;

        // Fall back if any player cannot beat retail's initial selection-sort sentinel.
        const bool eligible = ByRank ? beatsRankSentinel(e) : beatsScoreSentinel(e);
        if (!eligible) {
            ++statFb;
            return origFn(pm);
        }
        g_playerSortBuf.push_back(e);
    }
    if (idx != inSize) {
        ++statFb;
        return origFn(pm);
    }

    if constexpr (ByRank) {
        // sortByRank: rank desc (u32), score desc (i32), field08 asc (i32), field10 asc (i32), timeConnected desc (f64)
        std::sort(g_playerSortBuf.begin(), g_playerSortBuf.end(),
                  [](const PlayerSortEntry& a, const PlayerSortEntry& b) {
                      if (a.rank != b.rank) return a.rank > b.rank;
                      if (a.score != b.score) return a.score > b.score;
                      if (a.field08 != b.field08) return a.field08 < b.field08;
                      if (a.field10 != b.field10) return a.field10 < b.field10;
                      if (a.timeConnected != b.timeConnected) return a.timeConnected > b.timeConnected;
                      return a.origIdx < b.origIdx;
                  });
    } else {
        // sortByScore: score desc (i32), field08 desc (i32), field10 asc (i32), timeConnected desc (f64)
        std::sort(g_playerSortBuf.begin(), g_playerSortBuf.end(),
                  [](const PlayerSortEntry& a, const PlayerSortEntry& b) {
                      if (a.score != b.score) return a.score > b.score;
                      if (a.field08 != b.field08) return a.field08 > b.field08;
                      if (a.field10 != b.field10) return a.field10 < b.field10;
                      if (a.timeConnected != b.timeConnected) return a.timeConnected > b.timeConnected;
                      return a.origIdx < b.origIdx;
                  });
    }

    // Retail deduplicates matching IPlayer* entries; identical pointers share identical keys so they are adjacent.
    for (size_t i = 1u; i < g_playerSortBuf.size(); ++i) {
        if (g_playerSortBuf[i].player == g_playerSortBuf[i - 1u].player) {
            ++statFb;
            return origFn(pm);
        }
    }

    ListNode* dst = outHead->next;
    for (size_t i = 0u; i < g_playerSortBuf.size(); ++i) {
        if (!dst || dst == outHead) {
            ++statFb;
            return origFn(pm);
        }
        dst->value = g_playerSortBuf[i].player;
        dst = dst->next;
    }

    ++statFast;
    return outList;
}

PR_HOOK_ALIGN VC71PlayerList* __attribute__((thiscall)) hookPmGetPlayersSortedByScore(void* pm) {
    return sortPlayersFast<false>(pm, g_origPmGetSortedByScore, g_statSortByScoreFast, g_statSortByScoreFb);
}

PR_HOOK_ALIGN VC71PlayerList* __attribute__((thiscall)) hookPmGetPlayersSortedByRank(void* pm) {
    return sortPlayersFast<true>(pm, g_origPmGetSortedByRank, g_statSortByRankFast, g_statSortByRankFb);
}

void installPlayerMgrSortHooks(uint8_t* exeBase, SimOptLogFn logFn) {
    int scoreOk = 0;
    int rankOk = 0;
    void* orig = nullptr;
    void** vtPm = reinterpret_cast<void**>(exeBase + kVtable_PlayerManagerRva);
    if (patchVtableSlotRva(vtPm, kSlot_Pm_GetSortedByScore, exeBase, kFn_Pm_GetSortedByScoreRva,
                           reinterpret_cast<const void*>(&hookPmGetPlayersSortedByScore),
                           &orig, logFn, "PlayerMgr::getPlayersSortedByScore")) {
        g_origPmGetSortedByScore = reinterpret_cast<FnPmGetSortedList>(orig);
        scoreOk = 1;
    }
    if (patchVtableSlotRva(vtPm, kSlot_Pm_GetSortedByRank, exeBase, kFn_Pm_GetSortedByRankRva,
                           reinterpret_cast<const void*>(&hookPmGetPlayersSortedByRank),
                           &orig, logFn, "PlayerMgr::getPlayersSortedByRank")) {
        g_origPmGetSortedByRank = reinterpret_cast<FnPmGetSortedList>(orig);
        rankOk = 1;
    }
    if (logFn) {
        logFn("sim_opt PlayerManager sort hooks installed: score=%d/1 rank=%d/1", scoreOk, rankOk);
    }
}

} // namespace

void initSimPhysNodes(uint8_t* exeBase) {
    using namespace proffsets::exe;
    g_fnGetTickCount      = reinterpret_cast<FnGetTickCount>(exeBase + kFn_WorldPref_GetTickCount);
    g_fnCheckMessages     = reinterpret_cast<FnObjMgrCheckMsgs>(exeBase + kFn_ObjMgr_CheckMessages);
    g_fnEbTmplPropsUsed   = reinterpret_cast<FnEbTmplPropsUsed>(exeBase + kFn_EbTmpl_PropsUsedRva);
    g_fnFindOwningPCO     = reinterpret_cast<FnFindOwningPCO>(exeBase + kFn_FindOwningPCORva);
    g_fnObjMgrFrameHelper = reinterpret_cast<FnObjMgrVoid>(exeBase + kFn_ObjMgr_FrameUpdateHelperRva);
    g_effectBundleVtbl       = exeBase + kVtable_EffectBundle;
    g_fnObjGetAbsPos         = exeBase + kFn_Obj_GetAbsPos;
    g_fnObjGetUpdateFreqType = exeBase + kFn_Obj_GetUpdateFreqType;
    g_exeTerrainPtr          = reinterpret_cast<void**>(exeBase + kGlobal_ExeTerrain);
    g_cullUpdateFactorPtr = reinterpret_cast<float**>(exeBase + kGlobal_CullUpdateFactor);
    g_cidEngine           = *reinterpret_cast<const uint32_t*>(exeBase + kGlobal_CID_EngineTmpl);
    g_cidFireArm          = *reinterpret_cast<const uint32_t*>(exeBase + kGlobal_CID_GenericFireArmTmpl);
    g_cidEffectBundle     = *reinterpret_cast<const uint32_t*>(exeBase + kGlobal_CID_EffectBundleTmpl);
    g_cidAirDraftEff      = *reinterpret_cast<const uint32_t*>(exeBase + kGlobal_CID_AirDraftEffTmpl);
    g_cidWheelEff         = *reinterpret_cast<const uint32_t*>(exeBase + kGlobal_CID_WheelEffTmpl);
    g_basicPhysSysPtr        = reinterpret_cast<void**>(exeBase + kGlobal_BasicPhysicsSystem);
    g_physPostFrameFlagPtr   = exeBase + kGlobal_PhysPostFrameFlagRva;
    g_physPostFrameAuxMgrPtr = reinterpret_cast<void**>(exeBase + kGlobal_PhysPostFrameAuxMgrRva);
    g_netMgrPtr              = reinterpret_cast<void**>(exeBase + kGlobal_NetworkManager);
    g_playerMgrPtrPred       = reinterpret_cast<void**>(exeBase + kGlobal_PlayerManager);
    g_gameClockPtr           = reinterpret_cast<double*>(exeBase + kGlobal_GameClockRva);

    // Verify exact machine-code bytes & vtable slots before enabling PhysicsNode devirtualization.
    static const uint8_t kGetEnBytes[4]  = {0x8A, 0x41, 0x0C, 0xC3};
    static const uint8_t kGetObjBytes[4] = {0x8B, 0x41, 0x10, 0xC3};
    static const uint8_t kGetSepBytes[4] = {0x8A, 0x41, 0x60, 0xC3};
    static const uint8_t kRetFalse[3]    = {0x32, 0xC0, 0xC3};
    static const uint8_t kRet4[3]        = {0xC2, 0x04, 0x00};
    static const uint8_t kRetNoop[1]     = {0xC3};

    void* fnEn   = exeBase + kFn_PhysGetEnabledRva;
    void* fnObj  = exeBase + kFn_PhysGetObjectRva;
    void* fnSep  = exeBase + kFn_PhysGetSepRva;
    void* fnFls  = exeBase + kFn_PhysRetFalseRva;
    void* fnNo4  = exeBase + kFn_NullPredict1Rva;
    void* fnNoop = exeBase + kFn_PhysRetNoopRva;

    const bool gettersOk =
        (std::memcmp(fnEn,   kGetEnBytes,  sizeof(kGetEnBytes))  == 0) &&
        (std::memcmp(fnObj,  kGetObjBytes, sizeof(kGetObjBytes)) == 0) &&
        (std::memcmp(fnSep,  kGetSepBytes, sizeof(kGetSepBytes)) == 0) &&
        (std::memcmp(fnFls,  kRetFalse,    sizeof(kRetFalse))    == 0) &&
        (std::memcmp(fnNo4,  kRet4,        sizeof(kRet4))        == 0) &&
        (std::memcmp(fnNoop, kRetNoop,     sizeof(kRetNoop))     == 0);

    g_vtPhys0    = reinterpret_cast<void**>(exeBase + kVt_PhysNode_0Rva);
    g_vtPhys1    = reinterpret_cast<void**>(exeBase + kVt_PhysNode_1Rva);
    g_vtPhys2    = reinterpret_cast<void**>(exeBase + kVt_PhysNode_2Rva);
    g_vtPhys3    = reinterpret_cast<void**>(exeBase + kVt_PhysNode_3Rva);
    g_vtPhysBase = reinterpret_cast<void**>(exeBase + kVt_PhysNode_BaseRva);
    g_vtPhysStd  = reinterpret_cast<void**>(exeBase + kVt_PhysNode_StdRva);
    g_vtPhysRot  = reinterpret_cast<void**>(exeBase + kVt_PhysNode_RotRva);
    g_vtPhysSol  = reinterpret_cast<void**>(exeBase + kVt_PhysNode_SolRva);

    bool vtblsOk = gettersOk;
    if (vtblsOk) {
        void** const stdVtbls[] = {g_vtPhys0, g_vtPhys1, g_vtPhys2, g_vtPhys3, g_vtPhysStd, g_vtPhysRot, g_vtPhysSol};
        for (void** vt : stdVtbls) {
            if (vt[0x18 / 4] != fnEn || vt[0x28 / 4] != fnObj || vt[0x100 / 4] != fnSep) {
                vtblsOk = false;
                break;
            }
        }
        if (vtblsOk && (g_vtPhysBase[0x18 / 4] != fnEn || g_vtPhysBase[0x28 / 4] != fnObj ||
                        g_vtPhysBase[0x100 / 4] != fnFls || g_vtPhysBase[0xB8 / 4] != fnNo4 ||
                        g_vtPhysBase[0x140 / 4] != fnNoop || g_vtPhysBase[0x180 / 4] != fnNoop)) {
            vtblsOk = false;
        }
    }
    g_physVtblDevirtOk = vtblsOk;
}

int installObjMgrUpdateHooks(uint8_t* exeBase, SimOptLogFn logFn) {
    using namespace proffsets::exe;
    int omOk = 0;
    void* orig = nullptr;
    void** vtObjMgr = reinterpret_cast<void**>(exeBase + kVtable_ObjectManager);
    if (patchVtableSlotRva(vtObjMgr, kSlot_ObjMgr_AddToUpdate, exeBase, kFn_ObjMgr_AddToUpdate,
                           reinterpret_cast<const void*>(&hookAddObjectToUpdate), &orig, logFn, "ObjMgr::addToUpdate")) {
        g_origAddToUpdate = reinterpret_cast<FnObjMgrObjArg>(orig);
        ++omOk;
    }
    if (patchVtableSlotRva(vtObjMgr, kSlot_ObjMgr_RemFromUpdate, exeBase, kFn_ObjMgr_RemFromUpdate,
                           reinterpret_cast<const void*>(&hookRemoveObjectFromUpdate), &orig, logFn, "ObjMgr::remFromUpdate")) {
        g_origRemFromUpdate = reinterpret_cast<FnObjMgrObjArg>(orig);
        ++omOk;
    }
    if (patchVtableSlotRva(vtObjMgr, kSlot_ObjMgr_Unregister, exeBase, kFn_ObjMgr_Unregister,
                           reinterpret_cast<const void*>(&hookUnregisterObject), &orig, logFn, "ObjMgr::unregister")) {
        g_origUnregister = reinterpret_cast<FnObjMgrObjArg>(orig);
        ++omOk;
    }
    if (patchVtableSlotRva(vtObjMgr, kSlot_ObjMgr_DeleteAllReg, exeBase, kFn_ObjMgr_DeleteAllReg,
                           reinterpret_cast<const void*>(&hookDeleteAllRegisteredObjects), &orig, logFn, "ObjMgr::deleteAllReg")) {
        g_origDeleteAllReg = reinterpret_cast<FnObjMgrVoid>(orig);
        ++omOk;
    }
    if (omOk == 4 &&
        patchVtableSlotRva(vtObjMgr, kSlot_ObjectMgr_UpdateObjects, exeBase, kFn_ObjMgr_UpdateObjects,
                           reinterpret_cast<const void*>(&hookUpdateObjects), &orig, logFn, "ObjMgr::updateObjects")) {
        g_origUpdateObjects = reinterpret_cast<FnObjMgrUpdateObjects>(orig);
        ++omOk;
    }

    int frameUpdOk = 0;
    if (patchVtableSlotRva(vtObjMgr, kSlot_ObjMgr_AddFrameUpdate, exeBase, kFn_ObjMgr_AddFrameUpdateRva,
                           reinterpret_cast<const void*>(&hookAddFrameUpdate), &orig, logFn, "ObjMgr::addFrameUpdate")) {
        g_origAddFrameUpdate = reinterpret_cast<FnObjMgrObjArg>(orig);
        ++frameUpdOk;
    }
    if (patchVtableSlotRva(vtObjMgr, kSlot_ObjMgr_RemFrameUpdate, exeBase, kFn_ObjMgr_RemFrameUpdateRva,
                           reinterpret_cast<const void*>(&hookRemoveFrameUpdate), &orig, logFn, "ObjMgr::remFrameUpdate")) {
        g_origRemFrameUpdate = reinterpret_cast<FnObjMgrObjArg>(orig);
        ++frameUpdOk;
    }
    if (frameUpdOk == 2 && g_origUnregister != nullptr) {
        static const uint8_t kFrameUpdPrologue[7] = {0x55, 0x8B, 0xEC, 0x56, 0x57, 0x8B, 0xF9};
        if (patchDetourWithTrampoline(
                exeBase + kFn_ObjMgr_FrameUpdatesRva,
                kFrameUpdPrologue, sizeof(kFrameUpdPrologue),
                reinterpret_cast<const void*>(&hookFrameUpdates),
                reinterpret_cast<void**>(&g_origFrameUpdates),
                g_frameUpdStubPage, g_frameUpdStubUsed,
                logFn,
                "ObjMgr::handleFrameUpdates")) {
            ++frameUpdOk;
            if (g_frameUpdStubPage) {
                protectExecStubReadOnly(g_frameUpdStubPage);
            }
        }
    }
    if (logFn) {
        logFn("sim_opt Wave D4 hooks installed: frameUpd=%d/3 physDevirt=%d",
              frameUpdOk, g_physVtblDevirtOk ? 1 : 0);
    }
    return omOk;
}

int installPhysNodeMgrHooks(uint8_t* exeBase, SimOptLogFn logFn) {
    using namespace proffsets::exe;
    int pnOk = 0;
    void* orig = nullptr;
    void** vtPhysMgr = reinterpret_cast<void**>(exeBase + kVtable_PhysicsNodeMgr);
    if (patchVtableSlotRva(vtPhysMgr, kSlot_PhysNodeMgr_Add, exeBase, kFn_PhysNodeMgr_Add,
                           reinterpret_cast<const void*>(&hookPhysAdd), &orig, logFn, "PhysNodeMgr::add")) {
        g_origPhysAdd = reinterpret_cast<FnPhysNodeAddRem>(orig);
        ++pnOk;
    }
    if (patchVtableSlotRva(vtPhysMgr, kSlot_PhysNodeMgr_Remove, exeBase, kFn_PhysNodeMgr_Remove,
                           reinterpret_cast<const void*>(&hookPhysRem), &orig, logFn, "PhysNodeMgr::remove")) {
        g_origPhysRem = reinterpret_cast<FnPhysNodeAddRem>(orig);
        ++pnOk;
    }
    int postFrameOk = 0;
    if (pnOk == 2 &&
        patchVtableSlotRva(vtPhysMgr, kSlot_PhysicsNodeMgr_Update, exeBase, kFn_PhysNodeMgr_Update,
                           reinterpret_cast<const void*>(&hookPhysUpdate), &orig, logFn, "PhysNodeMgr::update")) {
        g_origPhysUpdate = reinterpret_cast<FnPhysNodeUpdate>(orig);
        ++pnOk;
    }
    if (g_origPhysAdd && g_origPhysRem &&
        patchVtableSlotRva(vtPhysMgr, kSlot_PhysNodeMgr_PostFrameUpdate, exeBase, kFn_PhysNodeMgr_PostFrameUpdateRva,
                           reinterpret_cast<const void*>(&hookPhysPostFrameUpdate), &orig, logFn, "PhysNodeMgr::postFrameUpdate")) {
        g_origPhysPostFrameUpdate = reinterpret_cast<FnPhysNodeVoid>(orig);
        postFrameOk = 1;
    }

    int predNullOk = 0;
    static const uint8_t kRet4Bytes[3] = {0xC2, 0x04, 0x00};
    uint8_t* null1 = exeBase + kFn_NullPredict1Rva;
    uint8_t* null2 = exeBase + kFn_NullPredict2Rva;
    g_nullPredictFn1 = (std::memcmp(null1, kRet4Bytes, sizeof(kRet4Bytes)) == 0) ? null1 : nullptr;
    g_nullPredictFn2 = (std::memcmp(null2, kRet4Bytes, sizeof(kRet4Bytes)) == 0) ? null2 : nullptr;
    if (g_nullPredictFn1 || g_nullPredictFn2) {
        static const uint8_t kPredRemoteExpected[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x14};
        if (patchDetourWithTrampoline(
                exeBase + kFn_PredictRemote,
                kPredRemoteExpected, sizeof(kPredRemoteExpected),
                reinterpret_cast<const void*>(&hookPredictRemoteObjects),
                reinterpret_cast<void**>(&g_origPredictRemote),
                g_predRemoteStubPage, g_predRemoteStubUsed,
                logFn,
                "GameClient::predictRemoteObjects")) {
            predNullOk = 1;
            if (g_predRemoteStubPage) {
                protectExecStubReadOnly(g_predRemoteStubPage);
            }
        }
    }
    if (logFn) {
        logFn("sim_opt Wave C4 hooks installed: postFrameUpdate=%d/1 predictRemote=%d/1 (null1=%p null2=%p)",
              postFrameOk, predNullOk, g_nullPredictFn1, g_nullPredictFn2);
    }

    installPlayerMgrSortHooks(exeBase, logFn);
    return pnOk;
}

void resetSimPhysNodeCaches() {
    ++g_simResetGen;
    g_flatUpdate.clear();
    g_ebMeta.clear();
    g_ebTmplPropsCache.clear();
    g_ebTmplPropsCacheCount = 0;
    g_nonEbIndices.clear();
    g_pendingMidAdds.clear();
    g_pendingMidAddSeq = 0;
    g_sweepPhase = 0u;
    g_flatLiveCount = 0;
    g_flatTombstones = 0;
    g_flatDirty = true;
    g_nonEbDirty = false;
    g_compactMetaBuf.clear();
    g_mergeUpdateBuf.clear();
    g_flatPhysNodes.clear();
    g_physLiveCount = 0;
    g_physTombstones = 0;
    g_physDirty = true;
    g_trackedPhysMgr = nullptr;
    g_trackedObjMgr = nullptr;
    g_flatFrameUpdate.clear();
    g_flatFrameLiveCount = 0;
    g_flatFrameTombstones = 0;
    g_flatFrameDirty = true;
    g_trackedFrameObjMgr = nullptr;
    g_playerSortBuf.clear();
}

bool hasSimPhysNodeStats() noexcept {
    return g_statUpdTicks != 0 || g_statPhysTicks != 0 ||
           g_statFrameUpdTicks != 0 ||
           g_statPredRemoteTicks != 0 ||
           g_statSortByScoreFast != 0 || g_statSortByScoreFb != 0 ||
           g_statSortByRankFast != 0 || g_statSortByRankFb != 0;
}

void logSimPhysNodeStats(SimOptLogFn logFn, double toMs) {
    const double updMsPerTick = g_statUpdTicks ? (g_ticksUpdTotal * toMs / g_statUpdTicks) : 0.0;

    logFn("sim_opt updateObjects: ticks=%llu avg=%.3fms/t rebuilds=%llu incAdd=%llu incRem=%llu | ebDormantSkip=%.1f/t ebConstSkip=%.1f/t ebConstRej(w=%.1f p=%.1f k=%.1f t=%.1f c=%.1f i=%.1f) ebActiveCall=%.1f/t (water=%.1f keep=%.1f ttl=%.1f inst=%.1f play=%.1f) otherCall=%.1f/t distSkip=%.1f/t flag1Skip=%.1f/t",
          static_cast<unsigned long long>(g_statUpdTicks), updMsPerTick,
          static_cast<unsigned long long>(g_statUpdRebuilds),
          static_cast<unsigned long long>(g_statUpdIncAdd),
          static_cast<unsigned long long>(g_statUpdIncRem),
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbDormantSkip) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbConstSkip) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbConstRejWater) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbConstRejProps) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbConstRejKeep) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbConstRejTtl) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbConstRejCache) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbConstRejInit) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbActiveCall) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbActWater) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbActKeep) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbActTtl) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbActInst) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdEbActPlay) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdOtherCall) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdDistSkip) / g_statUpdTicks) : 0.0,
          g_statUpdTicks ? (static_cast<double>(g_statUpdFlag1Skip) / g_statUpdTicks) : 0.0);

    if (g_statFrameUpdTicks) {
        logFn("sim_opt frameUpd: ticks=%llu avg=%.3fms/t avgObjs=%.1f/t reb=%llu",
              static_cast<unsigned long long>(g_statFrameUpdTicks),
              g_ticksFrameUpdTotal * toMs / g_statFrameUpdTicks,
              static_cast<double>(g_statFrameUpdObjs) / g_statFrameUpdTicks,
              static_cast<unsigned long long>(g_statFrameUpdRebuilds));
    }

    if (g_statPredRemoteTicks) {
        logFn("sim_opt predictRemote: ticks=%llu predNullSkip=%.1f/t",
              static_cast<unsigned long long>(g_statPredRemoteTicks),
              static_cast<double>(g_statPredNullSkip) / g_statPredRemoteTicks);
    }

    if (g_statSortByScoreFast || g_statSortByScoreFb || g_statSortByRankFast || g_statSortByRankFb) {
        logFn("sim_opt playerSort: sortByScoreFast=%llu sortByScoreFb=%llu sortByRankFast=%llu sortByRankFb=%llu",
              static_cast<unsigned long long>(g_statSortByScoreFast),
              static_cast<unsigned long long>(g_statSortByScoreFb),
              static_cast<unsigned long long>(g_statSortByRankFast),
              static_cast<unsigned long long>(g_statSortByRankFb));
    }
}

void logSimPhysNodeAndFiStats(SimOptLogFn logFn, double toMs,
                              uint64_t fiUpdates, int64_t fiTicks,
                              uint64_t fiNodes, uint64_t fiSnapshots,
                              uint64_t fiParentSoldiers,
                              uint64_t fiStationaryPcos) {
    const double physMsPerTick = g_statPhysTicks ? (g_ticksPhysTotal * toMs / g_statPhysTicks) : 0.0;
    const double fiMsPerTick = fiUpdates ? (fiTicks * toMs / fiUpdates) : 0.0;
    logFn("sim_opt physNode: ticks=%llu avg=%.3fms/t rebuilds=%llu updated=%.1f/t skipped=%.1f/t devirt=%.1f/t vcall=%.1f/t | frameInterpUpd: ticks=%llu avg=%.3fms/t nodes=%.1f/t snaps=%.1f/t parentSoldiers=%llu stationaryPcos=%llu",
          static_cast<unsigned long long>(g_statPhysTicks), physMsPerTick,
          static_cast<unsigned long long>(g_statPhysRebuilds),
          g_statPhysTicks ? (static_cast<double>(g_statPhysUpdated) / g_statPhysTicks) : 0.0,
          g_statPhysTicks ? (static_cast<double>(g_statPhysSkipped) / g_statPhysTicks) : 0.0,
          g_statPhysTicks ? (static_cast<double>(g_statPhysDevirt) / g_statPhysTicks) : 0.0,
          g_statPhysTicks ? (static_cast<double>(g_statPhysVcall) / g_statPhysTicks) : 0.0,
          static_cast<unsigned long long>(fiUpdates), fiMsPerTick,
          fiUpdates ? (static_cast<double>(fiNodes) / fiUpdates) : 0.0,
          fiUpdates ? (static_cast<double>(fiSnapshots) / fiUpdates) : 0.0,
          static_cast<unsigned long long>(fiParentSoldiers),
          static_cast<unsigned long long>(fiStationaryPcos));
}

} // namespace propti::sim
