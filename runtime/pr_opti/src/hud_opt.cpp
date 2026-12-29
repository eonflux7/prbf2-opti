#include "hud_opt.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"

namespace propti {

namespace {

constexpr uint32_t kSlotEmpty     = 0xFFFFFFFFu;
constexpr uint32_t kSlotTombstone = 0xFFFFFFFEu;

inline uint32_t hashString32(std::string_view s) noexcept {
    const uint64_t h = fnv1a64(s.data(), s.size());
    return static_cast<uint32_t>(h ^ (h >> 32));
}

inline uint32_t hashLowerAndCopy(const char* src, char* stackBuf, size_t stackCap,
                                  std::string& heapBuf, std::string_view& outView) {
    uint64_t h = kFnv1a64Offset;
    size_t len = 0u;
    bool onHeap = false;
    while (src[len] != '\0') {
        const unsigned char lc = toLowerAscii(static_cast<unsigned char>(src[len]));
        h ^= static_cast<uint64_t>(lc);
        h *= kFnv1a64Prime;
        if (!onHeap) {
            if (len < stackCap) {
                stackBuf[len] = static_cast<char>(lc);
            } else {
                heapBuf.assign(stackBuf, len);
                heapBuf.push_back(static_cast<char>(lc));
                onHeap = true;
            }
        } else {
            heapBuf.push_back(static_cast<char>(lc));
        }
        ++len;
    }
    outView = onHeap ? std::string_view(heapBuf) : std::string_view(stackBuf, len);
    return static_cast<uint32_t>(h ^ (h >> 32));
}

// ---------------------------------------------------------------------------
// Zero-alloc flat string arena + open-addressed FNV-1a map (shared by NameTree & Ref2Tex)
// ---------------------------------------------------------------------------
template <typename Value>
struct FlatStringMap {
    struct Slot {
        uint32_t hash   = 0u;
        uint32_t offset = kSlotEmpty;
        uint32_t len    = 0u;
        Value    value  = Value{};
    };

    std::vector<Slot> slots;
    std::vector<char> arena;
    size_t   count       = 0u;
    size_t   tombstones  = 0u;
    uint32_t rehashGen   = 0u;
    uint32_t mutationGen = 0u;
    bool     dirty       = false;

    void clear() noexcept {
        for (Slot& s : slots) {
            s.offset = kSlotEmpty;
            s.value  = Value{};
        }
        arena.clear();
        count = 0u;
        tombstones = 0u;
        ++mutationGen;
    }

    bool rehash(size_t newCap) {
        newCap = nextPow2(newCap, 16u);
        std::vector<Slot> nextSlots(newCap);
        std::vector<char> nextArena;
        nextArena.reserve(arena.size());
        const size_t mask = newCap - 1u;

        for (const Slot& s : slots) {
            if (s.offset >= kSlotTombstone) continue;
            const uint32_t newOff = static_cast<uint32_t>(nextArena.size());
            if (s.len > 0u) {
                nextArena.insert(nextArena.end(), arena.data() + s.offset, arena.data() + s.offset + s.len);
            }
            size_t idx = s.hash & mask;
            while (nextSlots[idx].offset != kSlotEmpty) {
                idx = (idx + 1u) & mask;
            }
            nextSlots[idx] = Slot{s.hash, newOff, s.len, s.value};
        }
        slots.swap(nextSlots);
        arena.swap(nextArena);
        tombstones = 0u;
        ++rehashGen;
        ++mutationGen;
        return true;
    }

    bool findSlotHashed(std::string_view key, uint32_t h, size_t& outSlot, size_t& outInsertSlot) const noexcept {
        outSlot = slots.size();
        outInsertSlot = slots.size();
        if (slots.empty()) return false;
        const uint32_t len = static_cast<uint32_t>(key.size());
        const size_t mask = slots.size() - 1u;
        size_t idx = h & mask;
        size_t firstTomb = slots.size();

        for (;;) {
            const Slot& s = slots[idx];
            if (s.offset == kSlotEmpty) {
                outInsertSlot = (firstTomb < slots.size()) ? firstTomb : idx;
                return false;
            }
            if (s.offset == kSlotTombstone) {
                if (firstTomb == slots.size()) firstTomb = idx;
            } else if (s.hash == h && s.len == len &&
                       (len == 0u || std::memcmp(arena.data() + s.offset, key.data(), len) == 0)) {
                outSlot = idx;
                outInsertSlot = idx;
                return true;
            }
            idx = (idx + 1u) & mask;
        }
    }

    Value find(std::string_view key) const noexcept {
        if (slots.empty() || count == 0u) return Value{};
        size_t found = 0u, ins = 0u;
        if (findSlotHashed(key, hashString32(key), found, ins)) {
            return slots[found].value;
        }
        return Value{};
    }

    bool canInsertAtWithoutRehash(size_t slotIdx) const noexcept {
        if (slots.empty() || slotIdx >= slots.size()) return false;
        if ((count + tombstones + 1u) * 10u >= slots.size() * 7u) return false;
        return slots[slotIdx].offset >= kSlotTombstone;
    }

    void writeNewAt(size_t slotIdx, std::string_view key, uint32_t h, Value value) {
        Slot& dst = slots[slotIdx];
        if (dst.offset == kSlotTombstone) --tombstones;
        const uint32_t len = static_cast<uint32_t>(key.size());
        const uint32_t off = static_cast<uint32_t>(arena.size());
        if (len > 0u) {
            arena.insert(arena.end(), key.data(), key.data() + len);
        }
        dst = Slot{h, off, len, value};
        ++count;
        ++mutationGen;
    }

    size_t insertHashed(std::string_view key, uint32_t h, Value value,
                        size_t initialCap, bool& outRehashed, bool& outExisted, Value& outOldVal) {
        outRehashed = false;
        outExisted = false;
        outOldVal = Value{};
        if (slots.empty()) {
            outRehashed = rehash(initialCap);
        } else if ((count + tombstones + 1u) * 10u >= slots.size() * 7u) {
            const size_t target = (count * 2u < slots.size()) ? slots.size() : (slots.size() * 2u);
            outRehashed = rehash(target);
        }

        size_t found = 0u, ins = 0u;
        if (findSlotHashed(key, h, found, ins)) {
            outExisted = true;
            outOldVal = slots[found].value;
            slots[found].value = value;
            return found;
        }
        writeNewAt(ins, key, h, value);
        return ins;
    }

    void insert(std::string_view key, Value value) {
        bool rehashed = false, existed = false;
        Value oldVal{};
        insertHashed(key, hashString32(key), value, 16u, rehashed, existed, oldVal);
    }

