#include "od_internal.h"
#include "frame_opt.h"
#include "light_mgr_opt.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace propti::od {

uint8_t* g_visualTickPtr = nullptr;
void* g_vtableSoldier = nullptr;
void* g_vtableStaticMesh = nullptr;
void* g_vtableBundledMesh = nullptr;
void* g_vtableSkinnedMesh = nullptr;
void* g_vtableBinTreeCuller = nullptr;
void* g_vtableQuadTreeCuller = nullptr;
void* g_vtableFlagPredicator = nullptr;
void* g_vtableExeFlagPredicator = nullptr;
void* g_fnObjGetAbsPos = nullptr;
void* g_fnObjGetVisRad = nullptr;
void* g_fnObjGetChild = nullptr;
void* g_fnObjUpdateGeom = nullptr;
void* g_fnObjGetDecal = nullptr;
void* g_fnObjGetDecalNull = nullptr;
void* g_fnTmplGetCullScale = nullptr;
uint32_t g_cidPcoTemplate = 0;
uint32_t g_cidSoldierTemplate = 0;
FnMeshBoundsFinalize g_meshBoundsFinalize = nullptr;
FnGetFromGrid g_origGetFromGrid = nullptr;
FnGetFromGrid g_origGetNoCollFromGrid = nullptr;
FnPtrVecResize g_ptrVecResize = nullptr;
void** g_exeRendererPtr = nullptr;
uint32_t* g_rendWhollyVisCount = nullptr;
uint32_t* g_rendCulledObjCount = nullptr;

ThreadPool* g_pool = nullptr;
bool g_mtCullPrep = false;
bool g_logEnabled = false;

void** g_visDistCandFirst = nullptr;
size_t g_visDistCandSize = 0;
bool g_visDistCandValid = false;

