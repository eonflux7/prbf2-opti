#include "od_internal.h"

#include <atomic>

namespace propti::od {

SRWLOCK g_quadMirrorLock = SRWLOCK_INIT;
std::vector<QuadMirrorEntry> g_quadMirrorScratch;
bool g_quadTreeHooksInstalled = false;
bool g_binTreeHooksInstalled = false;

uint64_t g_statQuadFast = 0;
uint64_t g_statQuadFb = 0;
uint64_t g_statFlatRebuilds = 0;
uint64_t g_statFlatFrustCalls = 0;

namespace {

constexpr uint32_t kMaxFlatBinCaches   = 8u;
constexpr uint32_t kMaxQuadMirrors     = 4u;
constexpr uint32_t kMaxDenseTemplateId = 65533u;
constexpr uint16_t kZeroRawKeyTmplId   = 65534u;

FlatBinCache g_flatBinCaches[kMaxFlatBinCaches];
QuadMirror g_quadMirrors[kMaxQuadMirrors];
FlatPtrMap g_sortTemplateIds;
uint32_t g_nextSortTemplateId = 1u;
std::atomic<bool> g_flatCacheOverflow{false};
std::atomic<bool> g_quadMirrorOverflow{false};

inline bool geomHasOccluders(void* geom) {
    if (!geom) return false;
    if (!g_vtableStaticMesh) return false;
    if (*reinterpret_cast<void**>(geom) != g_vtableStaticMesh) return false;
    // Verified against RendDX9+0x0FC120 & +0x0FF750 (StaticMesh::setGeometryTransformation):
    // world-space occluder records vector at +0x33C/+0x340 is populated lazily on first
    // updateGeometry() when byte +0x348 (m_hasOccludersPending) != 0 using template vtbl[0xF0/4].
    const auto* gb = static_cast<const uint8_t*>(geom);
    const uint8_t* rFirst = *reinterpret_cast<const uint8_t* const*>(gb + 0x33C);
    const uint8_t* rLast = *reinterpret_cast<const uint8_t* const*>(gb + 0x340);
    if (rFirst && rLast > rFirst) return true;
    if (gb[0x348] != 0u) {
        void* tmpl = *reinterpret_cast<void* const*>(gb + 0x280);
        if (tmpl) {
            using FnGetOccCount = int (__attribute__((thiscall)) *)(void*);
            if (reinterpret_cast<FnGetOccCount>(vtblOf(tmpl)[0xF0 / 4])(tmpl) > 0) {
                return true;
            }
        }
    }
    return false;
}

inline bool objSubtreeHasOccluders(void* obj, uint32_t depth = 0u) {
    if (!obj) return false;
    if (depth > 8u) return true; // conservative on unexpectedly deep hierarchies
    if (geomHasOccluders(objectGeometry(obj))) return true;
    if ((objectFlags(obj) & 0x00800000u) != 0u) {
        uint32_t guard = 0u;
        void* ch = fastObjectChild(obj);
        for (; ch && guard < 64u; ch = objectSibling(ch), ++guard) {
            if (objSubtreeHasOccluders(ch, depth + 1u)) return true;
        }
        if (ch != nullptr) return true; // conservative if sibling chain exceeded guard
    }
    return false;
}

FnQuadTreeCreate  g_origQuadCreate  = nullptr;
FnQuadTreeDestroy g_origQuadDestroy = nullptr;
FnQuadTreeVoid    g_origQuadClear   = nullptr;
FnQuadTreeDtor    g_origQuadDtor    = nullptr;

FnBinTreeCreate   g_origBinTreeCreate   = nullptr;
FnBinTreeDestroy  g_origBinTreeDestroy  = nullptr;
FnBinTreeUpdate   g_origBinTreeUpdate   = nullptr;
FnBinTreeVoid     g_origBinTreeOptimize = nullptr;
FnBinTreeVoid     g_origBinTreeClear    = nullptr;
FnBinTreeDtor     g_origBinTreeDtor     = nullptr;
FnBinTreeGetFrust g_origBinTreeGetFrust = nullptr;

std::vector<void*> g_btFrustVisScratch;
std::vector<void*> g_btFrustAllScratch;
bool g_btFrustInUse = false;

struct ScopedBoolGuard {
    bool& flag;
    explicit ScopedBoolGuard(bool& f) : flag(f) { flag = true; }
    ~ScopedBoolGuard() { flag = false; }
};

inline QuadMirror* findOrAllocQuadMirrorLocked(void* culler) {
    QuadMirror* emptySlot = nullptr;
    for (uint32_t i = 0; i < kMaxQuadMirrors; ++i) {
        if (g_quadMirrors[i].culler == culler) return &g_quadMirrors[i];
        if (!emptySlot && g_quadMirrors[i].culler == nullptr) emptySlot = &g_quadMirrors[i];
    }
    if (emptySlot) {
        emptySlot->culler = culler;
        emptySlot->entries.clear();
        emptySlot->objToIdx.clear();
        emptySlot->occluderCount = 0u;
        if (emptySlot->entries.capacity() < 256) emptySlot->entries.reserve(256);
        if (emptySlot->objToIdx.capacity() < 256) emptySlot->objToIdx.reserve(256);
        return emptySlot;
    }
    g_quadMirrorOverflow.store(true, std::memory_order_release);
    return nullptr;
}

inline FlatBinCache* findFlatCache(void* culler) {
    for (uint32_t i = 0; i < kMaxFlatBinCaches; ++i) {
        if (g_flatBinCaches[i].culler == culler) return &g_flatBinCaches[i];
    }
    return nullptr;
}

inline bool isBinTreeLocked(void* culler) {
    return culler && *reinterpret_cast<const uint8_t*>(static_cast<const uint8_t*>(culler) + 0xA44) != 0;
}

inline FlatBinCache* findOrAllocFlatCache(void* culler) {
    FlatBinCache* emptySlot = nullptr;
    for (uint32_t i = 0; i < kMaxFlatBinCaches; ++i) {
        if (g_flatBinCaches[i].culler == culler) return &g_flatBinCaches[i];
        if (!emptySlot && g_flatBinCaches[i].culler == nullptr) emptySlot = &g_flatBinCaches[i];
    }
    if (emptySlot) {
        emptySlot->culler = culler;
        emptySlot->cachedRoot = nullptr;
        emptySlot->dirty = true;
        emptySlot->extraLeaves.clear();
        emptySlot->cullerObjToLeaf.clear();
        emptySlot->tombstones = 0;
        emptySlot->occluderLeafCount = 0;
        return emptySlot;
    }
    g_flatCacheOverflow.store(true, std::memory_order_release);
    return nullptr;
}

inline void invalidateFlatCache(void* culler, bool remove) {
    for (uint32_t i = 0; i < kMaxFlatBinCaches; ++i) {
        if (g_flatBinCaches[i].culler == culler) {
            g_flatBinCaches[i].dirty = true;
            g_flatBinCaches[i].cachedRoot = nullptr;
            g_flatBinCaches[i].buildFailedRoot = nullptr;
            g_flatBinCaches[i].extraLeaves.clear();
            g_flatBinCaches[i].cullerObjToLeaf.clear();
            g_flatBinCaches[i].tombstones = 0;
            g_flatBinCaches[i].occluderLeafCount = 0;
            if (remove) {
                g_flatBinCaches[i].nodes.clear();
                g_flatBinCaches[i].leaves.clear();
                g_flatBinCaches[i].leafSoA4.clear();
                g_flatBinCaches[i].leafPreCull.clear();
                g_flatBinCaches[i].culler = nullptr;
            }
            return;
        }
    }
}

// Shared tombstone helper for BinTree create/destroy/update hooks.
// Returns the previous object pointer (for hookBinTreeUpdateObject).
inline void* markLeafTombstone(FlatBinCache& cache, uint32_t encoded) {
    if (encoded & kExtraLeafBit) {
        const uint32_t ei = encoded & ~kExtraLeafBit;
        if (ei < cache.extraLeaves.size()) {
            void* old = cache.extraLeaves[ei].obj;
            if (old != nullptr) {
                cache.extraLeaves[ei].obj = nullptr;
                ++cache.tombstones;
            }
            return old;
        }
        return nullptr;
    }
    if (encoded < cache.leaves.size()) {
        void* old = cache.leaves[encoded].obj;
        if (old != nullptr) {
            cache.leaves[encoded].obj = nullptr;
            if (encoded < cache.leafPreCull.size()) {
                cache.leafPreCull[encoded] = kPreCullIneligible;
            }
            ++cache.tombstones;
        }
        return old;
    }
    return nullptr;
}

inline FlatBinLeaf makeFlatBinLeaf(void* obj, float nodeRadius) {
    FlatBinLeaf leaf{};
    leaf.obj = obj;
    if (obj) {
        const uint32_t flags = objectFlags(obj);
        void* const geom = objectGeometry(obj);
        leaf.geom = geom;
        leaf.pos = fastObjectAbsolutePosition(obj, flags);
        leaf.visRad = fastObjectVisualBoundingRadius(obj, flags);
        leaf.cullerRadius = !(nodeRadius <= leaf.visRad) ? nodeRadius : leaf.visRad;
        void* tmpl = objectTemplate(obj);
        leaf.cullScale = tmpl ? fastTmplCullRadiusScale(tmpl) : 1.0f;
        uint32_t bits = (kLeafFadeUnknown << kLeafFadeShift);
        if (tmpl) {
            const uint32_t cid = tmplClassId(tmpl);
            if (cid == g_cidPcoTemplate || cid == g_cidSoldierTemplate) bits |= kLeafPcoOrSoldier;
        }
        void** vt = vtblOf(obj);
        if (g_fnObjGetAbsPos && vt[0x68 / 4] == g_fnObjGetAbsPos) bits |= kLeafFastPos;
        if (g_fnObjGetVisRad && vt[0x90 / 4] == g_fnObjGetVisRad) bits |= kLeafFastRad;
        if (geom && g_vtableStaticMesh && *reinterpret_cast<void**>(geom) == g_vtableStaticMesh) {
            bits |= kLeafStaticMesh;
            const uint32_t rawTmpl = *reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(geom) + 0x280);
            const uint16_t tid = assignSortTemplateId(rawTmpl);
            bits |= (static_cast<uint32_t>(tid) << kLeafTmplIdShift);
        }
        // SimpleObject::m_decalObject (+0x148) is only created in SimpleObject::SimpleObject
        // (PRBF2+0x227CFA) before BinTree insertion and only cleared in ~SimpleObject (PRBF2+0x227D40),
        // never lazily on bullet impact. Combined with Object::updateGeometry (PRBF2+0x31D600) being
        // a pure no-op when (flags & 0x40000000) == 0, such leaves can skip objectDrawerDrawObject.
        if (geom && g_fnObjUpdateGeom && vt[0xB4 / 4] == g_fnObjUpdateGeom) {
            void* const fnDecal = vt[0xD8 / 4];
            bool noDecal = false;
            if (g_fnObjGetDecalNull && fnDecal == g_fnObjGetDecalNull) {
                noDecal = true;
            } else if (g_fnObjGetDecal && fnDecal == g_fnObjGetDecal) {
                void* const decalObj = *reinterpret_cast<void* const*>(
                    static_cast<const uint8_t*>(obj) + 0x148);
                noDecal = (decalObj == nullptr);
            }
            if (noDecal) {
                bits |= kLeafSimpleStatic;
            }
        }
        leaf.bits = bits;
    } else {
        leaf.cullerRadius = nodeRadius;
        leaf.bits = (kLeafFadeUnknown << kLeafFadeShift);
    }
    return leaf;
}

bool buildFlatBinRec(BinTreeNodeRaw* raw, FlatBinCache& cache, uint32_t depth, uint32_t& outIdx) {
    if (!raw || depth > 128u) return false;
    // Single-child internal node: flatten directly so traversals keep the
    // invariant that rightIdx != 0xFFFFFFFFu has valid left (idx+1) and right children.
    if ((raw->left != nullptr) != (raw->right != nullptr)) {
        return buildFlatBinRec(raw->left ? raw->left : raw->right, cache, depth + 1u, outIdx);
    }
    const uint32_t idx = static_cast<uint32_t>(cache.nodes.size());
    const uint32_t lBegin = static_cast<uint32_t>(cache.leaves.size());
    cache.nodes.push_back(FlatBinNode{raw->position, raw->radius, 0xFFFFFFFFu, lBegin, lBegin, 0u});
    if (raw->left && raw->right) {
        uint32_t leftIdx = 0u;
        uint32_t rightIdx = 0u;
        if (!buildFlatBinRec(raw->left, cache, depth + 1u, leftIdx)) return false; // placed at idx + 1
        if (!buildFlatBinRec(raw->right, cache, depth + 1u, rightIdx)) return false;
        cache.nodes[idx].rightIdx = rightIdx;
        cache.nodes[idx].leafEnd = static_cast<uint32_t>(cache.leaves.size());
    } else {
        const uint32_t leafIdx = static_cast<uint32_t>(cache.leaves.size());
        cache.leaves.push_back(makeFlatBinLeaf(raw->object, raw->radius));
        if (objSubtreeHasOccluders(raw->object)) {
            ++cache.occluderLeafCount;
        }
        cache.cullerObjToLeaf.insertOrAssign(raw, leafIdx);
        cache.nodes[idx].leafEnd = static_cast<uint32_t>(cache.leaves.size());
    }
    outIdx = idx;
    return true;
}

// ---------------------------------------------------------------------------
// QuadTreeCuller vtable hooks (flat mobile mirror for cullerB)
// ---------------------------------------------------------------------------

PR_HOOK_ALIGN void* __attribute__((thiscall)) hookQuadTreeCreateObject(void* self, const Vec3* pos, float radius, void* obj) {
    void* ret = g_origQuadCreate(self, pos, radius, obj);
    if (ret && self) {
        // Probe occluders BEFORE acquiring the non-recursive SRWLOCK.
        const bool hasOcc = objSubtreeHasOccluders(obj);
        SrwExclusiveGuard lk(g_quadMirrorLock);
        if (QuadMirror* m = findOrAllocQuadMirrorLocked(self)) {
            if (hasOcc) ++m->occluderCount;
            if (uint32_t* existing = m->objToIdx.find(ret)) {
                m->entries[*existing].obj = obj;
            } else {
                const uint32_t idx = static_cast<uint32_t>(m->entries.size());
                m->entries.push_back(QuadMirrorEntry{ret, obj});
                m->objToIdx.insertOrAssign(ret, idx);
            }
        }
    }
    return ret;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookQuadTreeDestroyObject(void* self, void* cullerObj) {
    g_origQuadDestroy(self, cullerObj);
    if (cullerObj && self) {
        SrwExclusiveGuard lk(g_quadMirrorLock);
        if (QuadMirror* m = findQuadMirrorLocked(self)) {
            uint32_t idx = 0;
            if (m->objToIdx.erase(cullerObj, &idx)) {
                const uint32_t lastIdx = static_cast<uint32_t>(m->entries.size() - 1u);
                if (idx != lastIdx) {
                    const QuadMirrorEntry moved = m->entries[lastIdx];
                    m->entries[idx] = moved;
                    m->objToIdx.insertOrAssign(moved.cullerObj, idx);
                }
                m->entries.pop_back();
            }
        }
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookQuadTreeClear(void* self) {
    g_origQuadClear(self);
    if (self) {
        SrwExclusiveGuard lk(g_quadMirrorLock);
        if (QuadMirror* m = findQuadMirrorLocked(self)) {
            m->entries.clear();
            m->objToIdx.clear();
            m->occluderCount = 0u;
        }
    }
}

PR_HOOK_ALIGN void* __attribute__((thiscall)) hookQuadTreeDtor(void* self, uint32_t flags) {
    if (self) {
        SrwExclusiveGuard lk(g_quadMirrorLock);
        if (QuadMirror* m = findQuadMirrorLocked(self)) {
            m->entries.clear();
            m->objToIdx.clear();
            m->occluderCount = 0u;
            m->culler = nullptr;
        }
    }
    return g_origQuadDtor(self, flags);
}

// ---------------------------------------------------------------------------
// BinTreeCuller vtable hooks (incremental tombstone/extraLeaves + FlatBinTree)
// ---------------------------------------------------------------------------

PR_HOOK_ALIGN void* __attribute__((thiscall)) hookBinTreeCreateObject(void* self, const Vec3* pos, float radius, void* obj) {
    if (isBinTreeLocked(self)) {
        invalidateFlatCache(self, false);
        return g_origBinTreeCreate(self, pos, radius, obj);
    }
    void* ret = g_origBinTreeCreate(self, pos, radius, obj);
    if (ret) {
        if (FlatBinCache* cache = findFlatCache(self)) {
            if (!cache->dirty) {
                BinTreeNodeRaw* curRoot = *reinterpret_cast<BinTreeNodeRaw**>(static_cast<uint8_t*>(self) + 0x08);
                if (cache->cachedRoot != curRoot || cache->extraLeaves.size() >= kMaxFlatExtraLeaves) {
                    invalidateFlatCache(self, false);
                } else {
                    const auto* node = reinterpret_cast<const BinTreeNodeRaw*>(ret);
                    const float cullerRad = node ? node->radius : radius;
                    const uint32_t eIdx = static_cast<uint32_t>(cache->extraLeaves.size());
                    cache->extraLeaves.push_back(makeFlatBinLeaf(obj, cullerRad));
                    if (objSubtreeHasOccluders(obj)) {
                        ++cache->occluderLeafCount;
                    }
                    if (uint32_t* existing = cache->cullerObjToLeaf.find(ret)) {
                        markLeafTombstone(*cache, *existing);
                        *existing = kExtraLeafBit | eIdx;
                        if (cache->tombstones >= kMaxFlatTombstones) {
                            cache->dirty = true;
                        }
                    } else {
                        cache->cullerObjToLeaf.insertOrAssign(ret, kExtraLeafBit | eIdx);
                    }
                }
            }
        }
    }
    return ret;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookBinTreeDestroyObject(void* self, void* cullerObj) {
    if (isBinTreeLocked(self)) {
        invalidateFlatCache(self, false);
        g_origBinTreeDestroy(self, cullerObj);
        return;
    }
    if (cullerObj) {
        if (FlatBinCache* cache = findFlatCache(self)) {
            if (!cache->dirty) {
                uint32_t encoded = 0;
                if (cache->cullerObjToLeaf.erase(cullerObj, &encoded)) {
                    markLeafTombstone(*cache, encoded);
                    if (cache->tombstones >= kMaxFlatTombstones) {
                        cache->dirty = true;
                    }
                } else {
                    cache->dirty = true;
                }
            }
        }
    }
    g_origBinTreeDestroy(self, cullerObj);
    if (FlatBinCache* cache = findFlatCache(self)) {
        if (!cache->dirty) {
            BinTreeNodeRaw* curRoot = *reinterpret_cast<BinTreeNodeRaw**>(static_cast<uint8_t*>(self) + 0x08);
            if (cache->cachedRoot != curRoot) cache->dirty = true;
        }
    }
}

PR_HOOK_ALIGN void* __attribute__((thiscall)) hookBinTreeUpdateObject(void* self, void* cullerObj, const Vec3* pos, float radius) {
    if (isBinTreeLocked(self)) {
        invalidateFlatCache(self, false);
        return g_origBinTreeUpdate(self, cullerObj, pos, radius);
    }
    void* oldObj = nullptr;
    if (cullerObj) {
        if (FlatBinCache* cache = findFlatCache(self)) {
            if (!cache->dirty) {
                uint32_t encoded = 0;
                if (cache->cullerObjToLeaf.erase(cullerObj, &encoded)) {
                    oldObj = markLeafTombstone(*cache, encoded);
                } else {
                    cache->dirty = true;
                }
            }
        }
    }
    void* ret = g_origBinTreeUpdate(self, cullerObj, pos, radius);
    if (FlatBinCache* cache = findFlatCache(self)) {
        if (!cache->dirty) {
            BinTreeNodeRaw* curRoot = *reinterpret_cast<BinTreeNodeRaw**>(static_cast<uint8_t*>(self) + 0x08);
            if (!ret || cache->cachedRoot != curRoot ||
                cache->extraLeaves.size() >= kMaxFlatExtraLeaves ||
                cache->tombstones >= kMaxFlatTombstones) {
                cache->dirty = true;
            } else {
                BinTreeNodeRaw* node = reinterpret_cast<BinTreeNodeRaw*>(ret);
                if (node->left != nullptr || node->right != nullptr) {
                    cache->dirty = true;
                } else {
                    void* obj = node->object;
                    if (!obj) obj = oldObj;
                    // Tombstone any prior leaf sharing `ret` so it can never become an orphaned UAF leaf.
                    uint32_t prevEnc = 0;
                    if (cache->cullerObjToLeaf.erase(ret, &prevEnc)) {
                        markLeafTombstone(*cache, prevEnc);
                    }
                    const float cullerRad = !(node->radius <= radius) ? node->radius : radius;
                    const uint32_t eIdx = static_cast<uint32_t>(cache->extraLeaves.size());
                    cache->extraLeaves.push_back(makeFlatBinLeaf(obj, cullerRad));
                    if (objSubtreeHasOccluders(obj)) {
                        ++cache->occluderLeafCount;
                    }
                    cache->cullerObjToLeaf.insertOrAssign(ret, kExtraLeafBit | eIdx);
                }
            }
        }
    }
    return ret;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookBinTreeOptimize(void* self) {
    invalidateFlatCache(self, false);
    g_origBinTreeOptimize(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookBinTreeClear(void* self) {
    invalidateFlatCache(self, false);
    g_origBinTreeClear(self);
}

PR_HOOK_ALIGN void* __attribute__((thiscall)) hookBinTreeDtor(void* self, uint32_t flags) {
    invalidateFlatCache(self, true);
    return g_origBinTreeDtor(self, flags);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookBinTreeGetObjectsFrustum(void* self, const void* frustum,
                                                                          VC71Vector<void*>* visible,
                                                                          VC71Vector<void*>* allVisible,
                                                                          void* predicator) {
    if (!self || !frustum || !g_ptrVecResize || g_btFrustInUse) {
        g_origBinTreeGetFrust(self, frustum, visible, allVisible, predicator);
        return;
    }
    ScopedBoolGuard reentrancyGuard(g_btFrustInUse);
    FlatBinCache* cache = ensureFlatBinTree(self);
    if (!cache) {
        g_origBinTreeGetFrust(self, frustum, visible, allVisible, predicator);
        return;
    }
    ++g_statFlatFrustCalls;
    if (cache->nodes.empty() && cache->extraLeaves.empty()) return;

    const FrustumSSE frustumSse = buildFrustumSSE(reinterpret_cast<const Plane3*>(frustum));

    bool predIsFlag = false;
    uint32_t predMask = 0;
    decodeFlagPredicator(predicator, predIsFlag, predMask);

    g_btFrustVisScratch.clear();
    g_btFrustAllScratch.clear();

    if (!cache->nodes.empty()) {
        const FlatBinLeaf* leaves = cache->leaves.data();
        walkFlatBinNodes(
            0u, cache->nodes.data(), frustumSse,
            [&](const FlatBinNode& n) {
                if (!predicator) {
                    for (uint32_t li = n.leafBegin; li < n.leafEnd; ++li) {
                        if (leaves[li].obj) g_btFrustVisScratch.push_back(leaves[li].obj);
                    }
                } else if (predIsFlag) {
                    for (uint32_t li = n.leafBegin; li < n.leafEnd; ++li) {
                        if (li + 4u < n.leafEnd && leaves[li + 4u].obj) {
                            _mm_prefetch(static_cast<const char*>(leaves[li + 4u].obj), _MM_HINT_T0);
                        }
                        void* obj = leaves[li].obj;
                        if (obj && (objectFlags(obj) & predMask) == predMask) g_btFrustVisScratch.push_back(obj);
                    }
                } else {
                    for (uint32_t li = n.leafBegin; li < n.leafEnd; ++li) {
                        if (li + 4u < n.leafEnd && leaves[li + 4u].obj) {
                            _mm_prefetch(static_cast<const char*>(leaves[li + 4u].obj), _MM_HINT_T0);
                        }
                        void* obj = leaves[li].obj;
                        if (obj && reinterpret_cast<FnPred>(vtblOf(predicator)[0])(predicator, obj)) {
                            g_btFrustVisScratch.push_back(obj);
                        }
                    }
                }
            },
            [&](uint32_t leafIdx) {
                void* obj = leaves[leafIdx].obj;
                if (obj && evalPredicateObj(obj, objectFlags(obj), predicator, predIsFlag, predMask)) {
                    g_btFrustAllScratch.push_back(obj);
                }
            });
    }

    const uint32_t extraCount = static_cast<uint32_t>(cache->extraLeaves.size());
    const FlatBinLeaf* extraLeaves = cache->extraLeaves.data();
    for (uint32_t ei = 0; ei < extraCount; ++ei) {
        if (ei + 4u < extraCount && extraLeaves[ei + 4u].obj) {
            _mm_prefetch(static_cast<const char*>(extraLeaves[ei + 4u].obj), _MM_HINT_T0);
        }
        const FlatBinLeaf& leaf = extraLeaves[ei];
        void* obj = leaf.obj;
        if (!obj) continue;
        const uint32_t flags = objectFlags(obj);
        if (!evalPredicateObj(obj, flags, predicator, predIsFlag, predMask)) continue;
        Vec3 pos{};
        float visRad = 0.0f;
        bool hasPos = false, hasRad = false;
        resolveLeafBounds(leaf, flags, true, true, pos, visRad, hasPos, hasRad);
        const float testRad = !(leaf.cullerRadius <= visRad) ? leaf.cullerRadius : visRad;
        bool inside = false;
        if (!frustumTestNodeSSE<true>(frustumSse, pos.x, pos.y, pos.z, testRad, inside)) continue;
        if (inside) g_btFrustVisScratch.push_back(obj);
        else g_btFrustAllScratch.push_back(obj);
    }

    appendToVcVec(visible, g_btFrustVisScratch);
    appendToVcVec(allVisible, g_btFrustAllScratch);
}

} // namespace

uint16_t assignSortTemplateId(uint32_t rawKey) {
    if (rawKey == 0u) return kZeroRawKeyTmplId;
    void* const keyPtr = reinterpret_cast<void*>(static_cast<uintptr_t>(rawKey));
    if (uint32_t* found = g_sortTemplateIds.find(keyPtr)) {
        return static_cast<uint16_t>(*found);
    }
    if (g_nextSortTemplateId > kMaxDenseTemplateId) {
        return 0u; // overflow fallback to 32-bit sort
    }
    const uint32_t id = g_nextSortTemplateId++;
    g_sortTemplateIds.insertOrAssign(keyPtr, id);
    return static_cast<uint16_t>(id);
}

void markFlatBinCachesDirty() {
    g_collGridCullerPtr = nullptr;
    g_sortTemplateIds.clear();
    g_nextSortTemplateId = 1u;
    bool anyFlatCuller = false;
    for (uint32_t i = 0; i < kMaxFlatBinCaches; ++i) {
        if (g_flatBinCaches[i].culler) {
            anyFlatCuller = true;
            g_flatBinCaches[i].dirty = true;
            g_flatBinCaches[i].cachedRoot = nullptr;
            g_flatBinCaches[i].buildFailedRoot = nullptr;
            g_flatBinCaches[i].extraLeaves.clear();
            g_flatBinCaches[i].cullerObjToLeaf.clear();
            g_flatBinCaches[i].tombstones = 0;
            g_flatBinCaches[i].occluderLeafCount = 0;
        }
    }
    if (!anyFlatCuller) {
        g_flatCacheOverflow.store(false, std::memory_order_release);
    }
    {
        SharedSRWGuard lockGuard(&g_quadMirrorLock);
        bool anyQuadMirror = false;
        for (uint32_t i = 0; i < kMaxQuadMirrors; ++i) {
            if (g_quadMirrors[i].culler) {
                anyQuadMirror = true;
                break;
            }
        }
        if (!anyQuadMirror) {
            g_quadMirrorOverflow.store(false, std::memory_order_release);
        }
    }
}

bool anyActiveOccluderLeaves() {
    // Conservative: only allow O(1) skip when all spatial hooks are active,
    // StaticMesh vtable is known, no cache slot overflowed, and the collision
    // BinTreeCuller (g_collGridCullerPtr) has been built cleanly with zero occluders.
    if (!g_binTreeHooksInstalled || !g_quadTreeHooksInstalled || !g_vtableStaticMesh ||
        g_flatCacheOverflow.load(std::memory_order_acquire) ||
        g_quadMirrorOverflow.load(std::memory_order_acquire) || !g_collGridCullerPtr) {
        return true;
    }
    bool sawCollGridBuilt = false;
    for (uint32_t i = 0; i < kMaxFlatBinCaches; ++i) {
        const FlatBinCache& c = g_flatBinCaches[i];
        if (!c.culler) continue;
        if (c.dirty || c.occluderLeafCount > 0u) return true;
        if (c.culler == g_collGridCullerPtr) {
            sawCollGridBuilt = true;
        }
    }
    if (!sawCollGridBuilt) return true;
    {
        SharedSRWGuard lockGuard(&g_quadMirrorLock);
        for (uint32_t i = 0; i < kMaxQuadMirrors; ++i) {
            const QuadMirror& m = g_quadMirrors[i];
            if (m.culler && m.occluderCount > 0u) return true;
        }
    }
    return false;
}

void reserveSpatialCacheArenas() {
    g_quadMirrorScratch.reserve(256);
    g_btFrustVisScratch.reserve(1024);
    g_btFrustAllScratch.reserve(512);
    g_sortTemplateIds.reserve(2048);
}

QuadMirror* findQuadMirrorLocked(void* culler) {
    for (uint32_t i = 0; i < kMaxQuadMirrors; ++i) {
        if (g_quadMirrors[i].culler == culler) return &g_quadMirrors[i];
    }
    return nullptr;
}

FlatBinCache* ensureFlatBinTree(void* culler) {
    if (!culler || !g_binTreeHooksInstalled) return nullptr;
    BinTreeNodeRaw* root = *reinterpret_cast<BinTreeNodeRaw**>(static_cast<uint8_t*>(culler) + 0x08);
    FlatBinCache* cache = findOrAllocFlatCache(culler);
    if (!cache) return nullptr;
    if (!root) {
        cache->nodes.clear();
        cache->leaves.clear();
        cache->leafSoA4.clear();
        cache->leafPreCull.clear();
        cache->extraLeaves.clear();
        cache->cullerObjToLeaf.clear();
        cache->tombstones = 0;
        cache->occluderLeafCount = 0;
        cache->cachedRoot = nullptr;
        cache->dirty = false;
        return cache;
    }
    if (!cache->dirty &&
        cache->cachedRoot == root &&
        cache->extraLeaves.size() < kMaxFlatExtraLeaves &&
        cache->tombstones < kMaxFlatTombstones) {
        return cache;
    }
    if (cache->buildFailedRoot == root) {
        return nullptr;
    }
    cache->nodes.clear();
    cache->leaves.clear();
    cache->leafSoA4.clear();
    cache->leafPreCull.clear();
    cache->extraLeaves.clear();
    cache->cullerObjToLeaf.clear();
    cache->tombstones = 0;
    cache->occluderLeafCount = 0;
    if (cache->nodes.capacity() < 4096) cache->nodes.reserve(16384);
    if (cache->leaves.capacity() < 2048) cache->leaves.reserve(8192);
    if (cache->leafSoA4.capacity() < 512) cache->leafSoA4.reserve(2048);
    if (cache->leafPreCull.capacity() < 2048) cache->leafPreCull.reserve(8192);
    if (cache->cullerObjToLeaf.capacity() < 4096) cache->cullerObjToLeaf.reserve(8192);
    uint32_t rootIdx = 0u;
    if (!buildFlatBinRec(root, *cache, 0u, rootIdx)) {
        invalidateFlatCache(culler, false);
        cache->buildFailedRoot = root;
        return nullptr;
    }
    const size_t leafCount = cache->leaves.size();
    const size_t soaCount = (leafCount + 3u) >> 2;
    cache->leafSoA4.resize(soaCount);
    cache->leafPreCull.resize(leafCount, kPreCullIneligible);
    constexpr uint32_t kPreCullReqBits = kLeafFastPos | kLeafFastRad | kLeafStaticMesh | kLeafSimpleStatic;
    for (size_t i = 0u; i < leafCount; ++i) {
        const FlatBinLeaf& leaf = cache->leaves[i];
        FlatBinLeafSoA4& blk = cache->leafSoA4[i >> 2];
        const size_t lane = i & 3u;
        blk.posX[lane] = leaf.pos.x;
        blk.posY[lane] = leaf.pos.y;
        blk.posZ[lane] = leaf.pos.z;
        blk.scaledRad[lane] = leaf.cullScale * leaf.visRad;
        if (leaf.obj && leaf.geom &&
            (leaf.bits & kPreCullReqBits) == kPreCullReqBits &&
            (leaf.bits & kLeafPcoOrSoldier) == 0u &&
            (objectFlags(leaf.obj) & 0x00800000u) == 0u) {
            cache->leafPreCull[i] = kPreCullUnknown;
        }
    }
    for (size_t i = leafCount; i < soaCount * 4u; ++i) {
        FlatBinLeafSoA4& blk = cache->leafSoA4[i >> 2];
        const size_t lane = i & 3u;
        blk.posX[lane] = 0.0f;
        blk.posY[lane] = 0.0f;
        blk.posZ[lane] = 0.0f;
        blk.scaledRad[lane] = 0.0f;
    }
    cache->buildFailedRoot = nullptr;
    cache->cachedRoot = root;
    cache->dirty = false;
    ++g_statFlatRebuilds;
    return cache;
}

void traverseFlatBinRootOnly(const FlatBinCache& cache, const FrustumSSE& frustumSse,
                             void* predicator, bool predIsFlag, uint32_t predMask,
                             bool frustumTestEachObject, std::vector<void*>& out,
                             uint32_t& partialCount) {
    auto emitLeaf = [&](const FlatBinLeaf& leaf, bool inside) {
        void* obj = leaf.obj;
        if (!obj) return;
        const uint32_t flags = objectFlags(obj);
        if (!evalPredicateObj(obj, flags, predicator, predIsFlag, predMask)) return;
        if (!inside) {
            ++partialCount;
            if (frustumTestEachObject) {
                Vec3 pos{};
                float visRad = 0.0f;
                bool hasPos = false, hasRad = false;
                resolveLeafBounds(leaf, flags, true, true, pos, visRad, hasPos, hasRad);
                if (!frustumTestSphereSSE<true>(frustumSse, pos.x, pos.y, pos.z, visRad)) return;
            }
        }
        out.push_back(obj);
    };

    if (!cache.nodes.empty()) {
        const FlatBinLeaf* leaves = cache.leaves.data();
        walkFlatBinNodes(
            0u, cache.nodes.data(), frustumSse,
            [&](const FlatBinNode& n) {
                for (uint32_t li = n.leafBegin; li < n.leafEnd; ++li) {
                    if (li + 4u < n.leafEnd && leaves[li + 4u].obj) {
                        _mm_prefetch(static_cast<const char*>(leaves[li + 4u].obj), _MM_HINT_T0);
                    }
                    emitLeaf(leaves[li], true);
                }
            },
            [&](uint32_t leafIdx) {
                emitLeaf(leaves[leafIdx], false);
            });
    }

    const uint32_t extraCount = static_cast<uint32_t>(cache.extraLeaves.size());
    const FlatBinLeaf* extraLeaves = cache.extraLeaves.data();
    for (uint32_t ei = 0; ei < extraCount; ++ei) {
        if (ei + 4u < extraCount && extraLeaves[ei + 4u].obj) {
            _mm_prefetch(static_cast<const char*>(extraLeaves[ei + 4u].obj), _MM_HINT_T0);
        }
        const FlatBinLeaf& leaf = extraLeaves[ei];
        void* obj = leaf.obj;
        if (!obj) continue;
        const uint32_t flags = objectFlags(obj);
        if (!evalPredicateObj(obj, flags, predicator, predIsFlag, predMask)) continue;
        Vec3 pos{};
        float visRad = 0.0f;
        bool hasPos = false, hasRad = false;
        resolveLeafBounds(leaf, flags, true, true, pos, visRad, hasPos, hasRad);
        const float testRad = !(leaf.cullerRadius <= visRad) ? leaf.cullerRadius : visRad;
        if (!frustumTestSphereSSE<true>(frustumSse, pos.x, pos.y, pos.z, testRad)) continue;
        ++partialCount;
        if (frustumTestEachObject && testRad != visRad &&
            !frustumTestSphereSSE<true>(frustumSse, pos.x, pos.y, pos.z, visRad)) {
            continue;
        }
        out.push_back(obj);
    }
}

void installSpatialCacheHooks(uint8_t* exeBase, LogFn logFn) {
    using namespace proffsets::exe;

    int okBt = 0;
    void* oCreate = nullptr;
    void* oDestroy = nullptr;
    void* oUpdate = nullptr;
    void* oOpt = nullptr;
    void* oClear = nullptr;
    void* oDtor = nullptr;
    void* oFrust = nullptr;
    if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_BinTreeCuller), kSlot_BinTree_CreateObject,
                           exeBase, kFn_BinTree_CreateObject, reinterpret_cast<void*>(&hookBinTreeCreateObject),
                           &oCreate, logFn, "BinTree::createObj")) {
        g_origBinTreeCreate = reinterpret_cast<FnBinTreeCreate>(oCreate);
        ++okBt;
    }
    if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_BinTreeCuller), kSlot_BinTree_DestroyObject,
                           exeBase, kFn_BinTree_DestroyObject, reinterpret_cast<void*>(&hookBinTreeDestroyObject),
                           &oDestroy, logFn, "BinTree::destroyObj")) {
        g_origBinTreeDestroy = reinterpret_cast<FnBinTreeDestroy>(oDestroy);
        ++okBt;
    }
    if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_BinTreeCuller), kSlot_BinTree_UpdateObject,
                           exeBase, kFn_BinTree_UpdateObject, reinterpret_cast<void*>(&hookBinTreeUpdateObject),
                           &oUpdate, logFn, "BinTree::updateObj")) {
        g_origBinTreeUpdate = reinterpret_cast<FnBinTreeUpdate>(oUpdate);
        ++okBt;
    }
    if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_BinTreeCuller), kSlot_BinTree_Optimize,
                           exeBase, kFn_BinTree_Optimize, reinterpret_cast<void*>(&hookBinTreeOptimize),
                           &oOpt, logFn, "BinTree::optimize")) {
        g_origBinTreeOptimize = reinterpret_cast<FnBinTreeVoid>(oOpt);
        ++okBt;
    }
    if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_BinTreeCuller), kSlot_BinTree_Clear,
                           exeBase, kFn_BinTree_Clear, reinterpret_cast<void*>(&hookBinTreeClear),
                           &oClear, logFn, "BinTree::clear")) {
        g_origBinTreeClear = reinterpret_cast<FnBinTreeVoid>(oClear);
        ++okBt;
    }
    if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_BinTreeCuller), kSlot_BinTree_Dtor,
                           exeBase, kFn_BinTree_Dtor, reinterpret_cast<void*>(&hookBinTreeDtor),
                           &oDtor, logFn, "BinTree::dtor")) {
        g_origBinTreeDtor = reinterpret_cast<FnBinTreeDtor>(oDtor);
        ++okBt;
    }
    if (okBt == 6) {
        g_binTreeHooksInstalled = true;
        if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_BinTreeCuller), kSlot_BinTree_GetObjFrustum,
                               exeBase, kFn_BinTree_GetObjFrustum, reinterpret_cast<void*>(&hookBinTreeGetObjectsFrustum),
                               &oFrust, logFn, "BinTree::getObjFrust")) {
            g_origBinTreeGetFrust = reinterpret_cast<FnBinTreeGetFrust>(oFrust);
            ++okBt;
        }
    }
    logFn("ObjectDrawer FlatBinTree hooks installed: %d/7", okBt);

    int okQt = 0;
    void* oQCreate = nullptr;
    void* oQDestroy = nullptr;
    void* oQClear = nullptr;
    void* oQDtor = nullptr;
    if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_QuadTreeCuller), kSlot_QuadTree_CreateObject,
                           exeBase, kFn_QuadTree_CreateObject, reinterpret_cast<void*>(&hookQuadTreeCreateObject),
                           &oQCreate, logFn, "QuadTree::createObj")) {
        g_origQuadCreate = reinterpret_cast<FnQuadTreeCreate>(oQCreate);
        ++okQt;
    }
    if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_QuadTreeCuller), kSlot_QuadTree_DestroyObject,
                           exeBase, kFn_QuadTree_DestroyObject, reinterpret_cast<void*>(&hookQuadTreeDestroyObject),
                           &oQDestroy, logFn, "QuadTree::destroyObj")) {
        g_origQuadDestroy = reinterpret_cast<FnQuadTreeDestroy>(oQDestroy);
        ++okQt;
    }
    if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_QuadTreeCuller), kSlot_QuadTree_Clear,
                           exeBase, kFn_QuadTree_Clear, reinterpret_cast<void*>(&hookQuadTreeClear),
                           &oQClear, logFn, "QuadTree::clear")) {
        g_origQuadClear = reinterpret_cast<FnQuadTreeVoid>(oQClear);
        ++okQt;
    }
    if (patchVtableSlotRva(reinterpret_cast<void**>(exeBase + kVtable_QuadTreeCuller), kSlot_QuadTree_Dtor,
                           exeBase, kFn_QuadTree_Dtor, reinterpret_cast<void*>(&hookQuadTreeDtor),
                           &oQDtor, logFn, "QuadTree::dtor")) {
        g_origQuadDtor = reinterpret_cast<FnQuadTreeDtor>(oQDtor);
        ++okQt;
    }
    g_quadTreeHooksInstalled = (okQt == 4);
    logFn("ObjectDrawer QuadTreeMirror hooks installed: %d/4", okQt);
}

} // namespace propti::od
