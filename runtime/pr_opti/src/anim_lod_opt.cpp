#include "frame_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <iterator>
#include <vector>

#include "object_drawer_opt.h"
#include "pr_offsets.h"
#include "timing.h"

namespace propti::frame {

namespace {

template <typename Slot, typename KeyPtr, KeyPtr Slot::*KeyMember, size_t Cap = 512u, uint32_t MaxProbe = 16u>
struct OpenAddrCache {
    static_assert((Cap & (Cap - 1u)) == 0u && Cap > 0u, "Cap must be a power of 2");
    static constexpr uint32_t kMask = static_cast<uint32_t>(Cap - 1u);
    static constexpr uint32_t kMaxLoad = static_cast<uint32_t>((Cap * 3u) / 4u);

    struct LookupResult {
        Slot* slot;
        bool hit;
    };

    Slot slots[Cap]{};
    uint32_t count = 0u;
    uint32_t lastFrameSeen = 0u;

    static inline uint32_t hashIdx(KeyPtr key) noexcept {
        // Shift out 64B alignment zeros and avalanche so 0x400-aligned pointers spread evenly.
        uint32_t x = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(key) >> 6);
        x = (x ^ (x >> 16)) * 0x45D9F3Bu;
        x = (x ^ (x >> 16)) * 0x45D9F3Bu;
        x = x ^ (x >> 16);
        return x & kMask;
    }

    inline Slot* find(KeyPtr key) noexcept {
        if (!key) return nullptr;
        const uint32_t start = hashIdx(key);
        for (uint32_t p = 0u; p < MaxProbe; ++p) {
            Slot& s = slots[(start + p) & kMask];
            if (s.*KeyMember == key) return &s;
            if (s.*KeyMember == nullptr) return nullptr;
        }
        return nullptr;
    }

    void reinsertKept(const Slot* kept, uint32_t keptCount) noexcept {
        std::fill(std::begin(slots), std::end(slots), Slot{});
        count = 0u;
        for (uint32_t i = 0u; i < keptCount; ++i) {
            const KeyPtr key = kept[i].*KeyMember;
            const uint32_t start = hashIdx(key);
            for (uint32_t p = 0u; p < MaxProbe; ++p) {
                Slot& dst = slots[(start + p) & kMask];
                if (dst.*KeyMember == nullptr) {
                    dst = kept[i];
                    ++count;
                    break;
                }
            }
        }
    }

    [[gnu::noinline]] void prune(uint32_t frame) noexcept {
        if (frame < lastFrameSeen) {
            reset();
            lastFrameSeen = frame;
            return;
        }
        static Slot kept[Cap];
        uint32_t keptCount = 0u;
        for (size_t i = 0u; i < Cap; ++i) {
            if (slots[i].*KeyMember != nullptr && (frame - slots[i].seenFrame) <= 120u) {
                kept[keptCount++] = slots[i];
            }
        }
        if (keptCount >= kMaxLoad) {
            keptCount = 0u;
            for (size_t i = 0u; i < Cap; ++i) {
                if (slots[i].*KeyMember != nullptr && (frame - slots[i].seenFrame) <= 8u) {
                    kept[keptCount++] = slots[i];
                }
            }
        }
        if (keptCount >= kMaxLoad) {
            reset();
            lastFrameSeen = frame;
            return;
        }
        reinsertKept(kept, keptCount);
        lastFrameSeen = frame;
    }