namespace {

// Verified retail RVAs (PRBF2.exe v1.9.0.1 & RendDX9.dll):
constexpr uintptr_t kRva_Exe_ObjUpdateGeometry = 0x31D600; // 0x0071D600 Object::updateGeometry (slot +0xB4)
constexpr uintptr_t kRva_Exe_ObjGetDecalObject = 0x104C60; // 0x00504C60 SimpleObject::getDecalObject (slot +0xD8 -> [this+0x148])
constexpr uintptr_t kRva_Exe_ObjGetDecalNull   = 0x40D430; // 0x0080D430 IObject::getDecalObject (slot +0xD8 -> 0)
constexpr uintptr_t kRva_Rend_ObjectManager     = 0x244AD8; // 0x10244AD8 g_objectManager in RendDX9.dll
constexpr uintptr_t kRva_Rend_VtableDecalObject = 0x221860; // 0x10221860 DecalObject vtable in RendDX9.dll
constexpr uintptr_t kRva_Rend_DecalSetVisible   = 0x1ACB60; // 0x101ACB60 DecalObject::setVisible (slot +0x0C)
constexpr uintptr_t kOff_Soldier_Kit            = 0x1F0;    // Soldier::m_kit (verified PRBF2.exe 0x0061F542)
constexpr uintptr_t kOff_Soldier_VehWeak2       = 0x20C;    // Soldier::m_refBlock1D8 (verified PRBF2.exe 0x0061F758)
constexpr uintptr_t kOff_Object_Id              = 0x10;     // Object::m_objectId (OpenBF2 LayoutAccess::objectId)
constexpr uintptr_t kRva_Rend_EnsurePartIdentity = 0x079980; // RendDX9 zero-arg local-static Mat4 init (0x10247B60)

using FnODFloat = void (__attribute__((thiscall)) *)(ObjectDrawerRaw*, float);
using FnObjVoid = void (__attribute__((thiscall)) *)(void*);

FnODFloat g_origUpdateVisible = nullptr;
FnODFloat g_origDraw = nullptr;
void** g_rendObjMgrPtr = nullptr;
void* g_vtableDecalObject = nullptr;

struct FlagPredicatorRaw {
    void* vptr;
    uint32_t mask;
};

std::vector<KeyPtrEntry<void>> g_sortScratch;
std::vector<KeyPtrEntry<void>> g_sortTmp;
std::vector<void*> g_visDistCandidates;

struct ParSoldierItem {
    void* obj;
    float dt;
    float dist;
};
std::vector<ParSoldierItem> g_parSoldiers;

// Serializes ObjectManager::addObjectToUpdateInGrid (0x00727D80, slot +0xA0) ONLY while
// visDistSoldierWorkerSlice is active on worker threads (zero overhead on main thread).
constexpr uintptr_t kRva_Exe_ObjMgr_AddToGridUpdate = 0x327D80; // 0x00727D80
using FnObjMgrAddToGrid = void (__attribute__((thiscall)) *)(void* mgr, void* obj);
FnObjMgrAddToGrid g_origAddToGridUpdate = nullptr;
bool g_addToGridHooked = false;
std::atomic<bool> g_inParVisDist{false};
SRWLOCK g_addToGridLock = SRWLOCK_INIT;

PR_HOOK_ALIGN void __attribute__((thiscall)) hookObjMgrAddToGridUpdate(void* mgr, void* obj) {
    if (__builtin_expect(g_inParVisDist.load(std::memory_order_acquire), 0)) {
        if (!obj || static_cast<const uint8_t*>(obj)[0x79] != 0u) return;
        AcquireSRWLockExclusive(&g_addToGridLock);
        g_origAddToGridUpdate(mgr, obj);
        ReleaseSRWLockExclusive(&g_addToGridLock);
        return;
    }
    g_origAddToGridUpdate(mgr, obj);
}

void visDistSoldierWorkerSlice(uint32_t begin, uint32_t end, uint32_t /*workerIdx*/, void* rawCtx) {
    const auto* items = static_cast<const ParSoldierItem*>(rawCtx);
    for (uint32_t i = begin; i < end; ++i) {
        const ParSoldierItem& it = items[i];
        objectHandleVisualUpdate(it.obj, it.dt, it.dist);
    }
}

struct SoldierAnimCacheSlot {
    void* ptr = nullptr;
    uint32_t objId = 0u;
    uint32_t lastFrame = 0;
    uint32_t seenFrame = 0;
    float accumDt = 0.0f;
};
constexpr uint32_t kSoldierAnimCacheSets = 256u;
constexpr uint32_t kSoldierAnimCacheWays = 4u;
SoldierAnimCacheSlot g_soldierAnimCache[kSoldierAnimCacheSets * kSoldierAnimCacheWays];

inline SoldierAnimCacheSlot& lookupSoldierAnimSlot(void* obj, uint32_t frame) {
    const uint32_t setIdx = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(obj) * 2654435761u) >> 24) & (kSoldierAnimCacheSets - 1u);
    SoldierAnimCacheSlot* base = &g_soldierAnimCache[setIdx * kSoldierAnimCacheWays];
    uint32_t victim = 0u;
    uint32_t oldestAge = 0u;
    for (uint32_t w = 0u; w < kSoldierAnimCacheWays; ++w) {
        if (base[w].ptr == obj) return base[w];
        if (base[w].ptr == nullptr) {
            victim = w;
            oldestAge = 0xFFFFFFFFu;
        } else if (oldestAge != 0xFFFFFFFFu) {
            const uint32_t age = frame - base[w].seenFrame;
            if (age >= oldestAge) {
                oldestAge = age;
                victim = w;
            }
        }
    }
    return base[victim];
}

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

    inline const Slot* find(KeyPtr key) const noexcept {
        if (!key) return nullptr;
        const uint32_t start = hashIdx(key);
        for (uint32_t p = 0u; p < MaxProbe; ++p) {
            const Slot& s = slots[(start + p) & kMask];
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

struct RagDollVisCacheSlot {
    void* soldier = nullptr;
    void* ragDoll = nullptr;
    void* geom = nullptr;
    uint32_t charMode = 0;
    float posX = 0.0f;
    float posY = 0.0f;
    float posZ = 0.0f;
    uint32_t seenFrame = 0;
    uint32_t lastFrame = 0;
    float accumDt = 0.0f;
    uint8_t appliedAsleep = 0;
};
OpenAddrCache<RagDollVisCacheSlot, void*, &RagDollVisCacheSlot::soldier, 512u, 16u> g_ragDollVisCache;

uint32_t g_visFrameCounter = 0;
float g_lastCamX = 0.0f;
float g_lastCamY = 0.0f;
float g_lastCamZ = 0.0f;
uint32_t g_lastCamVisFrame = 0;

struct SoldierVisSeenSlot {
    void* soldier = nullptr;
    uint32_t seenFrame = 0;
};
OpenAddrCache<SoldierVisSeenSlot, void*, &SoldierVisSeenSlot::soldier, 512u, 16u> g_soldierVisSeen;

inline void markSoldierVisible(void* soldier, uint32_t frame) {
    auto res = g_soldierVisSeen.lookup(soldier, frame);
    res.slot->seenFrame = frame;
}

uint64_t g_statVisSoldiersRun = 0;
uint64_t g_statVisSoldiersSkipped = 0;
uint64_t g_statVisRagSkipped = 0;
uint64_t g_statVisSoldiersClose = 0;
uint64_t g_statVisSoldiersOther = 0;
uint64_t g_statVisSoldOthMode = 0;
uint64_t g_statVisSoldOthRag = 0;
uint64_t g_statVisSoldOthVeh = 0;
uint64_t g_statVisNonSoldiers = 0;
uint64_t g_statVisParDispatches = 0;
uint64_t g_statVisParSoldiers = 0;
uint64_t g_statVisParRejVeh2 = 0;
uint64_t g_statVisParRejIkExt = 0;
uint64_t g_statVisParRejBounds = 0;
uint64_t g_statVisParRejSmall = 0;
uint64_t g_statDecalInline = 0;

uint64_t g_statUpdateVisCalls = 0;
uint64_t g_statDrawCalls = 0;
uint64_t g_statSortCalls = 0;
uint64_t g_statSortObjects = 0;
uint64_t g_statSort16Calls = 0;
uint64_t g_statDrawObjFastSkips = 0;

int64_t g_ticksUpdateVis = 0;
int64_t g_ticksDraw = 0;
int64_t g_ticksSort = 0;
int64_t g_ticksVisDist = 0;

PR_HOOK_ALIGN void __attribute__((thiscall)) hookObjectDrawerSort(int count, void** first, void** last, uint32_t comp);
PR_HOOK_ALIGN void __attribute__((thiscall)) hookVisualDistanceUpdate(ObjectDrawerRaw* self, VC71Vector<void*>* set, float time);

// Verified 1:1 against retail RendDX9+0x0F8070 (objectDrawerDrawObject):
//   - ignores null, OFIsDisabled (bit 0), or !OFIsVisible (bit 1)
//   - calls getDecalObject (+0xD8) and decal->setVisible(1) (+0x0C) if non-null
//   - if m_geometry != nullptr: calls updateGeometry (+0xB4) (pure no-op for 0x0071D600 when (flags & 0x40000000) == 0)
//   - else if getGeometryPart (+0xC4) > 0: calls getAbsoluteTransformation (+0x80) then updateGeometry (+0xB4)
inline void fastDrawObject(void* obj) {
    if (!obj) return;
    const uint32_t flags = objectFlags(obj);
    if ((flags & 1u) != 0u || (flags & 2u) == 0u) return;

    void** const vt = vtblOf(obj);
    void* const fnDecal = vt[0xD8 / 4];
    void* decal = nullptr;
    if (fnDecal == g_fnObjGetDecalNull) {
        decal = nullptr;
    } else if (fnDecal == g_fnObjGetDecal) {
        decal = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(obj) + 0x148);
    } else {
        using FnGetDecal = void* (__attribute__((thiscall)) *)(void*);
        decal = reinterpret_cast<FnGetDecal>(fnDecal)(obj);
    }
    if (decal) {
        if (g_vtableDecalObject && *reinterpret_cast<void**>(decal) == g_vtableDecalObject) {
            auto* db = static_cast<uint8_t*>(decal);
            if (db[0x19] != 1u || db[0x1A] != 1u) {
                db[0x19] = 1u;
                db[0x1A] = 1u;
            }
            ++g_statDecalInline;
        } else {
            using FnDecalSetVis = void (__attribute__((thiscall)) *)(void*, int);
            reinterpret_cast<FnDecalSetVis>(vtblOf(decal)[0x0C / 4])(decal, 1);
        }
    }

    if (objectGeometry(obj) != nullptr) {
        void* const fnUpd = vt[0xB4 / 4];
        if (fnUpd == g_fnObjUpdateGeom) {
            if ((flags & 0x40000000u) != 0u) {
                reinterpret_cast<FnObjVoid>(fnUpd)(obj);
            }
        } else {
            reinterpret_cast<FnObjVoid>(fnUpd)(obj);
        }
    } else {
        using FnGetGeomPart = int (__attribute__((thiscall)) *)(void*);
        if (reinterpret_cast<FnGetGeomPart>(vt[0xC4 / 4])(obj) > 0) {
            (void)objectAbsoluteTransformation(obj);
            reinterpret_cast<FnObjVoid>(vt[0xB4 / 4])(obj);
        }
    }
}

inline void runDrawObjectLoop(VC71Vector<void*>& set, GridCullMeta& meta) {
    const size_t setSize = set.size();
    const bool useFastList = meta.valid &&
                             meta.outVec == &set &&
                             meta.outFirst == set.first &&
                             meta.outSize == setSize;
    meta.valid = false;
    if (useFastList) {
        const size_t needCount = meta.needsDrawObj.size();
        if (setSize > needCount) g_statDrawObjFastSkips += (setSize - needCount);
        void** cur = meta.needsDrawObj.data();
        void** end = cur + needCount;
        for (; cur != end; ++cur) {
            if (cur + 4 < end && cur[4]) {
                _mm_prefetch(static_cast<const char*>(cur[4]), _MM_HINT_T0);
            }
            fastDrawObject(*cur);
        }
        return;
    }
    void** cur = set.first;
    void** end = set.last;
    for (; cur != end; ++cur) {
        if (cur + 4 < end && cur[4]) {
            _mm_prefetch(static_cast<const char*>(cur[4]), _MM_HINT_T0);
        }
        fastDrawObject(*cur);
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookObjectDrawerUpdateVisible(ObjectDrawerRaw* self, float time) {
    if (__builtin_expect(!g_lightMgrAttached, 0)) tryAttachLightManagerHook();
    ++g_visFrameCounter;
    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    g_origUpdateVisible(self, time);
    if (g_logEnabled) g_ticksUpdateVis += (qpcNow() - t0);
    ++g_statUpdateVisCalls;
}

// Verified 1:1 against retail RendDX9+0x0F9400 (ObjectDrawer::draw).
PR_HOOK_ALIGN void __attribute__((thiscall)) hookObjectDrawerDraw(ObjectDrawerRaw* self, float time) {
    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    if (!self || !self->updateVisibleHasRun || !self->renderView ||
        !g_rendObjMgrPtr || !*g_rendObjMgrPtr || !g_vtableFlagPredicator ||
        !g_fnObjUpdateGeom || !g_fnObjGetDecal || !g_fnObjGetDecalNull) {
        g_origDraw(self, time);
        if (g_logEnabled) g_ticksDraw += (qpcNow() - t0);
        ++g_statDrawCalls;
        return;
    }

    // 1. Update decals & dirty geometries on m_visibleSet (collision objects).
    runDrawObjectLoop(self->visibleSet, g_gridMeta[0]);

    // 2. Clear m_drawSet (retains capacity, matching VC71Vector::resize(0)).
    self->drawSet.last = self->drawSet.first;

    // 3. Query non-collision objects into m_drawSet.
    FlagPredicatorRaw pred{g_vtableFlagPredicator, 2u};
    using FnGetFrustum = const void* (__attribute__((thiscall)) *)(void*);
    const void* frustum = reinterpret_cast<FnGetFrustum>(vtblOf(self->renderView)[0x74 / 4])(self->renderView);
    void* objMgr = *g_rendObjMgrPtr;
    reinterpret_cast<FnGetFromGrid>(vtblOf(objMgr)[0x4C / 4])(
        reinterpret_cast<ObjectManagerRaw*>(objMgr), frustum, &self->drawSet, &pred, 1u, 0.0f, time);

    // 4. Sort m_drawSet by geometry template.
    hookObjectDrawerSort(static_cast<int>(self->drawSet.size()), self->drawSet.first, self->drawSet.last, 0u);

    // 5. Occluder cull m_drawSet.
    const uint32_t beforeCull = static_cast<uint32_t>(self->drawSet.size());
    self->dword78 = beforeCull;
    if (self->byte60 != 0u) {
        hookCullObjects(self, &self->drawSet);
    }
    self->dword78 -= static_cast<uint32_t>(self->drawSet.size());

    // 6. Visual distance update on m_drawSet.
    hookVisualDistanceUpdate(self, &self->drawSet, time);

    // 7. Update decals & dirty geometries on m_drawSet.
    runDrawObjectLoop(self->drawSet, g_gridMeta[1]);

    self->byte0E = 1u;
    if (g_logEnabled) g_ticksDraw += (qpcNow() - t0);
    ++g_statDrawCalls;
}

// ---------------------------------------------------------------------------
// 1. Key-cached O(N) radix sort (2-pass 16-bit fast path + 4-pass 32-bit fallback)
// ---------------------------------------------------------------------------

[[nodiscard]] inline KeyPtrEntry<void>* radixSortKeyPtr16(KeyPtrEntry<void>* entries,
                                                          KeyPtrEntry<void>* tmp,
                                                          size_t n) {
    if (n <= 1u) return entries;
    if (n < 128u || !tmp) {
        std::sort(entries, entries + n, [](const KeyPtrEntry<void>& a, const KeyPtrEntry<void>& b) {
            return a.key < b.key;
        });
        return entries;
    }

    KeyPtrEntry<void>* src = entries;
    KeyPtrEntry<void>* dst = tmp;

    uint32_t hist[2][256] = {};
    for (size_t i = 0; i < n; ++i) {
        const uint32_t k = src[i].key;
        ++hist[0][k & 0xFFu];
        ++hist[1][(k >> 8) & 0xFFu];
    }

    for (int pass = 0; pass < 2; ++pass) {
        uint32_t* h = hist[pass];
        const uint32_t firstByte = (src[0].key >> (pass * 8)) & 0xFFu;
        if (h[firstByte] == n) continue;

        uint32_t sum = 0;
        for (int b = 0; b < 256; ++b) {
            const uint32_t c = h[b];
            h[b] = sum;
            sum += c;
        }
        const int shift = pass * 8;
        for (size_t i = 0; i < n; ++i) {
            const uint32_t b = (src[i].key >> shift) & 0xFFu;
            dst[h[b]++] = src[i];
        }
        std::swap(src, dst);
    }
    return src;
}

inline uint32_t fastGeomSortKey(void* geom) {
    void* const vt = *reinterpret_cast<void**>(geom);
    if (vt == g_vtableStaticMesh) {
        return *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(geom) + 0x280);
    }
    if (vt == g_vtableBundledMesh) {
        return *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(geom) + 0x258);
    }
    if (vt == g_vtableSkinnedMesh) {
        return *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(geom) + 0x58);
    }
    return geomSortKey(geom);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookObjectDrawerSort(int /*count*/, void** first, void** last, uint32_t /*comp*/) {
    g_visDistCandValid = false;
    if (!first || !last || last <= first) return;
    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    const size_t n = static_cast<size_t>(last - first);
    ++g_statSortCalls;
    g_statSortObjects += n;
    if (n <= 1) return;

    // Fast path: reuse cached 16-bit dense templateIds + visDistCandidates emitted by gridFused.
    GridCullMeta* matchedMeta = nullptr;
    for (uint32_t s = 0; s < 2u; ++s) {
        if (g_gridMeta[s].valid && !g_gridMeta[s].sortConsumed &&
            g_gridMeta[s].outFirst == first && g_gridMeta[s].outSize == n) {
            matchedMeta = &g_gridMeta[s];
            break;
        }
    }

    if (matchedMeta) {
        matchedMeta->sortConsumed = true;
        g_visDistCandidates.assign(matchedMeta->visDistCands.begin(), matchedMeta->visDistCands.end());
        g_visDistCandFirst = first;
        g_visDistCandSize = n;
        g_visDistCandValid = true;

        KeyPtrEntry<void>* entries = matchedMeta->sortEntries.data();
        bool all16Bit = true;
        bool isSorted = true;
        uint32_t prevKey = 0u;
        for (size_t i = 0; i < n; ++i) {
            uint32_t k = entries[i].key;
            if (k == 0u) {
                void* obj = entries[i].ptr;
                void* geom = obj ? objectGeometry(obj) : nullptr;
                if (!geom) {
                    k = 0xFFFFu;
                } else {
                    const uint32_t rawKey = fastGeomSortKey(geom);
                    const uint16_t tid = assignSortTemplateId(rawKey);
                    if (tid != 0u) {
                        k = tid;
                    } else {
                        all16Bit = false;
                        break;
                    }
                }
                entries[i].key = k;
            }
            if (k < prevKey) isSorted = false;
            prevKey = k;
        }

        if (all16Bit) {
            ++g_statSort16Calls;
            if (!isSorted) {
                KeyPtrEntry<void>* tmpPtr = nullptr;
                if (n >= 128u) {
                    g_sortTmp.resize(n);
                    tmpPtr = g_sortTmp.data();
                }
                const KeyPtrEntry<void>* sorted = radixSortKeyPtr16(entries, tmpPtr, n);
                for (size_t i = 0; i < n; ++i) {
                    first[i] = sorted[i].ptr;
                }
            }
            if (g_logEnabled) g_ticksSort += (qpcNow() - t0);
            return;
        }
    }

    g_visDistCandidates.clear();
    g_parSoldiers.clear();
    g_sortScratch.resize(n);
    KeyPtrEntry<void>* entries = g_sortScratch.data();
    bool isSorted = true;
    uint32_t prevKey = 0u;
    for (size_t i = 0; i < n; ++i) {
        if (i + 8 < n && first[i + 8]) {
            _mm_prefetch(static_cast<const char*>(first[i + 8]), _MM_HINT_T0);
        }
        if (i + 4 < n && first[i + 4]) {
            void* pGeom = objectGeometry(first[i + 4]);
            if (pGeom) {
                const auto* pBytes = static_cast<const char*>(pGeom);
                _mm_prefetch(pBytes, _MM_HINT_T0);
                // Unconditional prefetch avoids stalling on *pGeom before its cache line arrives.
                // _mm_prefetch is architecturally non-faulting on x86.
                _mm_prefetch(pBytes + 0x280, _MM_HINT_T0);
            }
        }
        void* obj = first[i];
        void* geom = nullptr;
        if (obj) {
            if ((objectFlags(obj) & 0x00001000u) != 0) {
                g_visDistCandidates.push_back(obj);
            }
            geom = objectGeometry(obj);
        }
        const uint32_t k = geom ? fastGeomSortKey(geom) : 0xFFFFFFFFu;
        if (k < prevKey) isSorted = false;
        prevKey = k;
        entries[i].key = k;
        entries[i].ptr = obj;
    }
    g_visDistCandFirst = first;
    g_visDistCandSize = n;
    g_visDistCandValid = true;

    if (!isSorted) {
        KeyPtrEntry<void>* tmpPtr = nullptr;
        if (n >= 128u) {
            g_sortTmp.resize(n);
            tmpPtr = g_sortTmp.data();
        }
        const KeyPtrEntry<void>* sorted = radixSortKeyPtr<void>(entries, tmpPtr, n, 128u);
        for (size_t i = 0; i < n; ++i) {
            first[i] = sorted[i].ptr;
        }
    }
    if (g_logEnabled) g_ticksSort += (qpcNow() - t0);
}

// ---------------------------------------------------------------------------
// 2. Visual distance update + Distance-adaptive 3P Soldier animation rate
// ---------------------------------------------------------------------------

inline bool hasActiveWeakTarget(const uint8_t* fieldPtr) {
    const void* ctrl = *reinterpret_cast<void* const*>(fieldPtr);
    if (!ctrl) return false;
    return *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(ctrl) + 0x04) != nullptr;
}

