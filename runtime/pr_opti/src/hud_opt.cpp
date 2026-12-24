#include "hud_opt.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>

#include "pr_offsets.h"

namespace propti {

namespace {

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
using FnRef2PreUpdate = uint8_t(__thiscall*)(void* sys, float dt);
using FnRef2Helper = void(__thiscall*)(void* sys);
using FnVoidNoArg = void(__thiscall*)(void* obj);
using FnVoidOneArg = void(__thiscall*)(void* obj, void* arg);
using FnClassMgrGet = void*(__thiscall*)(void* cm, void* strObj);
using FnVc71StrCtorCStr = void*(__thiscall*)(void* strObj, const char* cstr);
using FnVc71StrDtor = void(__thiscall*)(void* strObj);
using FnSplitRender = void(__thiscall*)(void* self, void* a0, void* a1, void* a2, void* a3, void* ctx);
using FnSplitUpdate = uint8_t(__thiscall*)(void* self, void* a0, void* a1, void* a2, float dt);

struct ContainerIndex {
    std::unordered_map<std::string, void*> objects;
    bool dirty = false;
};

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

// Wave 8C H1-H4 state
FnRef2PreRender g_origRef2PreRender = nullptr;
FnRef2PostRender g_origRef2PostRender = nullptr;
FnRef2PreUpdate g_origRef2PreUpdate = nullptr;
FnRef2Helper g_fnPreRenderHelper1 = nullptr;
FnRef2Helper g_fnPreRenderHelper2 = nullptr;
void* g_cachedQuadDrawer = nullptr;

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
std::unordered_map<void*, std::unordered_map<std::string, uint32_t>> g_texCache;

std::atomic<uint64_t> g_inserts{0};
std::atomic<uint64_t> g_findHits{0};
std::atomic<uint64_t> g_findMisses{0};
std::atomic<uint64_t> g_texHits{0};
std::atomic<uint64_t> g_texMisses{0};

uint64_t g_hudPreUpdSkip = 0;
uint64_t g_hudQuadCacheHit = 0;
uint64_t g_hudBoolSkip = 0;
uint64_t g_hudUpdCullSkip = 0;
uint64_t g_hudUpdCullFast = 0;
uint64_t g_hudRndCullSkip = 0;

bool isReadable(const void* ptr, size_t len) {
    if (!ptr) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (p + len) <= end;
}

bool patchSlot(void** slot, void* replacement, void** outOrig) {
    if (!slot || !isReadable(slot, sizeof(void*))) return false;
    if (outOrig) *outOrig = *slot;
    DWORD oldProt = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
    *slot = replacement;
    VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
    return true;
}

bool patchSlotExpected(void** slot, void* expected, void* replacement, void** outOrig) {
    if (!slot || !isReadable(slot, sizeof(void*))) return false;
    if (*slot != expected) return false;
    return patchSlot(slot, replacement, outOrig);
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
    idx.objects.clear();
    idx.dirty = false;
    for (NameTreeNode* cur = self->m_children; cur; cur = cur->next) {
        void* obj = getNodeObject(cur);
        if (obj) {
            const char* nm = getObjectName(obj);
            if (nm) idx.objects.emplace(std::string(nm), obj);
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

bool __fastcall hookInsert(NameTreeContainer* self, void* /*edx*/, void* sys, void* obj, const char* container) {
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

    // Keep sub-containers at the front of m_children (matches createContainer invariant),
    // then prepend the new NameTreeObjectEntry in O(1).
    NameTreeNode* prev = nullptr;
    NameTreeNode* cur = self->m_children;
    while (cur && !getNodeObject(cur)) {
        prev = cur;
        cur = cur->next;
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

    idx.objects[std::string(name)] = obj;
    g_inserts.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void* searchChildren(NameTreeContainer* self, void* sys, const char* path) {
    const char* sep = findSep(path);
    if (!sep) {
        ContainerIndex& idx = getOrBuildIndex(self);
        auto it = idx.objects.find(path);
        if (it != idx.objects.end()) {
            g_findHits.fetch_add(1, std::memory_order_relaxed);
            return it->second;
        }
        g_findMisses.fetch_add(1, std::memory_order_relaxed);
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
    g_findMisses.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
}

void* __fastcall hookFindObject(NameTreeContainer* self, void* /*edx*/, void* sys, const char* path) {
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

bool __fastcall hookEraseObject(NameTreeContainer* self, void* /*edx*/, void* sys, void* obj) {
    bool ok = g_origEraseObj(reinterpret_cast<NameTreeNode*>(self), sys, obj);
    if (ok) {
        auto it = g_containers.find(self);
        if (it != g_containers.end()) it->second.dirty = true;
    }
    return ok;
}

bool __fastcall hookEraseNode(NameTreeContainer* self, void* /*edx*/, void* sys, NameTreeNode* target) {
    bool ok = g_origEraseNode(reinterpret_cast<NameTreeNode*>(self), sys, target);
    if (ok) {
        auto it = g_containers.find(self);
        if (it != g_containers.end()) it->second.dirty = true;
    }
    return ok;
}

bool __fastcall hookContainerClose(NameTreeContainer* self, void* /*edx*/, void* sys) {
    g_containers.erase(self);
    return g_origContainerClose(reinterpret_cast<NameTreeNode*>(self), sys);
}

bool __fastcall hookRootClose(NameTreeContainer* self, void* /*edx*/, void* sys) {
    g_containers.erase(self);
    return g_origRootClose(reinterpret_cast<NameTreeNode*>(self), sys);
}

void* __fastcall hookContainerDtor(NameTreeContainer* self, void* /*edx*/, uint32_t flags) {
    g_containers.erase(self);
    return g_origContainerDtor(reinterpret_cast<NameTreeNode*>(self), flags);
}

void* __fastcall hookRootDtor(NameTreeContainer* self, void* /*edx*/, uint32_t flags) {
    g_containers.erase(self);
    return g_origRootDtor(reinterpret_cast<NameTreeNode*>(self), flags);
}

std::string toLowerKey(const char* s) {
    std::string out;
    if (!s) return out;
    out.reserve(std::strlen(s));
    for (; *s; ++s) {
        unsigned char c = static_cast<unsigned char>(*s);
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        out.push_back(static_cast<char>(c));
    }
    return out;
}

uint32_t __fastcall hookLoadTexture(void* self, void* /*edx*/, const char* name, bool menuPath) {
    if (name && *name) {
        std::string key = toLowerKey(name);
        auto& map = g_texCache[self];
        auto it = map.find(key);
        if (it != map.end()) {
            g_texHits.fetch_add(1, std::memory_order_relaxed);
            return it->second;
        }
        uint32_t h = g_origLoadTex(self, name, menuPath);
        g_texMisses.fetch_add(1, std::memory_order_relaxed);
        if (h != 0) map.emplace(std::move(key), h);
        return h;
    }
    return g_origLoadTex(self, name, menuPath);
}

void __fastcall hookReleaseTexture(void* self, void* /*edx*/, uint32_t handle) {
    auto sit = g_texCache.find(self);
    if (sit != g_texCache.end()) {
        for (auto it = sit->second.begin(); it != sit->second.end(); ) {
            if (it->second == handle) {
                it = sit->second.erase(it);
            } else {
                ++it;
            }
        }
    }
    g_origReleaseTex(self, handle);
}

bool __fastcall hookRef2Close(void* self, void* /*edx*/) {
    g_cachedQuadDrawer = nullptr;
    g_texCache.erase(self);
    return g_origRef2Close(self);
}

// ---------------------------------------------------------------------------
// H1: Ref2System::preUpdate idle-controller skip
// ---------------------------------------------------------------------------
uint8_t __fastcall hookRef2PreUpdate(void* self, void* /*edx*/, float dt) {
    static constexpr uint32_t kActiveMask = 0xF60381F8u;
    static constexpr size_t kTimerIdx[15] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 12, 13, 14, 15};

    const auto* base = reinterpret_cast<const uint8_t*>(self);
    for (size_t i = 0; i < 4; ++i) {
        const uint8_t* inp = base + 0x70 + i * 0x140;
        if ((*reinterpret_cast<const uint32_t*>(inp + 0x128) & kActiveMask) != 0u) {
            return g_origRef2PreUpdate(self, dt);
        }
        const auto* t = reinterpret_cast<const uint32_t*>(base + 0x570 + i * 0x40);
        for (size_t k : kTimerIdx) {
            if ((t[k] & 0x7FFFFFFFu) != 0u) {
                return g_origRef2PreUpdate(self, dt);
            }
        }
    }
    ++g_hudPreUpdSkip;
    return 1u;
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

void __fastcall hookRef2PreRender(void* self, void* /*edx*/) {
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

void __fastcall hookRef2PostRender(void* self, void* /*edx*/) {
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
uint8_t __cdecl fastGetHudBool() {
    void* layer = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_HudInfoLayer);
    if (!layer || *reinterpret_cast<void**>(layer) != g_vtHudInfoLayer) {
        return 0u;
    }
    ++g_hudBoolSkip;
    return *(reinterpret_cast<const uint8_t*>(layer) + FieldOffset);
}

bool patchCall33(uintptr_t siteAddr, const uint8_t* expected, void* target) {
    auto* site = reinterpret_cast<uint8_t*>(siteAddr);
    if (!isReadable(site, 33)) return false;
    if (std::memcmp(site, expected, 33) != 0) return false;

    DWORD oldProt = 0;
    if (!VirtualProtect(site, 33, PAGE_EXECUTE_READWRITE, &oldProt)) return false;

    site[0] = 0xE8;
    int32_t rel = static_cast<int32_t>(
        reinterpret_cast<intptr_t>(target) - static_cast<intptr_t>(siteAddr + 5));
    std::memcpy(site + 1, &rel, sizeof(rel));
    std::memset(site + 5, 0x90, 28);

    VirtualProtect(site, 33, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), site, 33);
    return true;
}

// ---------------------------------------------------------------------------
// H4: Iterative SplitNode/Bf2SplitNode walker + inline CullNode/ShowCond fast skip
// ---------------------------------------------------------------------------
void __fastcall hookSplitNodeRender(void* self, void* /*edx*/,
                                    void* a0, void* a1, void* a2, void* a3, void* ctx) {
    void* stack[128];
    int top = 0;
    uint32_t rndCullSkip = 0;
    if (self) stack[top++] = self;

    while (top > 0) {
        void* node = stack[--top];
        void** vptr = *reinterpret_cast<void***>(node);

        if (vptr == g_vtBf2Split || vptr == g_vtSplit) {
            void* c1 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(node) + 0x04);
            void* c2 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(node) + 0x08);
            if (top + 2 > 128) {
                g_origSplitRender(node, a0, a1, a2, a3, ctx);
                continue;
            }
            // Push c1 first, then c2 so c2 pops and visits first (matches SplitNode::render 0x008358F0).
            if (c1) stack[top++] = c1;
            if (c2) stack[top++] = c2;
        } else if (vptr == g_vtBf2Cull || vptr == g_vtCull) {
            const auto* nb = reinterpret_cast<const uint8_t*>(node);
            void* ch = *reinterpret_cast<void* const*>(nb + 0x04);
            float alpha = *reinterpret_cast<const float*>(nb + 0x14);
            if (!ch || alpha <= 0.0f) {
                ++rndCullSkip;
                continue;
            }
            if (alpha >= 1.0f && top < 128) {
                stack[top++] = ch;
                continue;
            }
            reinterpret_cast<FnSplitRender>(vptr[0x54 / 4])(node, a0, a1, a2, a3, ctx);
        } else {
            reinterpret_cast<FnSplitRender>(vptr[0x54 / 4])(node, a0, a1, a2, a3, ctx);
        }
    }
    g_hudRndCullSkip += rndCullSkip;
}

uint8_t __fastcall hookSplitNodeUpdate(void* self, void* /*edx*/,
                                       void* a0, void* a1, void* a2, float dt) {
    void* stack[128];
    int top = 0;
    uint32_t updCullSkip = 0;
    uint32_t updCullFast = 0;
    if (self) stack[top++] = self;

    while (top > 0) {
        void* node = stack[--top];
        void** vptr = *reinterpret_cast<void***>(node);

        if (vptr == g_vtBf2Split || vptr == g_vtSplit) {
            void* c1 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(node) + 0x04);
            void* c2 = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(node) + 0x08);
            if (top + 2 > 128) {
                if (!g_origSplitUpdate(node, a0, a1, a2, dt)) {
                    g_hudUpdCullSkip += updCullSkip;
                    g_hudUpdCullFast += updCullFast;
                    return 0u;
                }
                continue;
            }
            // Push c1 first, then c2 so c2 pops and visits first (matches SplitNode::update 0x00835940).
            if (c1) stack[top++] = c1;
            if (c2) stack[top++] = c2;
        } else if (vptr == g_vtBf2Cull || vptr == g_vtCull) {
            const auto* nb = reinterpret_cast<const uint8_t*>(node);
            void* ch = *reinterpret_cast<void* const*>(nb + 0x04);
            if (!ch) {
                ++updCullSkip;
                continue;
            }
            void* cond = *reinterpret_cast<void* const*>(nb + 0x08);
            float alpha = *reinterpret_cast<const float*>(nb + 0x14);
            if (cond && *reinterpret_cast<void**>(cond) == g_vtShowCond) {
                const uint8_t* bp = *reinterpret_cast<const uint8_t* const*>(
                    reinterpret_cast<const uint8_t*>(cond) + 0x08);
                bool condTrue = (bp && *bp == 1u);
                bool isBf2 = (vptr == g_vtBf2Cull);
                uint32_t prevVis = isBf2 ? *reinterpret_cast<const uint32_t*>(nb + 0x1C) : 0u;
                if (!condTrue && alpha == 0.0f && prevVis == 0u) {
                    ++updCullSkip;
                    continue;
                }
                if (condTrue && alpha == 1.0f && (!isBf2 || prevVis == 1u) && top < 128) {
                    stack[top++] = ch;
                    ++updCullFast;
                    continue;
                }
            }
            if (!reinterpret_cast<FnSplitUpdate>(vptr[0x58 / 4])(node, a0, a1, a2, dt)) {
                g_hudUpdCullSkip += updCullSkip;
                g_hudUpdCullFast += updCullFast;
                return 0u;
            }
        } else {
            if (!reinterpret_cast<FnSplitUpdate>(vptr[0x58 / 4])(node, a0, a1, a2, dt)) {
                g_hudUpdCullSkip += updCullSkip;
                g_hudUpdCullFast += updCullFast;
                return 0u;
            }
        }
    }
    g_hudUpdCullSkip += updCullSkip;
    g_hudUpdCullFast += updCullFast;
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
                          reinterpret_cast<void**>(&g_origRef2Close))) {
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

        if (patchSlotExpected(&vtCont[0],  expContDtor,  reinterpret_cast<void*>(&hookContainerDtor),  reinterpret_cast<void**>(&g_origContainerDtor))) ++ok;
        if (patchSlotExpected(&vtCont[10], expInsert,    reinterpret_cast<void*>(&hookInsert),         reinterpret_cast<void**>(&g_origInsert))) ++ok;
        if (patchSlotExpected(&vtCont[12], expEraseObj,  reinterpret_cast<void*>(&hookEraseObject),    reinterpret_cast<void**>(&g_origEraseObj))) ++ok;
        if (patchSlotExpected(&vtCont[13], expEraseNode, reinterpret_cast<void*>(&hookEraseNode),      reinterpret_cast<void**>(&g_origEraseNode))) ++ok;
        if (patchSlotExpected(&vtCont[15], expContClose, reinterpret_cast<void*>(&hookContainerClose), reinterpret_cast<void**>(&g_origContainerClose))) ++ok;
        if (patchSlotExpected(&vtCont[16], expFindObj,   reinterpret_cast<void*>(&hookFindObject),     reinterpret_cast<void**>(&g_origFindObj))) ++ok;

        void* dummy = nullptr;
        if (patchSlotExpected(&vtRoot[0],  expRootDtor,  reinterpret_cast<void*>(&hookRootDtor),  reinterpret_cast<void**>(&g_origRootDtor))) ++ok;
        if (patchSlotExpected(&vtRoot[10], expInsert,    reinterpret_cast<void*>(&hookInsert),    &dummy)) ++ok;
        if (patchSlotExpected(&vtRoot[12], expEraseObj,  reinterpret_cast<void*>(&hookEraseObject), &dummy)) ++ok;
        if (patchSlotExpected(&vtRoot[13], expEraseNode, reinterpret_cast<void*>(&hookEraseNode), &dummy)) ++ok;
        if (patchSlotExpected(&vtRoot[15], expRootClose, reinterpret_cast<void*>(&hookRootClose), reinterpret_cast<void**>(&g_origRootClose))) ++ok;
        if (patchSlotExpected(&vtRoot[16], expFindObj,   reinterpret_cast<void*>(&hookFindObject), &dummy)) ++ok;

        if (patchSlotExpected(reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtableSlot_Ref2_LoadTex),
                              reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_LoadTex),
                              reinterpret_cast<void*>(&hookLoadTexture),
                              reinterpret_cast<void**>(&g_origLoadTex))) ++texOk;
        if (patchSlotExpected(reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtableSlot_Ref2_ReleaseTex),
                              reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_ReleaseTex),
                              reinterpret_cast<void*>(&hookReleaseTexture),
                              reinterpret_cast<void**>(&g_origReleaseTex))) ++texOk;