    void eraseSlot(size_t slotIdx) noexcept {
        if (slotIdx >= slots.size() || slots[slotIdx].offset >= kSlotTombstone) return;
        slots[slotIdx].offset = kSlotTombstone;
        slots[slotIdx].value  = Value{};
        --count;
        ++tombstones;
        ++mutationGen;
        if (count == 0u) {
            clear();
        }
    }
};

inline int cmpUnsignedStr(std::string_view a, std::string_view b) noexcept {
    const size_t minLen = (a.size() < b.size()) ? a.size() : b.size();
    if (minLen > 0u) {
        const int c = std::memcmp(a.data(), b.data(), minLen);
        if (c != 0) return c;
    }
    return (a.size() < b.size()) ? -1 : ((a.size() > b.size()) ? 1 : 0);
}

struct ContainerIndex {
    struct SortedNode {
        void*    node;
        uint32_t nameOff;
        uint32_t nameLen;
    };

    FlatStringMap<void*>    map;
    std::vector<SortedNode> sorted;
    std::vector<char>       sortedArena;
    bool                    dirty = false;

    void clear() noexcept {
        map.clear();
        sorted.clear();
        sortedArena.clear();
    }

    void* find(std::string_view key) const noexcept {
        return map.find(key);
    }

    void insertFirstWins(std::string_view key, void* value) {
        bool rehashed = false, existed = false;
        void* oldVal = nullptr;
        const uint32_t h = hashString32(key);
        const size_t slotIdx = map.insertHashed(key, h, value, 16u, rehashed, existed, oldVal);
        if (existed) {
            map.slots[slotIdx].value = oldVal;
        }
    }

    size_t upperBound(std::string_view name) const noexcept {
        auto it = std::upper_bound(
            sorted.begin(), sorted.end(), name,
            [this](std::string_view key, const SortedNode& e) noexcept {
                const std::string_view en(sortedArena.data() + e.nameOff, e.nameLen);
                return cmpUnsignedStr(key, en) < 0;
            });
        return static_cast<size_t>(it - sorted.begin());
    }

    void insertSortedAt(size_t pos, void* node, std::string_view name) {
        const uint32_t off = static_cast<uint32_t>(sortedArena.size());
        const uint32_t len = static_cast<uint32_t>(name.size());
        if (len > 0u) {
            sortedArena.insert(sortedArena.end(), name.data(), name.data() + len);
        }
        sorted.insert(sorted.begin() + static_cast<ptrdiff_t>(pos), SortedNode{node, off, len});
    }
};

// ---------------------------------------------------------------------------
// Per-Ref2System O(1) texture cache: FlatStringMap + handle->slot intrusive index
// ---------------------------------------------------------------------------
struct PerRef2TexCache {
    FlatStringMap<uint32_t> byName;
    std::unordered_map<uint32_t, uint32_t> byHandle;
    std::vector<uint32_t> nextSlot; // parallel to byName.slots for duplicate-handle aliases

    void rebuildHandleIndex() {
        byHandle.clear();
        nextSlot.assign(byName.slots.size(), kSlotEmpty);
        for (size_t i = 0u; i < byName.slots.size(); ++i) {
            const auto& s = byName.slots[i];
            if (s.offset >= kSlotTombstone) continue;
            auto it = byHandle.find(s.value);
            if (it == byHandle.end()) {
                nextSlot[i] = kSlotEmpty;
                byHandle.emplace(s.value, static_cast<uint32_t>(i));
            } else {
                nextSlot[i] = it->second;
                it->second = static_cast<uint32_t>(i);
            }
        }
    }

    void linkHandle(uint32_t handle, size_t slotIdx) {
        if (nextSlot.size() != byName.slots.size()) {
            rebuildHandleIndex();
            return;
        }
        auto it = byHandle.find(handle);
        if (it == byHandle.end()) {
            nextSlot[slotIdx] = kSlotEmpty;
            byHandle.emplace(handle, static_cast<uint32_t>(slotIdx));
        } else {
            nextSlot[slotIdx] = it->second;
            it->second = static_cast<uint32_t>(slotIdx);
        }
    }

    void insertAtPrepared(size_t slotIdx, std::string_view key, uint32_t h, uint32_t handle) {
        byName.writeNewAt(slotIdx, key, h, handle);
        linkHandle(handle, slotIdx);
    }

    void insertHashed(std::string_view key, uint32_t h, uint32_t handle) {
        bool rehashed = false, existed = false;
        uint32_t oldVal = 0u;
        const size_t slotIdx = byName.insertHashed(key, h, handle, 64u, rehashed, existed, oldVal);
        if (rehashed) {
            rebuildHandleIndex();
        } else if (existed) {
            if (oldVal != handle) rebuildHandleIndex();
        } else {
            linkHandle(handle, slotIdx);
        }
    }

    void eraseByHandle(uint32_t handle) noexcept {
        auto it = byHandle.find(handle);
        if (it == byHandle.end()) return;
        uint32_t slotIdx = it->second;
        byHandle.erase(it);
        while (slotIdx != kSlotEmpty && slotIdx < byName.slots.size()) {
            const uint32_t next = (slotIdx < nextSlot.size()) ? nextSlot[slotIdx] : kSlotEmpty;
            if (slotIdx < nextSlot.size()) nextSlot[slotIdx] = kSlotEmpty;
            byName.eraseSlot(slotIdx);
            slotIdx = next;
        }
        if (byName.count == 0u) {
            byHandle.clear();
        }
    }
};

struct Ref2TexCache {
    std::unordered_map<void*, PerRef2TexCache> perRef2;
    void* lastRef2 = nullptr;
    PerRef2TexCache* lastCache = nullptr;

    PerRef2TexCache* find(void* ref2) noexcept {
        if (lastCache && ref2 == lastRef2) return lastCache;
        auto it = perRef2.find(ref2);
        if (it == perRef2.end()) return nullptr;
        lastRef2 = ref2;
        lastCache = &it->second;
        return lastCache;
    }

    PerRef2TexCache& getOrCreate(void* ref2) {
        if (lastCache && ref2 == lastRef2) return *lastCache;
        PerRef2TexCache& cache = perRef2[ref2];
        lastRef2 = ref2;
        lastCache = &cache;
        return cache;
    }

    void eraseByHandle(void* ref2, uint32_t handle) noexcept {
        if (PerRef2TexCache* cache = find(ref2)) {
            cache->eraseByHandle(handle);
        }
    }

    void eraseByRef2(void* ref2) noexcept {
        if (lastRef2 == ref2) {
            lastRef2 = nullptr;
            lastCache = nullptr;
        }
        perRef2.erase(ref2);
    }