// Pre-finalizes shared SkinnedMeshTemplate lod0->bounds.dirty on the main thread
// before dispatching SkinnedMesh::gatherUsedBones (+0x58) to worker threads.
inline bool finalizeSkinnedMeshBounds(void* geom) {
    if (!geom || *reinterpret_cast<void**>(geom) != g_vtableSkinnedMesh) return true;
    if (!g_meshBoundsFinalize) return false;
    const auto* skm = static_cast<const uint8_t*>(geom);
    const auto* skTmpl = *reinterpret_cast<const uint8_t* const*>(skm + 0x58);
    if (!skTmpl) return true;
    const auto* geomsBase = *reinterpret_cast<const uint8_t* const*>(skTmpl + 0xE0);
    const auto* geomsLast = *reinterpret_cast<const uint8_t* const*>(skTmpl + 0xE4);
    if (!geomsBase || geomsLast <= geomsBase) return true;
    const size_t byteSpan = static_cast<size_t>(geomsLast - geomsBase);
    if ((byteSpan & 31u) != 0u) return false;
    const size_t geomCount = byteSpan / 32u;
    if (geomCount > 32u) return false;
    for (size_t gIdx = 0u; gIdx < geomCount; ++gIdx) {
        const uint8_t* gEntry = geomsBase + (gIdx << 5);
        uint8_t* lod0 = *reinterpret_cast<uint8_t* const*>(gEntry + 0x04);
        const uint8_t* lodsEnd = *reinterpret_cast<const uint8_t* const*>(gEntry + 0x08);
        if (lod0 && lodsEnd > lod0 && lod0[0x20] != 0u) {
            g_meshBoundsFinalize(reinterpret_cast<LocalBoundingBoxRaw*>(lod0));
            if (lod0[0x20] != 0u) return false;
        }
    }
    return true;
}