    inline LookupResult lookup(KeyPtr key, uint32_t frame) noexcept {
        if (!key) return LookupResult{nullptr, false};
        const uint32_t start = hashIdx(key);
        uint32_t victim = start;
        uint32_t oldestAge = 0u;
        bool hasEmpty = false;
        uint32_t emptyIdx = start;

        for (uint32_t p = 0u; p < MaxProbe; ++p) {
            const uint32_t idx = (start + p) & kMask;
            Slot& s = slots[idx];
            if (s.*KeyMember == key) {
                lastFrameSeen = frame;
                return LookupResult{&s, true};
            }
            if (s.*KeyMember == nullptr) {
                hasEmpty = true;
                emptyIdx = idx;
                break;
            }
            const uint32_t age = frame - s.seenFrame;
            if (p == 0u || age >= oldestAge) {
                oldestAge = age;
                victim = idx;
            }
        }

        if (hasEmpty) {
            if (count >= kMaxLoad) {
                prune(frame);
                const uint32_t rStart = hashIdx(key);
                uint32_t rVictim = rStart;
                uint32_t rOldest = 0u;
                for (uint32_t p = 0u; p < MaxProbe; ++p) {
                    const uint32_t idx = (rStart + p) & kMask;
                    Slot& s = slots[idx];
                    if (s.*KeyMember == nullptr) {
                        s = Slot{};
                        s.*KeyMember = key;
                        s.seenFrame = frame;
                        ++count;
                        lastFrameSeen = frame;
                        return LookupResult{&s, false};
                    }
                    const uint32_t age = frame - s.seenFrame;
                    if (p == 0u || age >= rOldest) {
                        rOldest = age;
                        rVictim = idx;
                    }
                }
                Slot& v = slots[rVictim];
                v = Slot{};
                v.*KeyMember = key;
                v.seenFrame = frame;
                lastFrameSeen = frame;
                return LookupResult{&v, false};
            }
            Slot& s = slots[emptyIdx];
            s = Slot{};
            s.*KeyMember = key;
            s.seenFrame = frame;
            ++count;
            lastFrameSeen = frame;
            return LookupResult{&s, false};
        }

        Slot& v = slots[victim];
        v = Slot{};
        v.*KeyMember = key;
        v.seenFrame = frame;
        lastFrameSeen = frame;
        return LookupResult{&v, false};
    }

    inline void reset() noexcept {
        std::fill(std::begin(slots), std::end(slots), Slot{});
        count = 0u;
        lastFrameSeen = 0u;
    }
};

// ---------------------------------------------------------------------------
// 6. Wave 3C: Distance & visibility-adaptive Soldier::updateAnimationSystems
// ---------------------------------------------------------------------------
// ObjectMgr::frameUpdates spends ~0.25 ms/f running Soldier::updateAnimationSystems
// at full framerate (140+ Hz) on all ~103 soldiers across the map, including ~80
// off-screen / distant remote soldiers whose .baf animations are authored at 24 FPS.
// Gameplay cooldown timers in Soldier::handleFrameUpdate (0x005A65BB+) remain untouched.

using FnSoldierUpdAnim = void (__attribute__((thiscall)) *)(void*, float);
FnSoldierUpdAnim g_origSoldierUpdAnim = nullptr;
void** g_exePlayerMgrPtr = nullptr;

struct SoldierFrameAnimSlot {
    void* soldier = nullptr;
    uint32_t lastFrame = 0;
    uint32_t seenFrame = 0;
    float accumDt = 0.0f;
};
OpenAddrCache<SoldierFrameAnimSlot, void*, &SoldierFrameAnimSlot::soldier, 512u, 16u> g_soldierFrameAnimCache;

uint32_t g_soldFrameAnimCachedVisFrame = 0xFFFFFFFFu;
void* g_soldFrameAnimLocalSoldier = nullptr;
float g_soldFrameAnimCamX = 0.0f;
float g_soldFrameAnimCamY = 0.0f;
float g_soldFrameAnimCamZ = 0.0f;

uint64_t g_statSoldAnimRun = 0;
uint64_t g_statSoldAnimSkip = 0;
uint64_t g_statSoldAnimRagSkip = 0;

// ---------------------------------------------------------------------------
// 7. Wave 4A: Zero-alloc RagDollTemplate::updateInstances + distance throttle
// ---------------------------------------------------------------------------
// Retail 0x007EB560 allocates a std::map<float, RagDoll*> on the heap every
// frame, runs 2x sqrtf per ragdoll, and updates all ~30 client cosmetic corpses
// (including off-screen/distant sleeping & settling bodies) at full rate.

struct VC71RagNode {
    VC71RagNode* left;    // +0x00
    VC71RagNode* parent;  // +0x04
    VC71RagNode* right;   // +0x08
    uint8_t* rag;         // +0x0C
    uint8_t val;          // +0x10
    uint8_t pad11[3];     // +0x11
    uint8_t color;        // +0x14
    uint8_t isNil;        // +0x15
    uint8_t pad16[2];     // +0x16
};
static_assert(offsetof(VC71RagNode, rag) == 0x0C, "VC71RagNode::rag offset");
static_assert(offsetof(VC71RagNode, isNil) == 0x15, "VC71RagNode::isNil offset");

struct RagSortEntry {
    float key;
    float distSq;
    float dotRaw;
    uint8_t* rag;
};

struct RagThrottleSlot {
    uint8_t* rag = nullptr;
    uint32_t lastFrame = 0;
    uint32_t seenFrame = 0;
    float accumDt = 0.0f;
};
OpenAddrCache<RagThrottleSlot, uint8_t*, &RagThrottleSlot::rag, 512u, 16u> g_ragThrottleCache;

using FnRagDollUpdate    = const Vec3& (__attribute__((thiscall)) *)(void*, float);
using FnRagDollApplySkel = void (__attribute__((thiscall)) *)(void*);

FnRagDollUpdate    g_fnRagDollUpdate = nullptr;
FnRagDollApplySkel g_fnRagDollApplySkel = nullptr;
float**            g_ragClientMaxMsPtr = nullptr;
float**            g_ragDtPtr = nullptr;
std::vector<RagSortEntry> g_ragSortBuf;
uint32_t g_ragFrameCounter = 1024u;
bool g_ragUseTsc = false;
double g_ragTscPerMs = 0.0;

uint64_t g_statRagCalls = 0;
uint64_t g_statRagRunAwake = 0;
uint64_t g_statRagRunSleep = 0;
uint64_t g_statRagSkipAwake = 0;
uint64_t g_statRagSkipSleep = 0;

} // namespace