    void clear() noexcept {
        lastRef2 = nullptr;
        lastCache = nullptr;
        perRef2.clear();
    }
};

struct NameTreeNode {
    void** vptr;
    NameTreeNode* next;
};

struct NameTreeContainer {
    void** vptr;
    NameTreeNode* next;
    NameTreeNode* m_children;
    char* m_name;
};

struct NameTreeObjectEntry {
    void** vptr;
    NameTreeNode* next;
    void* m_object;
};

using FnOpNew = void*(__cdecl*)(size_t sz);
using FnObjGetName = const char*(__thiscall*)(void* obj);
using FnNodeGetName = const char*(__thiscall*)(NameTreeNode* node);
using FnNodeGetObject = void*(__thiscall*)(NameTreeNode* node);
using FnNodeIsContainer = bool(__thiscall*)(NameTreeNode* node);
using FnNodeInsert = bool(__thiscall*)(NameTreeNode* node, void* sys, void* obj, const char* container);
using FnNodeCreateContainer = NameTreeNode*(__thiscall*)(NameTreeNode* node, void* sys, const char* path);
using FnNodeEraseObj = bool(__thiscall*)(NameTreeNode* node, void* sys, void* obj);
using FnNodeEraseNode = bool(__thiscall*)(NameTreeNode* node, void* sys, NameTreeNode* target);
using FnNodeClose = bool(__thiscall*)(NameTreeNode* node, void* sys);
using FnNodeFindObj = void*(__thiscall*)(NameTreeNode* node, void* sys, const char* path);
using FnNodeDtor = void*(__thiscall*)(NameTreeNode* node, uint32_t flags);

using FnRef2LoadTex = uint32_t(__thiscall*)(void* sys, const char* name, bool menuPath);
using FnRef2ReleaseTex = void(__thiscall*)(void* sys, uint32_t handle);
using FnRef2Close = bool(__thiscall*)(void* sys);
using FnRef2PreRender = void(__thiscall*)(void* sys);
using FnRef2PostRender = void(__thiscall*)(void* sys);
using FnRef2Helper = void(__thiscall*)(void* sys);
using FnVoidNoArg = void(__thiscall*)(void* obj);
using FnVoidOneArg = void(__thiscall*)(void* obj, void* arg);
using FnClassMgrGet = void*(__thiscall*)(void* cm, void* strObj);
using FnVc71StrCtorCStr = void*(__thiscall*)(void* strObj, const char* cstr);
using FnVc71StrDtor = void(__thiscall*)(void* strObj);
using FnSplitRender = void(__thiscall*)(void* self, void* a0, void* a1, void* a2, void* a3, void* ctx);
using FnSplitUpdate = uint8_t(__thiscall*)(void* self, void* a0, void* a1, void* a2, float dt);

uintptr_t g_exeBase = 0;
void* g_entryVptr = nullptr;
FnOpNew g_fnOpNew = nullptr;

FnNodeDtor g_origContainerDtor = nullptr;
FnNodeDtor g_origRootDtor = nullptr;
FnNodeInsert g_origInsert = nullptr;
FnNodeEraseObj g_origEraseObj = nullptr;
FnNodeEraseNode g_origEraseNode = nullptr;
FnNodeClose g_origContainerClose = nullptr;
FnNodeClose g_origRootClose = nullptr;
FnNodeFindObj g_origFindObj = nullptr;

FnRef2LoadTex g_origLoadTex = nullptr;
FnRef2ReleaseTex g_origReleaseTex = nullptr;
FnRef2Close g_origRef2Close = nullptr;

// Wave 8C H2-H4 state
FnRef2PreRender g_origRef2PreRender = nullptr;
FnRef2PostRender g_origRef2PostRender = nullptr;
FnRef2Helper g_fnPreRenderHelper1 = nullptr;
FnRef2Helper g_fnPreRenderHelper2 = nullptr;
void* g_cachedQuadDrawer = nullptr;
uint32_t g_ref2CloseGen = 0u;

FnSplitRender g_origSplitRender = nullptr;
FnSplitUpdate g_origSplitUpdate = nullptr;
void* g_vtBf2Split = nullptr;
void* g_vtSplit = nullptr;
void* g_vtBf2Cull = nullptr;
void* g_vtCull = nullptr;
void* g_vtShowCond = nullptr;
void* g_vtHudInfoLayer = nullptr;

bool g_installed = false;
bool g_l8Installed = false;
bool g_hInstalled = false;
std::unordered_map<void*, ContainerIndex> g_containers;
Ref2TexCache g_texCache;

uint64_t g_inserts = 0;
uint64_t g_findHits = 0;
uint64_t g_findMisses = 0;
uint64_t g_texHits = 0;
uint64_t g_texMisses = 0;

uint64_t g_hudQuadCacheHit = 0;
uint64_t g_hudBoolSkip = 0;
uint64_t g_hudUpdCullSkip = 0;
uint64_t g_hudRndCullSkip = 0;

inline bool patchSlotExpected(void** slot, void* expected, void* replacement, void** outOrig,
                              HudOptLogFn logFn = nullptr, const char* label = nullptr) {
    return patchVtableSlotAt(slot, reinterpret_cast<uintptr_t>(expected), replacement, outOrig, logFn, label);
}

inline const char* findSep(const char* p) {
    if (!p) return nullptr;
    for (; *p; ++p) {
        if (*p == '/' || *p == '\\') return p;
    }
    return nullptr;
}

inline const char* getObjectName(void* obj) {
    void** vt = *reinterpret_cast<void***>(obj);
    return reinterpret_cast<FnObjGetName>(vt[0x18 / 4])(obj);
}

inline void* getNodeObject(NameTreeNode* n) {
    return reinterpret_cast<FnNodeGetObject>(n->vptr[0x0C / 4])(n);
}

inline bool isNodeContainer(NameTreeNode* n) {
    return reinterpret_cast<FnNodeIsContainer>(n->vptr[0x14 / 4])(n);
}

void rebuildIndex(NameTreeContainer* self, ContainerIndex& idx) {
    idx.clear();
    idx.dirty = false;
    for (NameTreeNode* cur = self->m_children; cur; cur = cur->next) {
        void* obj = getNodeObject(cur);
        if (obj) {
            const char* nm = getObjectName(obj);
            if (nm) {
                const std::string_view nameView(nm);
                idx.insertFirstWins(nameView, obj);
                idx.insertSortedAt(idx.sorted.size(), cur, nameView);
            }
        }
    }
}

ContainerIndex& getOrBuildIndex(NameTreeContainer* self) {
    auto it = g_containers.find(self);
    if (it == g_containers.end()) {
        auto res = g_containers.emplace(self, ContainerIndex{});
        rebuildIndex(self, res.first->second);
        return res.first->second;
    }
    if (it->second.dirty) {
        rebuildIndex(self, it->second);
    }
    return it->second;
}

PR_HOOK_ALIGN bool __fastcall hookInsert(NameTreeContainer* self, void* /*edx*/, void* sys, void* obj, const char* container) {
    if (!obj) return false;
    const char* name = getObjectName(obj);
    if (!name) return false;

    if (container && *container) {
        auto fnCreate = reinterpret_cast<FnNodeCreateContainer>(self->vptr[0x2C / 4]);
        NameTreeNode* sub = fnCreate(reinterpret_cast<NameTreeNode*>(self), sys, container);
        if (!sub) return false;
        auto fnIns = reinterpret_cast<FnNodeInsert>(sub->vptr[0x28 / 4]);
        return fnIns(sub, sys, obj, nullptr);
    }

    ContainerIndex& idx = getOrBuildIndex(self);
    const std::string_view nameView(name);

    // Match retail NameTreeContainer::insert (0x0083A5B0): keep leading sub-containers
    // at the front and insert object entries sorted ascending by unsigned strcmp (0x00737E80),
    // placing duplicates after existing equal-name entries.
    const size_t pos = idx.upperBound(nameView);
    NameTreeNode* prev = nullptr;
    NameTreeNode* cur = self->m_children;
    if (pos > 0u) {
        prev = static_cast<NameTreeNode*>(idx.sorted[pos - 1u].node);
        cur = prev->next;
    } else {
        while (cur && !getNodeObject(cur)) {
            prev = cur;
            cur = cur->next;
        }
    }

    auto* entry = static_cast<NameTreeObjectEntry*>(g_fnOpNew(sizeof(NameTreeObjectEntry)));
    if (!entry) return false;
    entry->vptr = reinterpret_cast<void**>(g_entryVptr);
    entry->next = cur;
    entry->m_object = obj;

    if (prev) {
        prev->next = reinterpret_cast<NameTreeNode*>(entry);
    } else {
        self->m_children = reinterpret_cast<NameTreeNode*>(entry);
    }

    idx.insertSortedAt(pos, entry, nameView);
    idx.insertFirstWins(nameView, obj);
    ++g_inserts;
    return true;
}

void* searchChildren(NameTreeContainer* self, void* sys, const char* path) {
    const char* sep = findSep(path);
    if (!sep) {
        ContainerIndex& idx = getOrBuildIndex(self);
        void* found = idx.find(std::string_view(path));
        if (found) {
            ++g_findHits;
            return found;
        }
        ++g_findMisses;
        return nullptr;
    }

    // Path contains a container separator: check leading sub-containers only
    for (NameTreeNode* cur = self->m_children; cur && !getNodeObject(cur); cur = cur->next) {
        if (isNodeContainer(cur)) {
            auto fnFind = reinterpret_cast<FnNodeFindObj>(cur->vptr[0x40 / 4]);
            void* found = fnFind(cur, sys, path);
            if (found) return found;
        }
    }
    ++g_findMisses;
    return nullptr;
}

PR_HOOK_ALIGN void* __fastcall hookFindObject(NameTreeContainer* self, void* /*edx*/, void* sys, const char* path) {
    if (!path) return nullptr;
    if (self->m_children) {
        if (!self->m_name) {
            void* obj = searchChildren(self, sys, path);
            if (obj) return obj;
        } else {
            const char* sep = findSep(path);
            if (sep) {
                size_t prefixLen = static_cast<size_t>(sep - path);
                if (std::strlen(self->m_name) == prefixLen &&
                    std::memcmp(self->m_name, path, prefixLen) == 0) {
                    void* obj = searchChildren(self, sys, sep + 1);
                    if (obj) return obj;
                }
            }
        }
    }
    if (self->next) {
        auto fnFind = reinterpret_cast<FnNodeFindObj>(self->next->vptr[0x40 / 4]);
        return fnFind(self->next, sys, path);
    }
    return nullptr;
}

PR_HOOK_ALIGN bool __fastcall hookEraseObject(NameTreeContainer* self, void* /*edx*/, void* sys, void* obj) {
    bool ok = g_origEraseObj(reinterpret_cast<NameTreeNode*>(self), sys, obj);
    if (ok) {
        auto it = g_containers.find(self);
        if (it != g_containers.end()) it->second.dirty = true;
    }
    return ok;
}

PR_HOOK_ALIGN bool __fastcall hookEraseNode(NameTreeContainer* self, void* /*edx*/, void* sys, NameTreeNode* target) {
    bool ok = g_origEraseNode(reinterpret_cast<NameTreeNode*>(self), sys, target);
    if (ok) {
        auto it = g_containers.find(self);
        if (it != g_containers.end()) it->second.dirty = true;
    }
    return ok;
}

PR_HOOK_ALIGN bool __fastcall hookContainerClose(NameTreeContainer* self, void* /*edx*/, void* sys) {
    g_containers.erase(self);
    return g_origContainerClose(reinterpret_cast<NameTreeNode*>(self), sys);
}

PR_HOOK_ALIGN bool __fastcall hookRootClose(NameTreeContainer* self, void* /*edx*/, void* sys) {
    g_containers.erase(self);
    return g_origRootClose(reinterpret_cast<NameTreeNode*>(self), sys);
}

PR_HOOK_ALIGN void* __fastcall hookContainerDtor(NameTreeContainer* self, void* /*edx*/, uint32_t flags) {
    g_containers.erase(self);
    return g_origContainerDtor(reinterpret_cast<NameTreeNode*>(self), flags);
}

PR_HOOK_ALIGN void* __fastcall hookRootDtor(NameTreeContainer* self, void* /*edx*/, uint32_t flags) {
    g_containers.erase(self);
    return g_origRootDtor(reinterpret_cast<NameTreeNode*>(self), flags);
}

PR_HOOK_ALIGN uint32_t __fastcall hookLoadTexture(void* self, void* /*edx*/, const char* name, bool menuPath) {
    if (name && *name) {
        char lowBuf[256];
        std::string heapKey;
        std::string_view keyView;
        const uint32_t hash32 = hashLowerAndCopy(name, lowBuf, sizeof(lowBuf), heapKey, keyView);

        size_t foundSlot = 0u;
        size_t insertSlot = 0u;
        bool hasPrepared = false;
        uint32_t savedGen = 0u;

        if (PerRef2TexCache* cache = g_texCache.find(self)) {
            if (cache->byName.findSlotHashed(keyView, hash32, foundSlot, insertSlot)) {
                ++g_texHits;
                return cache->byName.slots[foundSlot].value;
            }
            if (cache->byName.canInsertAtWithoutRehash(insertSlot)) {
                hasPrepared = true;
                savedGen = cache->byName.mutationGen;
            }
        }

        const uint32_t savedCloseGen = g_ref2CloseGen;
        const uint32_t h = g_origLoadTex(self, name, menuPath);
        ++g_texMisses;
        if (h != 0u && g_ref2CloseGen == savedCloseGen) {
            auto& cache = g_texCache.getOrCreate(self);
            if (hasPrepared && cache.byName.mutationGen == savedGen &&
                cache.byName.canInsertAtWithoutRehash(insertSlot)) {
                cache.insertAtPrepared(insertSlot, keyView, hash32, h);
            } else {
                cache.insertHashed(keyView, hash32, h);
            }
        }
        return h;
    }
    return g_origLoadTex(self, name, menuPath);
}

PR_HOOK_ALIGN void __fastcall hookReleaseTexture(void* self, void* /*edx*/, uint32_t handle) {
    g_texCache.eraseByHandle(self, handle);
    g_origReleaseTex(self, handle);
}

PR_HOOK_ALIGN bool __fastcall hookRef2Close(void* self, void* /*edx*/) {
    ++g_ref2CloseGen;
    g_cachedQuadDrawer = nullptr;
    g_texCache.eraseByRef2(self);
    return g_origRef2Close(self);
}

// ---------------------------------------------------------------------------
// H2: Cache QuadDrawer* across Ref2System::preRender / postRender
// ---------------------------------------------------------------------------
void* resolveQuadDrawer() {
    if (g_cachedQuadDrawer) {
        ++g_hudQuadCacheHit;
        return g_cachedQuadDrawer;
    }
    void* cm = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_ClassManager);
    if (!cm) return nullptr;