// Walks Object::m_parent (+0x28) to prove `target` belongs exclusively to `soldier`'s subtree.
inline bool isObjectOwnedBySoldier(const void* target, const void* soldier) noexcept {
    if (!target || !soldier) return false;
    const void* cur = target;
    for (uint32_t depth = 0u; depth < 8u && cur; ++depth) {
        if (cur == soldier) return true;
        cur = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(cur) + 0x28);
    }
    return false;
}

// Parallel-safe 3P live soldiers:
//   - rej == 1 (1P) kept on main thread
//   - rej == 2 (ragdoll) kept on main thread (RagDoll::applyOnSkeleton mutates global 0x00A261E4)
//   - rej == 3 (parent/vehicle) kept on main thread (passengers share vehicle animation system)
//   - sb+0x20C verified PRBF2.exe 0x0061F758 / 0x0061E664: fallback WeakPtr<IObject> vehicle ref
//   - sb+0x298/0x29C (weapon left/right-hand IK) verified PRBF2.exe 0x0061F2ED..0x0061F468 & 0x007F5360/0x007F32A0:
//     reads only ikObj->getAbsoluteTransformation() and read-only IkComponentTemplate getters, and writes only
//     this soldier's own Skeleton::ikHandles (+0x1C) / bone flags (+0x04) with zero global writes.
//     Safe whenever ikObj belongs exclusively to this soldier's own parent subtree.
inline bool isParallelSafeSoldier(void* obj, const uint8_t* sb, int rej) {
    if (rej != 0) return false;
    if (hasActiveWeakTarget(sb + kOff_Soldier_VehWeak2)) {
        ++g_statVisParRejVeh2;
        return false;
    }
    void* const ikObj = *reinterpret_cast<void* const*>(sb + proffsets::exe::kSoldier_IkObjectOff);
    void* const ikTmpl = *reinterpret_cast<void* const*>(sb + proffsets::exe::kSoldier_IkTmplCompOff);
    if (ikObj != nullptr && ikTmpl != nullptr && !isObjectOwnedBySoldier(ikObj, obj)) {
        ++g_statVisParRejIkExt;
        return false;
    }
    if (!finalizeSkinnedMeshBounds(objectGeometry(obj))) {
        ++g_statVisParRejBounds;
        return false;
    }
    void* const kit = *reinterpret_cast<void* const*>(sb + kOff_Soldier_Kit);
    if (kit && !finalizeSkinnedMeshBounds(objectGeometry(kit))) {
        ++g_statVisParRejBounds;
        return false;
    }
    return true;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookVisualDistanceUpdate(ObjectDrawerRaw* self, VC71Vector<void*>* set, float time) {
    const bool prevCandValid = g_visDistCandValid;
    g_visDistCandValid = false;
    if (!self || !set || !g_visualTickPtr) return;
    if (self->byte0C && *g_visualTickPtr != 1) return;
    const int64_t t0 = g_logEnabled ? qpcNow() : 0;

    if (!set->empty() && self->renderView) {
        const Mat4* viewMat = viewGetMatrixPtr(self->renderView);
        const float camX = viewMat->m[12];
        const float camY = viewMat->m[13];
        const float camZ = viewMat->m[14];
        const uint32_t frame = g_visFrameCounter;
        g_lastCamX = camX;
        g_lastCamY = camY;
        g_lastCamZ = camZ;
        g_lastCamVisFrame = frame;

        const bool useCandidates = prevCandValid &&
                                   set->first == g_visDistCandFirst &&
                                   set->size() == g_visDistCandSize;
        const bool canParallel = g_mtCullPrep && g_addToGridHooked && isSkelExecAnimsHooked() && g_pool && g_pool->active();
        g_parSoldiers.clear();

        auto dispatchOrRunSoldier = [&](void* obj, const uint8_t* sb, int rej, float effDt, float dist) {
            if (canParallel && isParallelSafeSoldier(obj, sb, rej)) {
                bool dup = false;
                for (const ParSoldierItem& existing : g_parSoldiers) {
                    if (existing.obj == obj) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    g_parSoldiers.push_back(ParSoldierItem{obj, effDt, dist});
                }
            } else {
                objectHandleVisualUpdate(obj, effDt, dist);
            }
        };

        auto processObj = [&](void* obj) {
            const Mat4& objMat = objectVisualAbsoluteTransformation(obj);
            const float dx = camX - objMat.m[12];
            const float dy = camY - objMat.m[13];
            const float dz = camZ - objMat.m[14];
            const float distSq = dx * dx + dy * dy + dz * dz;

            // Lazy sqrt: computed only when objectHandleVisualUpdate actually runs.
            bool hasDist = false;
            float dist = 0.0f;
            auto getDist = [&]() -> float {
                if (!hasDist) {
                    dist = std::sqrt(distSq);
                    hasDist = true;
                }
                return dist;
            };

            const bool isSoldier = (g_vtableSoldier && *reinterpret_cast<void**>(obj) == g_vtableSoldier);
            if (!isSoldier) {
                objectHandleVisualUpdate(obj, time, getDist());
                ++g_statVisNonSoldiers;
                return;
            }

            markSoldierVisible(obj, frame);

            const auto* sb = static_cast<const uint8_t*>(obj);
            const auto* ragDoll = *reinterpret_cast<const uint8_t* const*>(sb + 0x254);
            const uint32_t charMode = *reinterpret_cast<const uint32_t*>(sb + 0x2B8);
            int rej = 0;
            if (charMode != 1u) {
                rej = 1; // 1P/other mode
            } else if (ragDoll != nullptr) {
                rej = 2; // ragdoll
            } else if (*reinterpret_cast<void* const*>(sb + 0x28) != nullptr ||
                       hasActiveWeakTarget(sb + 0x208)) {
                rej = 3; // attached to parent / currently in vehicle
            }

            bool hasActiveIk = false;
            bool throttleSoldier = false;
            if (rej == 0) {
                throttleSoldier = (distSq >= (45.0f * 45.0f));
            } else if (rej == 3 && distSq >= (60.0f * 60.0f)) {
                hasActiveIk =
                    (*reinterpret_cast<void* const*>(sb + proffsets::exe::kSoldier_IkObjectOff) != nullptr) &&
                    (*reinterpret_cast<void* const*>(sb + proffsets::exe::kSoldier_IkTmplCompOff) != nullptr);
                throttleSoldier = !hasActiveIk || (distSq >= (150.0f * 150.0f));
            }

            if (throttleSoldier) {
                const uint32_t stride = (rej == 0)
                    ? ((distSq >= (150.0f * 150.0f)) ? 4u
                     : (distSq >= (90.0f * 90.0f))   ? 3u
                                                     : 2u)
                    : (hasActiveIk
                        ? 2u
                        : ((distSq >= (150.0f * 150.0f)) ? 4u
                         : (distSq >= (110.0f * 110.0f)) ? 3u
                                                         : 2u));
                const uint32_t objId = *reinterpret_cast<const uint32_t*>(sb + kOff_Object_Id);
                SoldierAnimCacheSlot& slot = lookupSoldierAnimSlot(obj, frame);
                const uint32_t prevSeen = slot.seenFrame;
                slot.seenFrame = frame;
                if (slot.ptr != obj || slot.objId != objId || frame < slot.lastFrame) {
                    slot.ptr = obj;
                    slot.objId = objId;
                    slot.lastFrame = frame;
                    slot.accumDt = 0.0f;
                    ++g_statVisSoldiersRun;
                    dispatchOrRunSoldier(obj, sb, rej, time, getDist());
                } else {
                    const uint32_t age = frame - slot.lastFrame;
                    const uint32_t phase = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(obj) >> 6) % stride);
                    if (age >= stride || (age >= stride - 1u && (frame % stride) == phase)) {
                        const float effDt = slot.accumDt + time;
                        slot.lastFrame = frame;
                        slot.accumDt = 0.0f;
                        ++g_statVisSoldiersRun;
                        dispatchOrRunSoldier(obj, sb, rej, effDt, getDist());
                    } else if (prevSeen != frame) {
                        slot.accumDt += time;
                        ++g_statVisSoldiersSkipped;
                    }
                }
                return;
            }

            if (ragDoll) {
                const uint8_t awake = ragDoll[0x1D];
                const float rx = *reinterpret_cast<const float*>(ragDoll + 0x20);
                const float ry = *reinterpret_cast<const float*>(ragDoll + 0x24);
                const float rz = *reinterpret_cast<const float*>(ragDoll + 0x28);
                void* const geom = objectGeometry(obj);
                auto rRes = g_ragDollVisCache.lookup(obj, frame);
                RagDollVisCacheSlot& rslot = *rRes.slot;
                const uint32_t prevSeen = rRes.hit ? rslot.seenFrame : 0xFFFFFFFFu;
                rslot.seenFrame = frame;
                if (awake == 0 &&
                    rslot.appliedAsleep != 0 &&
                    rslot.soldier == obj &&
                    rslot.ragDoll == ragDoll &&
                    rslot.geom == geom &&
                    rslot.charMode == charMode &&
                    rslot.posX == rx && rslot.posY == ry && rslot.posZ == rz) {
                    ++g_statVisRagSkipped;
                    return;
                }
                float effDt = time;
                if (awake != 0 && distSq >= (90.0f * 90.0f) &&
                    rslot.soldier == obj && rslot.ragDoll == ragDoll &&
                    rslot.geom == geom && rslot.charMode == charMode &&
                    frame >= rslot.lastFrame) {
                    const uint32_t stride = (distSq >= (150.0f * 150.0f)) ? 4u : 2u;
                    const uint32_t age = frame - rslot.lastFrame;
                    const uint32_t phase = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(obj) >> 6) % stride);
                    if (!(age >= stride || (age >= stride - 1u && (frame % stride) == phase))) {
                        if (prevSeen != frame) {
                            rslot.accumDt += time;
                            ++g_statVisRagSkipped;
                        }
                        return;
                    }
                    effDt = rslot.accumDt + time;
                }
                objectHandleVisualUpdate(obj, effDt, getDist());
                rslot.soldier = obj;
                rslot.ragDoll = const_cast<uint8_t*>(ragDoll);
                rslot.geom = geom;
                rslot.charMode = charMode;
                rslot.posX = rx;
                rslot.posY = ry;
                rslot.posZ = rz;
                rslot.lastFrame = frame;
                rslot.accumDt = 0.0f;
                rslot.appliedAsleep = (awake == 0) ? 1u : 0u;
                ++g_statVisSoldiersOther;
                ++g_statVisSoldOthRag;
                return;
            }

            dispatchOrRunSoldier(obj, sb, rej, time, getDist());
            if (rej == 0) {
                ++g_statVisSoldiersClose;
            } else {
                ++g_statVisSoldiersOther;
                if (rej == 1) ++g_statVisSoldOthMode;
                else ++g_statVisSoldOthVeh;
            }
        };

        if (useCandidates) {
            void** cur = g_visDistCandidates.data();
            void** end = cur + g_visDistCandidates.size();
            for (; cur != end; ++cur) {
                if (cur + 4 < end && cur[4]) {
                    _mm_prefetch(static_cast<const char*>(cur[4]), _MM_HINT_T0);
                }
                void* obj = *cur;
                if (!obj) continue;
                processObj(obj);
            }
        } else {
            void** cur = set->first;
            void** end = set->last;
            for (; cur != end; ++cur) {
                if (cur + 4 < end && cur[4]) {
                    _mm_prefetch(static_cast<const char*>(cur[4]), _MM_HINT_T0);
                }
                void* obj = *cur;
                if (!obj) continue;
                if ((objectFlags(obj) & 0x00001000u) == 0) continue;
                processObj(obj);
            }
        }

        const size_t parCount = g_parSoldiers.size();
        if (parCount >= 3u && canParallel) {
            ++g_statVisParDispatches;
            g_statVisParSoldiers += parCount;
            g_inParVisDist.store(true, std::memory_order_release);
            g_pool->parallelFor(static_cast<uint32_t>(parCount), 1u, &visDistSoldierWorkerSlice, g_parSoldiers.data());
            g_inParVisDist.store(false, std::memory_order_release);
        } else {
            if (parCount > 0u && canParallel) ++g_statVisParRejSmall;
            for (size_t i = 0u; i < parCount; ++i) {
                const ParSoldierItem& it = g_parSoldiers[i];
                objectHandleVisualUpdate(it.obj, it.dt, it.dist);
            }
        }
        g_parSoldiers.clear();
    }

    *g_visualTickPtr = self->byte0C ? 0u : 1u;
    if (g_logEnabled) g_ticksVisDist += (qpcNow() - t0);
}