void initAnimLodOpt(uint8_t* exeBase) {
    g_origSoldierUpdAnim = reinterpret_cast<FnSoldierUpdAnim>(exeBase + proffsets::exe::kFn_Soldier_UpdAnimSystems);
    g_exePlayerMgrPtr    = reinterpret_cast<void**>(exeBase + proffsets::exe::kGlobal_PlayerManager);

    g_fnRagDollUpdate    = reinterpret_cast<FnRagDollUpdate>(exeBase + proffsets::exe::kFn_RagDoll_Update);
    g_fnRagDollApplySkel = reinterpret_cast<FnRagDollApplySkel>(exeBase + proffsets::exe::kFn_RagDoll_ApplyOnSkeleton);
    g_ragClientMaxMsPtr  = reinterpret_cast<float**>(exeBase + proffsets::exe::kGlobal_RagDollClientMaxMs);
    g_ragDtPtr           = reinterpret_cast<float**>(exeBase + proffsets::exe::kGlobal_RagDollDt);
    g_ragSortBuf.reserve(64);
    const uint64_t tscPerUs = calibrateTscPerUs();
    if (tscPerUs > 1u) {
        g_ragUseTsc = true;
        g_ragTscPerMs = static_cast<double>(tscPerUs) * 1000.0;
    } else {
        g_ragUseTsc = false;
        g_ragTscPerMs = 0.0;
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSoldierUpdateAnimSystems(void* soldier, float dt) {
    const auto* sb = static_cast<const uint8_t*>(soldier);
    // Dead ragdoll: retail updateAnimationSystems starts with `if (m_ragDoll) return;`.
    if (*reinterpret_cast<void* const*>(sb + 0x254) != nullptr) {
        ++g_statSoldAnimRagSkip;
        return;
    }

    // Never throttle 1P mode (characterMode != 1).
    if (*reinterpret_cast<const uint32_t*>(sb + 0x2B8) != 1u) {
        ++g_statSoldAnimRun;
        g_origSoldierUpdAnim(soldier, dt);
        return;
    }

    float camX = 0.0f, camY = 0.0f, camZ = 0.0f;
    uint32_t visFrame = 0u;
    objectDrawerGetLastCamera(camX, camY, camZ, visFrame);
    if (visFrame == 0u) {
        ++g_statSoldAnimRun;
        g_origSoldierUpdAnim(soldier, dt);
        return;
    }

    if (visFrame != g_soldFrameAnimCachedVisFrame) {
        g_soldFrameAnimCachedVisFrame = visFrame;
        g_soldFrameAnimCamX = camX;
        g_soldFrameAnimCamY = camY;
        g_soldFrameAnimCamZ = camZ;
        void* localObj = nullptr;
        void* pm = g_exePlayerMgrPtr ? *g_exePlayerMgrPtr : nullptr;
        if (pm) {
            using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
            void* lp = reinterpret_cast<FnGetPtr>(vtblOf(pm)[0x30 / 4])(pm);
            if (lp) {
                localObj = reinterpret_cast<FnGetPtr>(vtblOf(lp)[0x44 / 4])(lp);
            }
        }
        g_soldFrameAnimLocalSoldier = localObj;
    }

    // Never throttle the local player's own soldier.
    if (soldier == g_soldFrameAnimLocalSoldier) {
        ++g_statSoldAnimRun;
        g_origSoldierUpdAnim(soldier, dt);
        return;
    }

    // Read world position without triggering dirty-flag work if clean.
    const uint32_t flags = *reinterpret_cast<const uint32_t*>(sb + 0x04);
    float sx, sy, sz;
    if ((flags & 0x00080000u) == 0u) {
        sx = *reinterpret_cast<const float*>(sb + 0xB8);
        sy = *reinterpret_cast<const float*>(sb + 0xBC);
        sz = *reinterpret_cast<const float*>(sb + 0xC0);
    } else {
        using FnGetPos = const Vec3& (__attribute__((thiscall)) *)(void*);
        const Vec3& p = reinterpret_cast<FnGetPos>(vtblOf(soldier)[0x68 / 4])(soldier);
        sx = p.x; sy = p.y; sz = p.z;
    }

    const float dx = sx - g_soldFrameAnimCamX;
    const float dy = sy - g_soldFrameAnimCamY;
    const float dz = sz - g_soldFrameAnimCamZ;
    const float distSq = dx * dx + dy * dy + dz * dz;

    const bool vis = objectDrawerWasSoldierVisibleRecently(soldier);
    const bool hasActiveIk =
        (*reinterpret_cast<void* const*>(sb + proffsets::exe::kSoldier_IkObjectOff) != nullptr) &&
        (*reinterpret_cast<void* const*>(sb + proffsets::exe::kSoldier_IkTmplCompOff) != nullptr);
    uint32_t stride;
    if (vis) {
        if (hasActiveIk) {
            stride = (distSq < (150.0f * 150.0f)) ? 1u : 2u;
        } else if (distSq < (45.0f * 45.0f)) {
            stride = 1u;
        } else if (distSq < (90.0f * 90.0f)) {
            stride = 2u;
        } else if (distSq < (150.0f * 150.0f)) {
            stride = 3u;
        } else {
            stride = 4u;
        }
    } else {
        stride = (distSq < (25.0f * 25.0f)) ? 2u : 6u;
    }

    if (stride <= 1u) {
        float effDt = dt;
        if (SoldierFrameAnimSlot* slot = g_soldierFrameAnimCache.find(soldier)) {
            if (slot->accumDt > 0.0f) {
                effDt += slot->accumDt;
                slot->accumDt = 0.0f;
            }
            slot->lastFrame = visFrame;
            slot->seenFrame = visFrame;
        }
        if (effDt < 0.0f) effDt = 0.0f;
        if (effDt > 0.5f) effDt = 0.5f;
        ++g_statSoldAnimRun;
        g_origSoldierUpdAnim(soldier, effDt);
        return;
    }

    auto res = g_soldierFrameAnimCache.lookup(soldier, visFrame);
    SoldierFrameAnimSlot& slot = *res.slot;
    slot.seenFrame = visFrame;
    const uint32_t phase = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(soldier) >> 6) % stride);
    if (!res.hit || visFrame < slot.lastFrame) {
        // Stagger cache misses across [0..stride-1] instead of unconditionally forcing
        // updateAnimationSystems (eliminates Belady thrashing spikes during L4 fast-forward ticks).
        const uint32_t rem = (visFrame % stride + stride - phase) % stride;
        slot.lastFrame = (visFrame > rem) ? (visFrame - rem) : visFrame;
        if (rem != 0u && visFrame > rem) {
            slot.accumDt = dt;
            ++g_statSoldAnimSkip;
            return;
        }
        slot.accumDt = 0.0f;
        ++g_statSoldAnimRun;
        g_origSoldierUpdAnim(soldier, dt);
        return;
    }

    const uint32_t age = visFrame - slot.lastFrame;
    if (age >= stride || (age >= stride - 1u && (visFrame % stride) == phase)) {
        float effDt = slot.accumDt + dt;
        if (effDt < 0.0f) effDt = 0.0f;
        if (effDt > 0.5f) effDt = 0.5f;
        slot.lastFrame = visFrame;
        slot.accumDt = 0.0f;
        ++g_statSoldAnimRun;
        g_origSoldierUpdAnim(soldier, effDt);
    } else {
        slot.accumDt += dt;
        ++g_statSoldAnimSkip;
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookRagDollUpdateInstances(
    void* self, uint32_t sortFromViewerRaw, const Vec3* viewerPos, const Vec3* viewerDir, float dt) {
    if (!self || !g_fnRagDollUpdate) return;
    ++g_statRagCalls;
    const uint32_t frame = ++g_ragFrameCounter;
    const bool sortFromViewer = (sortFromViewerRaw & 0xFFu) != 0;

    auto* tmplBytes = static_cast<uint8_t*>(self);
    VC71RagNode* head = *reinterpret_cast<VC71RagNode**>(tmplBytes + 0xCC);
    if (!head) return;
    VC71RagNode* cur = head->left;
    if (!cur || cur == head) return;

    g_ragSortBuf.clear();

    const float vx = viewerPos ? viewerPos->x : 0.0f;
    const float vy = viewerPos ? viewerPos->y : 0.0f;
    const float vz = viewerPos ? viewerPos->z : 0.0f;
    const float dxDir = viewerDir ? viewerDir->x : 0.0f;
    const float dyDir = viewerDir ? viewerDir->y : 0.0f;
    const float dzDir = viewerDir ? viewerDir->z : 1.0f;

    uint32_t guard = 0;
    while (cur && cur != head && !cur->isNil && guard < 4096u) {
        ++guard;
        uint8_t* rag = cur->rag;
        if (rag) {
            if (rag[0x60] != 0) {
                *reinterpret_cast<int32_t*>(rag + 0x58) = 0; // m_updateMode = 0
            } else if (sortFromViewer) {
                const float rx = *reinterpret_cast<const float*>(rag + 0x20) - vx;
                const float ry = *reinterpret_cast<const float*>(rag + 0x24) - vy;
                const float rz = *reinterpret_cast<const float*>(rag + 0x28) - vz;
                float distSq = rx * rx + ry * ry + rz * rz;
                float dotRaw = rx * dxDir + ry * dyDir + rz * dzDir;
                if (!std::isfinite(distSq)) distSq = 1e30f;
                if (!std::isfinite(dotRaw)) dotRaw = 1.0f;
                float key = (dotRaw < 0.0f) ? (9.0f * distSq) : distSq;
                if (!std::isfinite(key)) key = 1e30f;
                g_ragSortBuf.push_back(RagSortEntry{key, distSq, dotRaw, rag});
            } else {
                g_ragSortBuf.push_back(RagSortEntry{static_cast<float>(guard), 0.0f, 1.0f, rag});
            }
        }
        // Standard VC7.1 RB-tree in-order successor
        cur = vc71NextNode<VC71RagNode, &VC71RagNode::isNil>(cur);
    }

    if (g_ragSortBuf.empty()) return;

    if (sortFromViewer && g_ragSortBuf.size() > 1) {
        std::sort(g_ragSortBuf.begin(), g_ragSortBuf.end(),
                  [](const RagSortEntry& a, const RagSortEntry& b) { return a.key < b.key; });
    }

    const float rawMaxMs = (g_ragClientMaxMsPtr && *g_ragClientMaxMsPtr) ? **g_ragClientMaxMsPtr : 0.35f;
    const float maxClientMs = std::clamp(rawMaxMs, 0.15f, 0.35f);
    const uint64_t nowStartTs = sortFromViewer ? (g_ragUseTsc ? rdtscNow() : static_cast<uint64_t>(qpcNow())) : 0u;
    const uint64_t deadline = sortFromViewer
        ? (g_ragUseTsc
            ? (nowStartTs + static_cast<uint64_t>(static_cast<double>(maxClientMs) * g_ragTscPerMs))
            : (nowStartTs + static_cast<uint64_t>(static_cast<double>(maxClientMs) * g_qpcFreqMs)))
        : 0u;
    int awakeSeen = 0;
    int sleepRunThisFrame = 0;

    for (const RagSortEntry& e : g_ragSortBuf) {
        uint8_t* rag = e.rag;
        *reinterpret_cast<int32_t*>(rag + 0x58) = 0; // m_updateMode = 0

        if (!sortFromViewer) {
            g_fnRagDollUpdate(rag, dt);
            if (g_fnRagDollApplySkel) g_fnRagDollApplySkel(rag);
            continue;
        }

        const bool awake = (rag[0x1D] != 0);
        uint32_t stride = awake ? 1u : 6u;
        const bool behind = (e.dotRaw < 0.0f) && (e.dotRaw * e.dotRaw > 0.04f * e.distSq);
        bool useFastMode2 = false;
        if (e.distSq >= 200.0f * 200.0f) {
            stride = awake ? 5u : 30u;
            useFastMode2 = true;
        } else if (e.distSq >= 110.0f * 110.0f || (behind && e.distSq >= 20.0f * 20.0f)) {
            stride = awake ? 3u : 20u;
            useFastMode2 = true;
        } else if (e.distSq >= 45.0f * 45.0f) {
            stride = awake ? 2u : 10u;
            useFastMode2 = true;
        }

        float effDt = dt;
        auto rRes = g_ragThrottleCache.lookup(rag, frame);
        RagThrottleSlot& slot = *rRes.slot;
        const bool wasSameRag = rRes.hit;
        const uint32_t prevLastFrame = wasSameRag ? slot.lastFrame : 0u;
        const uint32_t prevAge = (wasSameRag && frame >= prevLastFrame) ? (frame - prevLastFrame) : stride;
        slot.seenFrame = frame;
        if (stride <= 1u) {
            if (wasSameRag && slot.accumDt > 0.0f) {
                effDt += slot.accumDt;
                slot.accumDt = 0.0f;
            }
            slot.lastFrame = frame;
        } else {
            const uint32_t phase = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(rag) >> 6) % stride);
            if (!wasSameRag || frame < slot.lastFrame) {
                slot.accumDt = 0.0f;
                const uint32_t rem = (frame % stride + stride - phase) % stride;
                if (rem != 0u) {
                    // Seed corpses staggered across [0..stride-1] on first sight
                    // so existing herds never phase-lock. Safe: frame >= 1025 > stride (<= 30).
                    slot.lastFrame = frame - rem;
                    slot.accumDt = dt;
                    if (awake) ++g_statRagSkipAwake;
                    else ++g_statRagSkipSleep;
                    continue;
                }
                slot.lastFrame = frame;
            } else {
                const uint32_t age = frame - slot.lastFrame;
                if (age >= stride) {
                    effDt = slot.accumDt + dt;
                    slot.lastFrame = frame;
                    slot.accumDt = 0.0f;
                } else {
                    slot.accumDt += dt;
                    if (awake) ++g_statRagSkipAwake;
                    else ++g_statRagSkipSleep;
                    continue;
                }
            }
        }

        if (!awake && sleepRunThisFrame >= 2 && wasSameRag && prevAge < stride * 4u) {
            slot.accumDt = effDt;
            slot.lastFrame = prevLastFrame;
            ++g_statRagSkipSleep;
            continue;
        }
        int32_t mode = useFastMode2 ? 2 : ((awakeSeen > 2) ? 1 : 0);
        const uint64_t nowTs = g_ragUseTsc ? rdtscNow() : static_cast<uint64_t>(qpcNow());
        if (static_cast<int64_t>(nowTs - deadline) > 0) {
            if (wasSameRag) {
                if (!awake && prevAge < stride * 4u) {
                    slot.accumDt = effDt;
                    slot.lastFrame = prevLastFrame;
                    ++g_statRagSkipSleep;
                    continue;
                }
                if (awakeSeen >= 2 && e.distSq >= 25.0f * 25.0f &&
                    prevAge < std::max<uint32_t>(stride, 2u) * 2u) {
                    slot.accumDt = effDt;
                    slot.lastFrame = prevLastFrame;
                    ++g_statRagSkipAwake;
                    continue;
                }
            }
            mode = 2; // Force fast collision LOD (skips capsule-vs-mesh) past deadline
        }

        if (awake) {
            if (effDt > 0.05f) effDt = 0.05f;
            // Cap m_stepAccumulator (+0x4C) for ALL awake ragdolls (including stride==1) so a frame
            // hitch or leftover accumulator executes at most 1 physics substep per frame while
            // still draining m_sleepTimer at 100% real time.
            const float ragDt = (g_ragDtPtr && *g_ragDtPtr && **g_ragDtPtr > 0.001f) ? **g_ragDtPtr : 0.01667f;
            const float baseStep = (mode == 0) ? ragDt : (ragDt * 1.5f);
            float& acc = *reinterpret_cast<float*>(rag + 0x4C);
            if (acc + effDt >= 1.95f * baseStep) {
                const float target = baseStep * 1.05f - effDt;
                acc = (target > 0.0f) ? target : 0.0f;
            }
            ++g_statRagRunAwake;
            ++awakeSeen;
        } else {
            if (effDt > 0.5f) effDt = 0.5f;
            ++g_statRagRunSleep;
            ++sleepRunThisFrame;
        }

        *reinterpret_cast<int32_t*>(rag + 0x58) = mode;
        g_fnRagDollUpdate(rag, effDt);
    }
}

void resetAnimLodCaches() {
    g_soldierFrameAnimCache.reset();
    g_ragThrottleCache.reset();
    g_ragFrameCounter = 1024u;
    g_soldFrameAnimCachedVisFrame = 0xFFFFFFFFu;
    g_soldFrameAnimLocalSoldier = nullptr;
}

AnimLodStats getAnimLodStats() {
    AnimLodStats s;
    s.soldRun      = g_statSoldAnimRun;
    s.soldSkip     = g_statSoldAnimSkip;
    s.soldRagSkip  = g_statSoldAnimRagSkip;
    s.ragCalls     = g_statRagCalls;
    s.ragRunAwake  = g_statRagRunAwake;
    s.ragRunSleep  = g_statRagRunSleep;
    s.ragSkipAwake = g_statRagSkipAwake;
    s.ragSkipSleep = g_statRagSkipSleep;
    return s;
}

} // namespace propti::frame