    auto ctorCStr = *reinterpret_cast<FnVc71StrCtorCStr*>(g_exeBase + proffsets::exe::kIat_Vc71Str_CtorCStr);
    auto dtorStr = *reinterpret_cast<FnVc71StrDtor*>(g_exeBase + proffsets::exe::kIat_Vc71Str_Dtor);
    if (!ctorCStr || !dtorStr) return nullptr;

    alignas(4) uint8_t strBuf[0x1C] = {};
    ctorCStr(strBuf, reinterpret_cast<const char*>(g_exeBase + proffsets::exe::kStr_QuadDrawer));
    void** cmVt = *reinterpret_cast<void***>(cm);
    void* qd = reinterpret_cast<FnClassMgrGet>(cmVt[0x48 / 4])(cm, strBuf);
    dtorStr(strBuf);
    g_cachedQuadDrawer = qd;
    return qd;
}

PR_HOOK_ALIGN void __fastcall hookRef2PreRender(void* self, void* /*edx*/) {
    if (g_fnPreRenderHelper1) g_fnPreRenderHelper1(self);
    if (g_fnPreRenderHelper2) g_fnPreRenderHelper2(self);

    const auto* base = reinterpret_cast<const uint8_t*>(self);
    void* mgr = *reinterpret_cast<void* const*>(base + 0x680);
    if (mgr) {
        void** mgrVt = *reinterpret_cast<void***>(mgr);
        void* arg = *reinterpret_cast<void* const*>(base + 0x678);
        reinterpret_cast<FnVoidOneArg>(mgrVt[0x44 / 4])(mgr, arg);
    }

    void* qd = resolveQuadDrawer();
    if (qd) {
        void** qdVt = *reinterpret_cast<void***>(qd);
        reinterpret_cast<FnVoidNoArg>(qdVt[0x14 / 4])(qd);
        reinterpret_cast<FnVoidNoArg>(qdVt[0x18 / 4])(qd);
    }
}

PR_HOOK_ALIGN void __fastcall hookRef2PostRender(void* self, void* /*edx*/) {
    void* qd = resolveQuadDrawer();
    if (qd) {
        void** qdVt = *reinterpret_cast<void***>(qd);
        reinterpret_cast<FnVoidNoArg>(qdVt[0x10 / 4])(qd);
        reinterpret_cast<FnVoidNoArg>(qdVt[0x1C / 4])(qd);
    }

    const auto* base = reinterpret_cast<const uint8_t*>(self);
    void* mgr = *reinterpret_cast<void* const*>(base + 0x680);
    if (mgr) {
        void** mgrVt = *reinterpret_cast<void***>(mgr);
        void* arg = *reinterpret_cast<void* const*>(base + 0x67C);
        reinterpret_cast<FnVoidOneArg>(mgrVt[0x44 / 4])(mgr, arg);
    }
}

// ---------------------------------------------------------------------------
// H3: Eliminate 4x/f std::string + std::map::find in BF2HudManager::update
// ---------------------------------------------------------------------------
template <size_t FieldOffset>
PR_HOOK_ALIGN uint8_t __cdecl fastGetHudBool() {
    void* layer = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_HudInfoLayer);
    if (!layer || *reinterpret_cast<void**>(layer) != g_vtHudInfoLayer) {
        return 0u;
    }
    ++g_hudBoolSkip;
    return *(reinterpret_cast<const uint8_t*>(layer) + FieldOffset);
}