bool installObjectDrawerHooksImpl(HMODULE exeMod, HMODULE rendMod, const Config& cfg, ThreadPool* pool, LogFn logFn) {
    if (!rendMod || !cfg.optCullPrep) return false;

    g_logEnabled = cfg.logEnabled;

    uint8_t* base = reinterpret_cast<uint8_t*>(rendMod);
    g_visualTickPtr = base + proffsets::renddx9::kGlobal_ObjectDrawerVisualTick;
    g_rendObjMgrPtr = reinterpret_cast<void**>(base + kRva_Rend_ObjectManager);
    void** const decalVtbl = reinterpret_cast<void**>(base + kRva_Rend_VtableDecalObject);
    if (isReadable(decalVtbl, 4u * sizeof(void*)) &&
        decalVtbl[0x0C / 4] == base + kRva_Rend_DecalSetVisible) {
        g_vtableDecalObject = decalVtbl;
    } else {
        g_vtableDecalObject = nullptr;
    }
    g_vtableSoldier = exeMod ? (reinterpret_cast<uint8_t*>(exeMod) + proffsets::exe::kVtable_Soldier) : nullptr;
    g_vtableStaticMesh = base + proffsets::renddx9::kVtable_StaticMesh;
    g_vtableBundledMesh = base + proffsets::renddx9::kVtable_BundledMesh;
    g_vtableSkinnedMesh = base + proffsets::renddx9::kVtable_SkinnedMesh;
    g_vtableFlagPredicator = base + proffsets::renddx9::kVtable_FlagPredicator;
    g_vtableExeFlagPredicator = exeMod ? (reinterpret_cast<uint8_t*>(exeMod) + proffsets::exe::kVtable_ExeFlagPredicator) : nullptr;
    g_vtableBinTreeCuller = exeMod ? (reinterpret_cast<uint8_t*>(exeMod) + proffsets::exe::kVtable_BinTreeCuller) : nullptr;
    g_vtableQuadTreeCuller = exeMod ? (reinterpret_cast<uint8_t*>(exeMod) + proffsets::exe::kVtable_QuadTreeCuller) : nullptr;
    if (exeMod) {
        uint8_t* exeBase = reinterpret_cast<uint8_t*>(exeMod);
        g_fnObjGetAbsPos = exeBase + proffsets::exe::kFn_Obj_GetAbsPos;
        g_fnObjGetVisRad = exeBase + proffsets::exe::kFn_Obj_GetVisRad;
        g_fnObjGetChild  = exeBase + proffsets::exe::kFn_Obj_GetChild;
        g_fnObjUpdateGeom = exeBase + kRva_Exe_ObjUpdateGeometry;
        g_fnObjGetDecal   = exeBase + kRva_Exe_ObjGetDecalObject;
        g_fnObjGetDecalNull = exeBase + kRva_Exe_ObjGetDecalNull;
        g_fnTmplGetCullScale = exeBase + proffsets::exe::kFn_ObjTmpl_GetCullScale;
        g_cidPcoTemplate = *reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_PcoTemplate);
        g_cidSoldierTemplate = *reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_SoldierTemplate);
    }
    g_meshBoundsFinalize = reinterpret_cast<FnMeshBoundsFinalize>(
        base + proffsets::renddx9::kFn_MeshBoundsFinalize);
    // Pre-warm unsynchronized VC7.1 local-static Mat4 initializer (RendDX9+0x079980 -> 0x10247B60)
    // on the main thread before any parallel 3P soldier worker invokes BundledMesh part transforms.
    static const uint8_t kEnsurePartIdPrologue[11] = {
        0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x40, 0xB8, 0x01, 0x00, 0x00, 0x00
    };
    uint8_t* ensurePartIdFn = base + kRva_Rend_EnsurePartIdentity;
    if (isReadable(ensurePartIdFn, sizeof(kEnsurePartIdPrologue)) &&
        std::memcmp(ensurePartIdFn, kEnsurePartIdPrologue, sizeof(kEnsurePartIdPrologue)) == 0) {
        using FnEnsurePartId = void* (__cdecl *)();
        (void)reinterpret_cast<FnEnsurePartId>(ensurePartIdFn)();
    }
    g_pool = pool;
    g_mtCullPrep = cfg.mtCullPrep;

    g_sortScratch.reserve(8192);
    g_sortTmp.reserve(8192);
    g_visDistCandidates.reserve(512);
    g_parSoldiers.reserve(64);
    reserveSpatialCacheArenas();
    reserveGridCullArenas();
    reserveOccluderArenas();

    int ok = 0;
    using namespace proffsets::renddx9;

    ok += patchRel32CallRva(base, kCallSite_OD_UpdateVis_Sort, kFn_ObjectDrawer_Sort,
                            reinterpret_cast<void*>(&hookObjectDrawerSort), nullptr, logFn, "updateVis.sort");
    ok += patchRel32CallRva(base, kCallSite_OD_Draw_Sort, kFn_ObjectDrawer_Sort,
                            reinterpret_cast<void*>(&hookObjectDrawerSort), nullptr, logFn, "draw.sort");

    ok += patchRel32CallRva(base, kCallSite_OD_UpdateVis_BuildOcc, kFn_ObjectDrawer_BuildOccluders,
                            reinterpret_cast<void*>(&hookBuildOccluders), nullptr, logFn, "updateVis.buildOcc");

    ok += patchRel32CallRva(base, kCallSite_OD_UpdateVis_Cull, kFn_ObjectDrawer_CullObjects,
                            reinterpret_cast<void*>(&hookCullObjects), nullptr, logFn, "updateVis.cull");
    ok += patchRel32CallRva(base, kCallSite_OD_Draw_Cull, kFn_ObjectDrawer_CullObjects,
                            reinterpret_cast<void*>(&hookCullObjects), nullptr, logFn, "draw.cull");

    ok += patchRel32CallRva(base, kCallSite_OD_UpdateVis_VisDist, kFn_ObjectDrawer_VisualDistUpd,
                            reinterpret_cast<void*>(&hookVisualDistanceUpdate), nullptr, logFn, "updateVis.visDist");
    ok += patchRel32CallRva(base, kCallSite_OD_Draw_VisDist, kFn_ObjectDrawer_VisualDistUpd,
                            reinterpret_cast<void*>(&hookVisualDistanceUpdate), nullptr, logFn, "draw.visDist");

    void** odVtbl = reinterpret_cast<void**>(base + kVtable_ObjectDrawer);
    ok += patchVtableSlotRva(odVtbl, kSlot_ObjectDrawer_IsGeomOccluded,
                             base, kFn_ObjectDrawer_IsGeomOccluded,
                             reinterpret_cast<void*>(&hookIsGeometryOccluded), nullptr, logFn, "OD::isGeomOcc");
    ok += patchVtableSlotRva(odVtbl, kSlot_ObjectDrawer_IsBndsOccluded,
                             base, kFn_ObjectDrawer_IsBndsOccluded,
                             reinterpret_cast<void*>(&hookIsBoundsOccluded), nullptr, logFn, "OD::isBndsOcc");

    void* origVis = nullptr;
    if (patchVtableSlotRva(odVtbl, kSlot_ObjectDrawer_UpdateVisible,
                           base, kFn_ObjectDrawer_UpdateVisible,
                           reinterpret_cast<void*>(&hookObjectDrawerUpdateVisible), &origVis,
                           logFn, "OD::updateVisible")) {
        g_origUpdateVisible = reinterpret_cast<FnODFloat>(origVis);
    }
    void* origDraw = nullptr;
    if (patchVtableSlotRva(odVtbl, kSlot_ObjectDrawer_Draw,
                           base, kFn_ObjectDrawer_Draw,
                           reinterpret_cast<void*>(&hookObjectDrawerDraw), &origDraw,
                           logFn, "OD::draw")) {
        g_origDraw = reinterpret_cast<FnODFloat>(origDraw);
    }

    int okGrid = 0;
    if (exeMod && g_mtCullPrep) {
        uint8_t* exeBase = reinterpret_cast<uint8_t*>(exeMod);
        using namespace proffsets::exe;
        g_ptrVecResize       = reinterpret_cast<FnPtrVecResize>(exeBase + kFn_PtrVec_Resize);
        g_exeRendererPtr     = reinterpret_cast<void**>(exeBase + kGlobal_ExeRenderer);
        g_rendWhollyVisCount = reinterpret_cast<uint32_t*>(exeBase + kGlobal_RendWhollyVisCount);
        g_rendCulledObjCount = reinterpret_cast<uint32_t*>(exeBase + kGlobal_RendCulledObjCount);

        okGrid = installGridCullHooks(exeBase, logFn);
        installSpatialCacheHooks(exeBase, logFn);

        void* origAddGrid = nullptr;
        if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_ObjectManager),
                               0xA0 / 4, exeBase, kRva_Exe_ObjMgr_AddToGridUpdate,
                               reinterpret_cast<const void*>(&hookObjMgrAddToGridUpdate),
                               &origAddGrid, logFn, "ObjMgr::addToGridUpdate")) {
            g_origAddToGridUpdate = reinterpret_cast<FnObjMgrAddToGrid>(origAddGrid);
            g_addToGridHooked = true;
        }
    }

    logFn("ObjectDrawer Phase 1A/2A hooks installed: %d/9 patches, gridHooks=%d/2 (mt_cull=%d soldierVtbl=%p)",
          ok, okGrid, g_mtCullPrep ? 1 : 0, g_vtableSoldier);
    return ok == 9;
}