        g_l8Installed = (ok == 12);
        if (logFn) {
            logFn("L8 fast_hud_init installed: NameTree=%d/12 Ref2Tex=%d/3", ok, texOk);
        }
    }

    if (cfg.optFastHudRender) {
        auto* vtRef2 = reinterpret_cast<uint8_t*>(g_exeBase + proffsets::exe::kVtable_Ref2System);
        g_fnPreRenderHelper1 = reinterpret_cast<FnRef2Helper>(g_exeBase + proffsets::exe::kFn_Ref2_PreRenderHelper1);
        g_fnPreRenderHelper2 = reinterpret_cast<FnRef2Helper>(g_exeBase + proffsets::exe::kFn_Ref2_PreRenderHelper2);

        // H1: Ref2System::preUpdate idle-controller skip (guard against future PR hooks)
        int h1Ok = 0;
        if (patchSlotExpected(reinterpret_cast<void**>(vtRef2 + 0xB8),
                              reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_PreUpdate),
                              reinterpret_cast<void*>(&hookRef2PreUpdate),
                              reinterpret_cast<void**>(&g_origRef2PreUpdate))) ++h1Ok;

        // H2: Ref2System::preRender / postRender QuadDrawer* cache
        int h2Ok = 0;
        if (closeHooked) {
            if (patchSlotExpected(reinterpret_cast<void**>(vtRef2 + 0xB0),
                                  reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_PreRender),
                                  reinterpret_cast<void*>(&hookRef2PreRender),
                                  reinterpret_cast<void**>(&g_origRef2PreRender))) ++h2Ok;
            if (patchSlotExpected(reinterpret_cast<void**>(vtRef2 + 0xB4),
                                  reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_PostRender),
                                  reinterpret_cast<void*>(&hookRef2PostRender),
                                  reinterpret_cast<void**>(&g_origRef2PostRender))) ++h2Ok;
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
        if (patchCall33(g_exeBase + proffsets::exe::kPatch_HudMgr_BoolSite1, kH3Site1,
                        reinterpret_cast<void*>(&fastGetHudBool<0x1B7>))) ++h3Ok;
        if (patchCall33(g_exeBase + proffsets::exe::kPatch_HudMgr_BoolSite2, kH3Site2,
                        reinterpret_cast<void*>(&fastGetHudBool<0x1B8>))) ++h3Ok;
        if (patchCall33(g_exeBase + proffsets::exe::kPatch_HudMgr_BoolSite3, kH3Site3,
                        reinterpret_cast<void*>(&fastGetHudBool<0x1C4>))) ++h3Ok;
        if (patchCall33(g_exeBase + proffsets::exe::kPatch_HudMgr_BoolSite4, kH3Site4,
                        reinterpret_cast<void*>(&fastGetHudBool<0x1C4>))) ++h3Ok;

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
                              reinterpret_cast<void**>(&g_origSplitRender))) ++h4Ok;
        if (patchSlotExpected(reinterpret_cast<void**>(vtBf2SplitB + 0x58), expSplitUpdate,
                              reinterpret_cast<void*>(&hookSplitNodeUpdate),
                              reinterpret_cast<void**>(&g_origSplitUpdate))) ++h4Ok;
        if (patchSlotExpected(reinterpret_cast<void**>(vtSplitB + 0x54), expSplitRender,
                              reinterpret_cast<void*>(&hookSplitNodeRender), &dummy)) ++h4Ok;
        if (patchSlotExpected(reinterpret_cast<void**>(vtSplitB + 0x58), expSplitUpdate,
                              reinterpret_cast<void*>(&hookSplitNodeUpdate), &dummy)) ++h4Ok;

        g_hInstalled = (h1Ok > 0 || h2Ok > 0 || h3Ok > 0 || h4Ok > 0);
        if (logFn) {
            logFn("hud_render installed: H1=%d/1 H2=%d/2(close=%d) H3=%d/4 H4=%d/4",
                  h1Ok, h2Ok, closeHooked ? 1 : 0, h3Ok, h4Ok);
        }
    }

    g_installed = g_l8Installed || g_hInstalled;
    return g_installed;
}

void logHudOptStats(HudOptLogFn logFn) {
    if (!logFn || !g_installed) return;
    if (g_l8Installed) {
        logFn("L8 fast_hud_init stats: inserts=%llu find(hits=%llu misses=%llu) ref2Tex(hits=%llu misses=%llu)",
              static_cast<unsigned long long>(g_inserts.load()),
              static_cast<unsigned long long>(g_findHits.load()),
              static_cast<unsigned long long>(g_findMisses.load()),
              static_cast<unsigned long long>(g_texHits.load()),
              static_cast<unsigned long long>(g_texMisses.load()));
    }
    if (g_hInstalled) {
        logFn("hud_render: preUpdSkip=%llu quadHit=%llu boolSkip=%llu updCullSkip=%llu updCullFast=%llu rndCullSkip=%llu",
              static_cast<unsigned long long>(g_hudPreUpdSkip),
              static_cast<unsigned long long>(g_hudQuadCacheHit),
              static_cast<unsigned long long>(g_hudBoolSkip),
              static_cast<unsigned long long>(g_hudUpdCullSkip),
              static_cast<unsigned long long>(g_hudUpdCullFast),
              static_cast<unsigned long long>(g_hudRndCullSkip));
    }
}

} // namespace propti