// ---------------------------------------------------------------------------
// H4: Iterative SplitNode/Bf2SplitNode walker + inline CullNode/ShowCond fast skip
//     Tagged stack bit 0x1 = reload SplitNode::m_next (+0x04) AFTER m_child (+0x08) finishes,
//     matching retail SplitNode::paint / SplitNode::update if m_child mutates m_next.
// ---------------------------------------------------------------------------
PR_HOOK_ALIGN void __fastcall hookSplitNodeRender(void* self, void* /*edx*/,
                                    void* a0, void* a1, void* a2, void* a3, void* ctx) {
    uintptr_t stack[128];
    int top = 0;
    uint32_t rndCullSkip = 0;
    if (self) stack[top++] = reinterpret_cast<uintptr_t>(self);

    while (top > 0) {
        const uintptr_t raw = stack[--top];
        void* node = reinterpret_cast<void*>(raw & ~static_cast<uintptr_t>(1u));
        if (raw & 1u) {
            void* c1 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(node) + 0x04);
            if (c1) {
                if (top < 128) {
                    stack[top++] = reinterpret_cast<uintptr_t>(c1);
                } else {
                    void** c1Vt = *reinterpret_cast<void***>(c1);
                    reinterpret_cast<FnSplitRender>(c1Vt[0x54 / 4])(c1, a0, a1, a2, a3, ctx);
                }
            }
            continue;
        }
        void** vptr = *reinterpret_cast<void***>(node);

        if (vptr == g_vtBf2Split || vptr == g_vtSplit) {
            const auto* nb = reinterpret_cast<const uint8_t*>(node);
            void* c2 = *reinterpret_cast<void* const*>(nb + 0x08);
            if (!c2) {
                void* c1 = *reinterpret_cast<void* const*>(nb + 0x04);
                if (c1) stack[top++] = reinterpret_cast<uintptr_t>(c1);
                continue;
            }
            if (top + 2 > 128) {
                g_origSplitRender(node, a0, a1, a2, a3, ctx);
                continue;
            }
            // Push tagged parent so m_next (+0x04) is reloaded AFTER c2 (+0x08) completes.
            stack[top++] = reinterpret_cast<uintptr_t>(node) | 1u;
            stack[top++] = reinterpret_cast<uintptr_t>(c2);
        } else if (vptr == g_vtBf2Cull || vptr == g_vtCull) {
            const auto* nb = reinterpret_cast<const uint8_t*>(node);
            void* ch = *reinterpret_cast<void* const*>(nb + 0x04);
            float alpha = *reinterpret_cast<const float*>(nb + 0x14);
            if (!ch || alpha <= 0.0f) {
                ++rndCullSkip;
                continue;
            }
            if (alpha >= 1.0f && top < 128) {
                stack[top++] = reinterpret_cast<uintptr_t>(ch);
                continue;
            }
            reinterpret_cast<FnSplitRender>(vptr[0x54 / 4])(node, a0, a1, a2, a3, ctx);
        } else {
            reinterpret_cast<FnSplitRender>(vptr[0x54 / 4])(node, a0, a1, a2, a3, ctx);
        }
    }
    g_hudRndCullSkip += rndCullSkip;
}