void getLastCameraImpl(float& x, float& y, float& z, uint32_t& visFrame) {
    x = g_lastCamX;
    y = g_lastCamY;
    z = g_lastCamZ;
    visFrame = g_lastCamVisFrame;
}

bool wasSoldierVisibleRecentlyImpl(void* soldier) {
    if (!soldier || g_visFrameCounter == 0) return true;
    const SoldierVisSeenSlot* slot = g_soldierVisSeen.find(soldier);
    return slot != nullptr && (g_visFrameCounter - slot->seenFrame) <= 1u;
}

void resetObjectDrawerCachesImpl() {
    resetOdOccluders();
    markFlatBinCachesDirty();
    resetGridCullMeta();
    std::fill(std::begin(g_soldierAnimCache), std::end(g_soldierAnimCache), SoldierAnimCacheSlot{});
    g_ragDollVisCache.reset();
    g_soldierVisSeen.reset();
    g_visDistCandidates.clear();
    g_parSoldiers.clear();
    g_visDistCandValid = false;
    g_visDistCandFirst = nullptr;
    g_visDistCandSize = 0;
    g_lastCamX = 0.0f;
    g_lastCamY = 0.0f;
    g_lastCamZ = 0.0f;
    g_lastCamVisFrame = 0;
}

void logObjectDrawerStatsImpl(LogFn logFn) {
    if (!logFn || g_statCullCalls == 0) return;
    logFn("ObjectDrawer stats: sortCalls=%llu sort16=%llu sortObjs=%llu drawObjSkips=%llu decalInl=%llu buildCalls=%llu occluders=%llu "
          "cullCalls=%llu tested=%llu hidden=%llu mtDispatches=%llu visPar=%llu/%llu visParRej=[v2=%llu,ik=%llu,bd=%llu,sm=%llu] preSkip=%llu",
          static_cast<unsigned long long>(g_statSortCalls),
          static_cast<unsigned long long>(g_statSort16Calls),
          static_cast<unsigned long long>(g_statSortObjects),
          static_cast<unsigned long long>(g_statDrawObjFastSkips),
          static_cast<unsigned long long>(g_statDecalInline),
          static_cast<unsigned long long>(g_statBuildCalls),
          static_cast<unsigned long long>(g_statOccludersBuilt),
          static_cast<unsigned long long>(g_statCullCalls),
          static_cast<unsigned long long>(g_statCullTested),
          static_cast<unsigned long long>(g_statCullHidden),
          static_cast<unsigned long long>(g_statMtCullDispatches),
          static_cast<unsigned long long>(g_statVisParDispatches),
          static_cast<unsigned long long>(g_statVisParSoldiers),
          static_cast<unsigned long long>(g_statVisParRejVeh2),
          static_cast<unsigned long long>(g_statVisParRejIkExt),
          static_cast<unsigned long long>(g_statVisParRejBounds),
          static_cast<unsigned long long>(g_statVisParRejSmall),
          static_cast<unsigned long long>(g_statGridPreCullSkipped));
    if (g_statUpdateVisCalls > 0) {
        const double toMs = 1000.0 / static_cast<double>(qpcFreq());
        const double inv = 1.0 / static_cast<double>(g_statUpdateVisCalls);
        logFn("ObjectDrawer QPC/f: updateVis=%.3fms draw=%.3fms (total=%.3fms) | gridSplit=%.3f gridFused=%.3f rootOnly=%.3f (fused=%llu rootMob=%llu rootFull=%llu fb=%llu par=%llu flatReb=%llu flatFrust=%llu quadFast=%llu quadFb=%llu) sort=%.3f buildOcc=%.3f cull=%.3f visDist=%.3f (sFar=%.1f skip=%.1f sClose=%.1f sOth=%.1f[m=%.1f,r=%.1f,rSkip=%.1f,v=%.1f] nonS=%.1f)",
              g_ticksUpdateVis * toMs * inv,
              g_ticksDraw * toMs * inv,
              (g_ticksUpdateVis + g_ticksDraw) * toMs * inv,
              g_ticksGridCuller * toMs * inv,
              g_ticksGridPar * toMs * inv,
              g_ticksGridRootOnly * toMs * inv,
              static_cast<unsigned long long>(g_statGridFusedCalls),
              static_cast<unsigned long long>(g_statGridRootMobileCalls),
              static_cast<unsigned long long>(g_statGridRootFullCalls),
              static_cast<unsigned long long>(g_statGridFallbackCalls),
              static_cast<unsigned long long>(g_statGridParDispatches),
              static_cast<unsigned long long>(g_statFlatRebuilds),
              static_cast<unsigned long long>(g_statFlatFrustCalls),
              static_cast<unsigned long long>(g_statQuadFast),
              static_cast<unsigned long long>(g_statQuadFb),
              g_ticksSort * toMs * inv,
              g_ticksBuildOcc * toMs * inv,
              g_ticksCull * toMs * inv,
              g_ticksVisDist * toMs * inv,
              g_statVisSoldiersRun * inv,
              g_statVisSoldiersSkipped * inv,
              g_statVisSoldiersClose * inv,
              g_statVisSoldiersOther * inv,
              g_statVisSoldOthMode * inv,
              g_statVisSoldOthRag * inv,
              g_statVisRagSkipped * inv,
              g_statVisSoldOthVeh * inv,
              g_statVisNonSoldiers * inv);
    }
}

} // namespace