PR_HOOK_ALIGN uint8_t __fastcall hookSplitNodeUpdate(void* self, void* /*edx*/,
                                       void* a0, void* a1, void* a2, float dt) {
    uintptr_t stack[128];
    int top = 0;
    uint32_t updCullSkip = 0;
    if (self) stack[top++] = reinterpret_cast<uintptr_t>(self);

    while (top > 0) {
        const uintptr_t raw = stack[--top];
        void* node = reinterpret_cast<void*>(raw & ~static_cast<uintptr_t>(1u));
        if (raw & 1u) {
            void* c1 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(node) + 0x04);
            if (c1) {
                if (top < 128) {
                    stack[top++] = reinterpret_cast<uintptr_t>(c1);
                } else {
                    void** c1Vt = *reinterpret_cast<void***>(c1);
                    if (!reinterpret_cast<FnSplitUpdate>(c1Vt[0x58 / 4])(c1, a0, a1, a2, dt)) {
                        g_hudUpdCullSkip += updCullSkip;
                        return 0u;
                    }
                }
            }
            continue;
        }
        void** vptr = *reinterpret_cast<void***>(node);

        if (vptr == g_vtBf2Split || vptr == g_vtSplit) {
            const auto* nb = reinterpret_cast<const uint8_t*>(node);
            void* c2 = *reinterpret_cast<void* const*>(nb + 0x08);
            if (!c2) {
                void* c1 = *reinterpret_cast<void* const*>(nb + 0x04);
                if (c1) stack[top++] = reinterpret_cast<uintptr_t>(c1);
                continue;
            }
            if (top + 2 > 128) {
                if (!g_origSplitUpdate(node, a0, a1, a2, dt)) {
                    g_hudUpdCullSkip += updCullSkip;
                    return 0u;
                }
                continue;
            }
            // Push tagged parent so m_next (+0x04) is reloaded AFTER c2 (+0x08) completes.
            stack[top++] = reinterpret_cast<uintptr_t>(node) | 1u;
            stack[top++] = reinterpret_cast<uintptr_t>(c2);
        } else if (vptr == g_vtBf2Cull || vptr == g_vtCull) {
            const auto* nb = reinterpret_cast<const uint8_t*>(node);
            void* ch = *reinterpret_cast<void* const*>(nb + 0x04);
            if (!ch) {
                ++updCullSkip;
                continue;
            }
            void* cond = *reinterpret_cast<void* const*>(nb + 0x08);
            const float alpha = *reinterpret_cast<const float*>(nb + 0x14);
            const bool isBf2 = (vptr == g_vtBf2Cull);
            const uint32_t prevVis = isBf2 ? *reinterpret_cast<const uint32_t*>(nb + 0x1C) : 0u;
            bool condKnown = false;
            bool condTrue = false;
            if (!cond) {
                condKnown = true;
                condTrue = true;
            } else if (*reinterpret_cast<void**>(cond) == g_vtShowCond) {
                const uint8_t* bp = *reinterpret_cast<const uint8_t* const*>(
                    reinterpret_cast<const uint8_t*>(cond) + 0x08);
                condKnown = true;
                condTrue = (bp && *bp == 1u);
            }
            if (condKnown) {
                if (!condTrue && alpha == 0.0f && prevVis == 0u) {
                    ++updCullSkip;
                    continue;
                }
                // Steady-state visible fast path: matches retail CullNode::update (0x00835ED0)
                // and Bf2CullNode::update (0x007CDFF0) with zero mutations or show/hide callbacks.
                if (condTrue && alpha == 1.0f && (!isBf2 || prevVis == 1u) && top < 128) {
                    stack[top++] = reinterpret_cast<uintptr_t>(ch);
                    continue;
                }
            }
            if (!reinterpret_cast<FnSplitUpdate>(vptr[0x58 / 4])(node, a0, a1, a2, dt)) {
                g_hudUpdCullSkip += updCullSkip;
                return 0u;
            }
        } else {
            if (!reinterpret_cast<FnSplitUpdate>(vptr[0x58 / 4])(node, a0, a1, a2, dt)) {
                g_hudUpdCullSkip += updCullSkip;
                return 0u;
            }
        }
    }
    g_hudUpdCullSkip += updCullSkip;
    return 1u;
}

} // namespace

bool installHudOptHooks(HMODULE exeMod, const Config& cfg, HudOptLogFn logFn) {
    if (!exeMod || (!cfg.optFastHudInit && !cfg.optFastHudRender)) return false;

    g_exeBase = reinterpret_cast<uintptr_t>(exeMod);

    int ok = 0;
    int texOk = 0;
    bool closeHooked = false;

    if (patchSlotExpected(reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtableSlot_Ref2_Close),
                          reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_Close),
                          reinterpret_cast<void*>(&hookRef2Close),
                          reinterpret_cast<void**>(&g_origRef2Close),
                          logFn, "Ref2::close")) {
        closeHooked = true;
        ++texOk;
    }

    if (cfg.optFastHudInit) {
        g_entryVptr = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_NameTreeObjEntry);
        g_fnOpNew = reinterpret_cast<FnOpNew>(g_exeBase + proffsets::exe::kFn_MemeOpNew);

        void** vtCont = reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtable_NameTreeContainer);
        void** vtRoot = reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtable_NameTreeRoot);

        void* expContDtor  = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTreeContainer_Dtor);
        void* expRootDtor  = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTreeRoot_Dtor);
        void* expInsert    = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTree_Insert);
        void* expEraseObj  = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTree_EraseObject);
        void* expEraseNode = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTree_EraseNode);
        void* expContClose = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTreeContainer_Close);
        void* expRootClose = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTreeRoot_Close);
        void* expFindObj   = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_NameTree_FindObject);

        if (patchSlotExpected(&vtCont[0],  expContDtor,  reinterpret_cast<void*>(&hookContainerDtor),  reinterpret_cast<void**>(&g_origContainerDtor), logFn, "NameTreeCont::dtor")) ++ok;
        if (patchSlotExpected(&vtCont[10], expInsert,    reinterpret_cast<void*>(&hookInsert),         reinterpret_cast<void**>(&g_origInsert), logFn, "NameTreeCont::insert")) ++ok;
        if (patchSlotExpected(&vtCont[12], expEraseObj,  reinterpret_cast<void*>(&hookEraseObject),    reinterpret_cast<void**>(&g_origEraseObj), logFn, "NameTreeCont::eraseObj")) ++ok;
        if (patchSlotExpected(&vtCont[13], expEraseNode, reinterpret_cast<void*>(&hookEraseNode),      reinterpret_cast<void**>(&g_origEraseNode), logFn, "NameTreeCont::eraseNode")) ++ok;
        if (patchSlotExpected(&vtCont[15], expContClose, reinterpret_cast<void*>(&hookContainerClose), reinterpret_cast<void**>(&g_origContainerClose), logFn, "NameTreeCont::close")) ++ok;
        if (patchSlotExpected(&vtCont[16], expFindObj,   reinterpret_cast<void*>(&hookFindObject),     reinterpret_cast<void**>(&g_origFindObj), logFn, "NameTreeCont::findObj")) ++ok;

        void* dummy = nullptr;
        if (patchSlotExpected(&vtRoot[0],  expRootDtor,  reinterpret_cast<void*>(&hookRootDtor),    reinterpret_cast<void**>(&g_origRootDtor), logFn, "NameTreeRoot::dtor")) ++ok;
        if (patchSlotExpected(&vtRoot[10], expInsert,    reinterpret_cast<void*>(&hookInsert),      &dummy, logFn, "NameTreeRoot::insert")) ++ok;
        if (patchSlotExpected(&vtRoot[12], expEraseObj,  reinterpret_cast<void*>(&hookEraseObject), &dummy, logFn, "NameTreeRoot::eraseObj")) ++ok;
        if (patchSlotExpected(&vtRoot[13], expEraseNode, reinterpret_cast<void*>(&hookEraseNode),   &dummy, logFn, "NameTreeRoot::eraseNode")) ++ok;
        if (patchSlotExpected(&vtRoot[15], expRootClose, reinterpret_cast<void*>(&hookRootClose),   reinterpret_cast<void**>(&g_origRootClose), logFn, "NameTreeRoot::close")) ++ok;
        if (patchSlotExpected(&vtRoot[16], expFindObj,   reinterpret_cast<void*>(&hookFindObject),  &dummy, logFn, "NameTreeRoot::findObj")) ++ok;

        if (patchSlotExpected(reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtableSlot_Ref2_LoadTex),
                              reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_LoadTex),
                              reinterpret_cast<void*>(&hookLoadTexture),
                              reinterpret_cast<void**>(&g_origLoadTex),
                              logFn, "Ref2::loadTex")) ++texOk;
        if (patchSlotExpected(reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtableSlot_Ref2_ReleaseTex),
                              reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_ReleaseTex),
                              reinterpret_cast<void*>(&hookReleaseTexture),
                              reinterpret_cast<void**>(&g_origReleaseTex),
                              logFn, "Ref2::releaseTex")) ++texOk;

        g_l8Installed = (ok == 12);
        if (logFn) {
            logFn("L8 fast_hud_init installed: NameTree=%d/12 Ref2Tex=%d/3", ok, texOk);
        }
    }

    if (cfg.optFastHudRender) {
        auto* vtRef2 = reinterpret_cast<uint8_t*>(g_exeBase + proffsets::exe::kVtable_Ref2System);
        g_fnPreRenderHelper1 = reinterpret_cast<FnRef2Helper>(g_exeBase + proffsets::exe::kFn_Ref2_PreRenderHelper1);
        g_fnPreRenderHelper2 = reinterpret_cast<FnRef2Helper>(g_exeBase + proffsets::exe::kFn_Ref2_PreRenderHelper2);

        // H2: Ref2System::preRender / postRender QuadDrawer* cache
        int h2Ok = 0;
        if (closeHooked) {
            if (patchSlotExpected(reinterpret_cast<void**>(vtRef2 + 0xB0),
                                  reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_PreRender),
                                  reinterpret_cast<void*>(&hookRef2PreRender),
                                  reinterpret_cast<void**>(&g_origRef2PreRender),
                                  logFn, "Ref2::preRender")) ++h2Ok;
            if (patchSlotExpected(reinterpret_cast<void**>(vtRef2 + 0xB4),
                                  reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_PostRender),
                                  reinterpret_cast<void*>(&hookRef2PostRender),
                                  reinterpret_cast<void**>(&g_origRef2PostRender),
                                  logFn, "Ref2::postRender")) ++h2Ok;
        }

        // H3: 4x/f HudVariables::getBool direct field reads
        g_vtHudInfoLayer = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_HudInfoLayer);
        static const uint8_t kH3Site1[33] = {
            0x8b, 0x86, 0x04, 0x01, 0x00, 0x00, 0x8b, 0x18, 0x83, 0xec, 0x1c, 0x8b, 0xcc,
            0x68, 0xf8, 0xf3, 0x89, 0x00, 0xff, 0x15, 0x6c, 0xf4, 0x87, 0x00, 0x8b, 0x8e,
            0x04, 0x01, 0x00, 0x00, 0xff, 0x53, 0x10
        };
        static const uint8_t kH3Site2[33] = {
            0x8b, 0x96, 0x04, 0x01, 0x00, 0x00, 0x8b, 0x1a, 0x83, 0xec, 0x1c, 0x8b, 0xcc,
            0x68, 0xd0, 0xf3, 0x89, 0x00, 0xff, 0x15, 0x6c, 0xf4, 0x87, 0x00, 0x8b, 0x8e,
            0x04, 0x01, 0x00, 0x00, 0xff, 0x53, 0x10
        };
        static const uint8_t kH3Site3[33] = {
            0x8b, 0x8e, 0x04, 0x01, 0x00, 0x00, 0x8b, 0x19, 0x83, 0xec, 0x1c, 0x8b, 0xcc,
            0x68, 0xac, 0xf3, 0x89, 0x00, 0xff, 0x15, 0x6c, 0xf4, 0x87, 0x00, 0x8b, 0x8e,
            0x04, 0x01, 0x00, 0x00, 0xff, 0x53, 0x10
        };
        static const uint8_t kH3Site4[33] = {
            0x8b, 0x8e, 0x04, 0x01, 0x00, 0x00, 0x8b, 0x39, 0x83, 0xec, 0x1c, 0x8b, 0xcc,
            0x68, 0xac, 0xf3, 0x89, 0x00, 0xff, 0x15, 0x6c, 0xf4, 0x87, 0x00, 0x8b, 0x8e,
            0x04, 0x01, 0x00, 0x00, 0xff, 0x57, 0x10
        };

        int h3Ok = 0;
        if (patchBytesToCall(reinterpret_cast<uint8_t*>(g_exeBase + proffsets::exe::kPatch_HudMgr_BoolSite1),
                             kH3Site1, sizeof(kH3Site1),
                             reinterpret_cast<const void*>(&fastGetHudBool<0x1B7>),
                             logFn, "HudMgr::boolSite1")) ++h3Ok;
        if (patchBytesToCall(reinterpret_cast<uint8_t*>(g_exeBase + proffsets::exe::kPatch_HudMgr_BoolSite2),
                             kH3Site2, sizeof(kH3Site2),
                             reinterpret_cast<const void*>(&fastGetHudBool<0x1B8>),
                             logFn, "HudMgr::boolSite2")) ++h3Ok;
        if (patchBytesToCall(reinterpret_cast<uint8_t*>(g_exeBase + proffsets::exe::kPatch_HudMgr_BoolSite3),
                             kH3Site3, sizeof(kH3Site3),
                             reinterpret_cast<const void*>(&fastGetHudBool<0x1C4>),
                             logFn, "HudMgr::boolSite3")) ++h3Ok;
        if (patchBytesToCall(reinterpret_cast<uint8_t*>(g_exeBase + proffsets::exe::kPatch_HudMgr_BoolSite4),
                             kH3Site4, sizeof(kH3Site4),
                             reinterpret_cast<const void*>(&fastGetHudBool<0x1C4>),
                             logFn, "HudMgr::boolSite4")) ++h3Ok;

        // H4: Iterative Bf2SplitNode/SplitNode walker + inline CullNode/ShowCond fast skip
        g_vtBf2Split = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_Bf2SplitNode);
        g_vtSplit = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_SplitNode);
        g_vtBf2Cull = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_Bf2CullNode);
        g_vtCull = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_CullNode);
        g_vtShowCond = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kVtable_ShowCond);

        auto* vtBf2SplitB = reinterpret_cast<uint8_t*>(g_vtBf2Split);
        auto* vtSplitB = reinterpret_cast<uint8_t*>(g_vtSplit);
        void* dummy = nullptr;

        int h4Ok = 0;
        void* expSplitRender = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_SplitNode_Render);
        void* expSplitUpdate = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_SplitNode_Update);
        if (patchSlotExpected(reinterpret_cast<void**>(vtBf2SplitB + 0x54), expSplitRender,
                              reinterpret_cast<void*>(&hookSplitNodeRender),
                              reinterpret_cast<void**>(&g_origSplitRender),
                              logFn, "Bf2SplitNode::render")) ++h4Ok;
        if (patchSlotExpected(reinterpret_cast<void**>(vtBf2SplitB + 0x58), expSplitUpdate,
                              reinterpret_cast<void*>(&hookSplitNodeUpdate),
                              reinterpret_cast<void**>(&g_origSplitUpdate),
                              logFn, "Bf2SplitNode::update")) ++h4Ok;
        if (patchSlotExpected(reinterpret_cast<void**>(vtSplitB + 0x54), expSplitRender,
                              reinterpret_cast<void*>(&hookSplitNodeRender), &dummy,
                              logFn, "SplitNode::render")) ++h4Ok;
        if (patchSlotExpected(reinterpret_cast<void**>(vtSplitB + 0x58), expSplitUpdate,
                              reinterpret_cast<void*>(&hookSplitNodeUpdate), &dummy,
                              logFn, "SplitNode::update")) ++h4Ok;

        g_hInstalled = (h2Ok > 0 || h3Ok > 0 || h4Ok > 0);
        if (logFn) {
            logFn("hud_render installed: H2=%d/2(close=%d) H3=%d/4 H4=%d/4",
                  h2Ok, closeHooked ? 1 : 0, h3Ok, h4Ok);
        }
    }

    g_installed = g_l8Installed || g_hInstalled;
    return g_installed;
}

void resetHudOptCaches() {
    ++g_ref2CloseGen;
    g_cachedQuadDrawer = nullptr;
    g_containers.clear();
    g_texCache.clear();
}

void logHudOptStats(HudOptLogFn logFn) {
    if (!logFn || !g_installed) return;
    if (g_l8Installed) {
        logFn("L8 fast_hud_init stats: inserts=%llu find(hits=%llu misses=%llu) ref2Tex(hits=%llu misses=%llu)",
              static_cast<unsigned long long>(g_inserts),
              static_cast<unsigned long long>(g_findHits),
              static_cast<unsigned long long>(g_findMisses),
              static_cast<unsigned long long>(g_texHits),
              static_cast<unsigned long long>(g_texMisses));
    }
    if (g_hInstalled) {
        logFn("hud_render: quadHit=%llu boolSkip=%llu updCullSkip=%llu rndCullSkip=%llu",
              static_cast<unsigned long long>(g_hudQuadCacheHit),
              static_cast<unsigned long long>(g_hudBoolSkip),
              static_cast<unsigned long long>(g_hudUpdCullSkip),
              static_cast<unsigned long long>(g_hudRndCullSkip));
    }
}

} // namespace propti