void filterVisDistCandidates(size_t newSize, void* const* hiddenCands, size_t hiddenCandCount) {
    if (!g_visDistCandValid) return;
    if (hiddenCandCount > 0u) {
        size_t w = 0u;
        const size_t n = g_visDistCandidates.size();
        if (hiddenCandCount <= 8u) {
            for (size_t i = 0u; i < n; ++i) {
                void* obj = g_visDistCandidates[i];
                bool hide = false;
                for (size_t j = 0u; j < hiddenCandCount; ++j) {
                    if (hiddenCands[j] == obj) {
                        hide = true;
                        break;
                    }
                }
                if (!hide) g_visDistCandidates[w++] = obj;
            }
        } else {
            for (size_t i = 0u; i < n; ++i) {
                void* obj = g_visDistCandidates[i];
                if (!std::binary_search(hiddenCands, hiddenCands + hiddenCandCount, obj)) {
                    g_visDistCandidates[w++] = obj;
                }
            }
        }
        g_visDistCandidates.resize(w);
    }
    g_visDistCandSize = newSize;
}

} // namespace propti::od

namespace propti {

bool installObjectDrawerHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, ThreadPool* pool, LogFn logFn) {
    return od::installObjectDrawerHooksImpl(exeMod, rendMod, cfg, pool, logFn);
}

void objectDrawerGetLastCamera(float& x, float& y, float& z, uint32_t& visFrame) {
    od::getLastCameraImpl(x, y, z, visFrame);
}

bool objectDrawerWasSoldierVisibleRecently(void* soldier) {
    return od::wasSoldierVisibleRecentlyImpl(soldier);
}

void resetObjectDrawerCaches() {
    od::resetObjectDrawerCachesImpl();
}

void logObjectDrawerStats(LogFn logFn) {
    od::logObjectDrawerStatsImpl(logFn);
}

} // namespace propti
