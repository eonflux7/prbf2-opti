#include "hud_opt.h"

#include <d3d9.h>

#include <algorithm>
#include <cmath>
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
    uint32_t mutationGen = 0u;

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
FnNodeEraseObj g_origEraseObj = nullptr;
FnNodeEraseNode g_origEraseNode = nullptr;
FnNodeClose g_origContainerClose = nullptr;
FnNodeClose g_origRootClose = nullptr;

FnRef2LoadTex g_origLoadTex = nullptr;
FnRef2ReleaseTex g_origReleaseTex = nullptr;
FnRef2Close g_origRef2Close = nullptr;

// Wave 8C H2-H4 state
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
uint64_t g_hudQuadDirect = 0;
uint64_t g_hudQuadFb = 0;

// ---------------------------------------------------------------------------
// Wave C2: QuadDrawer::flush Direct-D3D Bypass (PortedMenuShader.fx)
// Verified retail RendDX9.dll RVAs & StateManager mirror offsets.
// ---------------------------------------------------------------------------
constexpr uintptr_t kRendFn_QuadDrawer_Flush    = 0x08CFD0; // __thiscall void(QuadDrawer*)
constexpr uintptr_t kRendFn_Vb_Lock             = 0x014800; // __thiscall void*(VB*, uint32_t offVerts, uint32_t numVerts, uint32_t flags)
constexpr uintptr_t kRendFn_Vb_Unlock           = 0x014860; // __thiscall uint8_t(VB*)
constexpr uintptr_t kRendFn_StateMgr_PreDraw    = 0x026CB0; // __thiscall void(StateManager*)
constexpr uintptr_t kRendGlobal_RendererBase    = 0x23B970;
constexpr uintptr_t kRendGlobal_StateManager    = 0x23B984;

// OpenBF2-verified retail StateManager offsets (0x3EA0 bytes)
constexpr uintptr_t kSm_RsCellsOff              = 0x0014; // StateCell cells[255] (16 B each, +0 = f0Device)
constexpr uintptr_t kSm_RsPendingOff            = 0x1203; // uint8_t countPending
constexpr uintptr_t kSm_TexCellsOff             = 0x1208; // StateCell cells[16] (+0 = f0Device)
constexpr uintptr_t kSm_TexPendingOff           = 0x1329; // uint8_t countPending (TextureBlock at +0x1204, +0x125)
constexpr uintptr_t kSm_SampBaseOff             = 0x132C; // SamplerBlock[8], stride 0x12C
constexpr uintptr_t kSm_SampStride              = 0x012C;
constexpr uintptr_t kSm_SampCellsRel            = 0x0004; // StateCell cells[16] (+0 = f0Device)
constexpr uintptr_t kSm_SampPendingRel          = 0x0125; // uint8_t countPending
constexpr uintptr_t kSm_StreamVB0Off            = 0x1D70;
constexpr uintptr_t kSm_StreamOffset0Off        = 0x1DB0;
constexpr uintptr_t kSm_StreamStride0Off        = 0x1DF0;
constexpr uintptr_t kSm_StreamDirty0Off         = 0x1E30;
constexpr uintptr_t kSm_CurVDeclOff             = 0x1E78;
constexpr uintptr_t kSm_DirtyVDeclOff           = 0x1E7C;
constexpr uintptr_t kSm_CurVsOff                = 0x1E80;
constexpr uintptr_t kSm_DirtyVsOff              = 0x1E84;
constexpr uintptr_t kSm_CurPsOff                = 0x1E88;
constexpr uintptr_t kSm_DirtyPsOff              = 0x1E8C;
constexpr uintptr_t kSm_RenderTargetDirtyOff    = 0x1E94;
constexpr uintptr_t kSm_DepthStencilDirtyOff    = 0x1E9C;
constexpr uintptr_t kSm_VsConstOff              = 0x1EA8; // float[256][4]
constexpr uintptr_t kSm_VsConstMinOff           = 0x2FA8; // uint32_t (0xFFFFFFFF when clean)

using FnQuadFlush       = void (__attribute__((thiscall)) *)(void* self);
using FnVbLock          = void* (__attribute__((thiscall)) *)(void* vb, uint32_t startVert, uint32_t numVerts, uint32_t flags);
using FnVbUnlock        = uint8_t (__attribute__((thiscall)) *)(void* vb);
using FnStateMgrPreDraw = void (__attribute__((thiscall)) *)(void* sm);
using FnRendGetView     = void* (__attribute__((thiscall)) *)(void* rendBase);
using FnViewGetMat      = const float* (__attribute__((thiscall)) *)(void* view);

enum class QdVsMode : uint8_t {
    None = 0,
    Direct3Mat,
    PreshaderElemWvp,
    PreshaderMulWvp,
};

struct QdMatBinding {
    uint16_t reg = 0;
    bool rowMajor = false;
};

struct QuadPassCapture {
    bool attempted = false;
    bool valid = false;
    IDirect3DVertexShader9*      vs = nullptr;
    IDirect3DPixelShader9*       ps = nullptr;
    IDirect3DVertexDeclaration9* vdecl = nullptr;
    QdVsMode vsMode = QdVsMode::None;
    QdMatBinding matWorld{};
    QdMatBinding matView{};
    QdMatBinding matProj{};
    uint16_t wvpReg = 0;
    bool wvpTranspose = true;
    int8_t tex0Stage = -1;
    int8_t tex1Stage = -1;
};

uint8_t* g_rendBaseHud = nullptr;
uint8_t* g_qdStubPage = nullptr;
size_t   g_qdStubUsed = 0;
FnQuadFlush       g_origQuadFlush = nullptr;
FnVbLock          g_fnVbLock = nullptr;
FnVbUnlock        g_fnVbUnlock = nullptr;
FnStateMgrPreDraw g_fnQdStateMgrPreDraw = nullptr;
bool g_qdHookInstalled = false;

IDirect3DDevice9* g_qdDevice = nullptr;
void*             g_qdEffect = nullptr;
void*             g_qdD3dxEffect = nullptr;
QuadPassCapture   g_qdPasses[3]{};

// Mirror retail ID3DXEffect sticky parameter defaults from PortedMenuShader.fx
bool     g_qdStickyAlphaTest = false;
uint32_t g_qdStickyAlphaFunc = D3DCMP_GREATER;
uint32_t g_qdStickyAlphaRef  = 0u;
uint32_t g_qdStickySrcBlend  = D3DBLEND_INVSRCALPHA;
uint32_t g_qdStickyDestBlend = D3DBLEND_SRCALPHA;

void clearQuadDrawerCaches() noexcept {
    for (auto& p : g_qdPasses) {
        if (p.vs)    { p.vs->Release();    p.vs = nullptr; }
        if (p.ps)    { p.ps->Release();    p.ps = nullptr; }
        if (p.vdecl) { p.vdecl->Release(); p.vdecl = nullptr; }
        p.attempted = false;
        p.valid = false;
        p.vsMode = QdVsMode::None;
        p.tex0Stage = -1;
        p.tex1Stage = -1;
    }
    g_qdDevice = nullptr;
    g_qdEffect = nullptr;
    g_qdD3dxEffect = nullptr;
    g_qdStickyAlphaTest = false;
    g_qdStickyAlphaFunc = D3DCMP_GREATER;
    g_qdStickyAlphaRef  = 0u;
    g_qdStickySrcBlend  = D3DBLEND_INVSRCALPHA;
    g_qdStickyDestBlend = D3DBLEND_SRCALPHA;
}

inline uint32_t mapQuadBlend(uint32_t v) noexcept {
    // Verified retail jump table at RendDX9+0x08B780 (input 1..11, default 2)
    static constexpr uint32_t kTbl[11] = {
        D3DBLEND_ZERO, D3DBLEND_ONE, D3DBLEND_SRCCOLOR, D3DBLEND_INVSRCCOLOR,
        D3DBLEND_DESTCOLOR, D3DBLEND_INVDESTCOLOR, D3DBLEND_SRCALPHA, D3DBLEND_INVSRCALPHA,
        D3DBLEND_DESTALPHA, D3DBLEND_INVDESTALPHA, D3DBLEND_SRCALPHASAT
    };
    const uint32_t idx = v - 1u;
    return (idx < 11u) ? kTbl[idx] : static_cast<uint32_t>(D3DBLEND_ONE);
}

inline uint32_t mapQuadCmp(uint32_t v) noexcept {
    // Verified retail jump table at RendDX9+0x08B830 (input 1..7, default 8)
    static constexpr uint32_t kTbl[7] = {
        D3DCMP_NEVER, D3DCMP_LESS, D3DCMP_EQUAL, D3DCMP_LESSEQUAL,
        D3DCMP_NOTEQUAL, D3DCMP_GREATER, D3DCMP_GREATEREQUAL
    };
    const uint32_t idx = v - 1u;
    return (idx < 7u) ? kTbl[idx] : static_cast<uint32_t>(D3DCMP_ALWAYS);
}

inline void storeMat4(float dst[16], const float src[16], bool transpose) noexcept {
    if (!transpose) {
        std::memcpy(dst, src, 64u);
    } else {
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 4; ++c) {
                dst[r * 4 + c] = src[c * 4 + r];
            }
        }
    }
}

inline void computeElemWvp(float out[16], const float w[16], const float p[16]) noexcept {
    // PortedMenuShader.fx: float4x4 WorldViewProj = _WorldMatrix * _ViewMatrix * _ProjMatrix;
    // _ViewMatrix is always identity (1 on diagonal, 0 off-diagonal).
    for (int i = 0; i < 16; ++i) out[i] = 0.0f;
    out[0]  = w[0]  * p[0];
    out[5]  = w[5]  * p[5];
    out[10] = w[10] * p[10];
    out[15] = w[15] * p[15];
}

inline void computeMulWvp(float out[16], const float w[16], const float p[16]) noexcept {
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            out[r * 4 + c] =
                w[r * 4 + 0] * p[0 * 4 + c] +
                w[r * 4 + 1] * p[1 * 4 + c] +
                w[r * 4 + 2] * p[2 * 4 + c] +
                w[r * 4 + 3] * p[3 * 4 + c];
        }
    }
}

inline float maxAbsDiff16(const float a[16], const float b[16]) noexcept {
    float m = 0.0f;
    for (int i = 0; i < 16; ++i) {
        const float d = std::fabs(a[i] - b[i]);
        if (d > m) m = d;
    }
    return m;
}

struct QdCtabEntry {
    std::string nameLower;
    uint16_t regSet = 0;
    uint16_t regIdx = 0;
    uint16_t regCnt = 0;
    uint16_t klass  = 0;
};

bool parseQdShaderCtab(const DWORD* bytecode, size_t dwordCount, std::vector<QdCtabEntry>& out) {
    out.clear();
    if (!bytecode || dwordCount < 2u) return false;
    size_t i = 1u;
    for (size_t guard = 0; guard < 8192u && i < dwordCount; ++guard) {
        const DWORD tok = bytecode[i];
        if (tok == 0x0000FFFFu) break;
        const DWORD op = tok & 0xFFFFu;
        if (op == 0xFFFEu) {
            const DWORD commentDwords = (tok >> 16) & 0x7FFFu;
            if (commentDwords > dwordCount || i + 1u > dwordCount - commentDwords) break;
            if (commentDwords >= 8u && bytecode[i + 1u] == 0x42415443u) { // 'CTAB'
                const uint8_t* ctab = reinterpret_cast<const uint8_t*>(&bytecode[i + 2u]);
                const size_t ctabLen = static_cast<size_t>(commentDwords - 1u) * 4u;
                if (ctabLen >= 28u) {
                    uint32_t numConsts = 0, constInfoOff = 0;
                    std::memcpy(&numConsts, ctab + 12u, 4u);
                    std::memcpy(&constInfoOff, ctab + 16u, 4u);
                    if (numConsts <= 256u && constInfoOff < ctabLen &&
                        constInfoOff + static_cast<size_t>(numConsts) * 20u <= ctabLen) {
                        for (uint32_t ci = 0; ci < numConsts; ++ci) {
                            const uint8_t* e = ctab + constInfoOff + ci * 20u;
                            uint32_t nameOff = 0, typeOff = 0;
                            uint16_t regSet = 0, regIdx = 0, regCnt = 0, klass = 0;
                            std::memcpy(&nameOff, e + 0u, 4u);
                            std::memcpy(&regSet,  e + 4u, 2u);
                            std::memcpy(&regIdx,  e + 6u, 2u);
                            std::memcpy(&regCnt,  e + 8u, 2u);
                            std::memcpy(&typeOff, e + 12u, 4u);
                            if (nameOff >= ctabLen) continue;
                            const char* nm = reinterpret_cast<const char*>(ctab + nameOff);
                            const size_t maxLen = ctabLen - nameOff;
                            size_t len = 0u;
                            while (len < maxLen && nm[len] != '\0') ++len;
                            if (len == 0u || len == maxLen) continue;
                            if (typeOff <= ctabLen && ctabLen - typeOff >= 2u) {
                                std::memcpy(&klass, ctab + typeOff, 2u);
                            }
                            std::string low;
                            low.reserve(len);
                            for (size_t k = 0; k < len; ++k) {
                                low.push_back(static_cast<char>(toLowerAscii(static_cast<unsigned char>(nm[k]))));
                            }
                            out.push_back(QdCtabEntry{std::move(low), regSet, regIdx, regCnt, klass});
                        }
                    }
                }
                return true;
            }
            i += 1u + commentDwords;
        } else {
            const DWORD instLen = (tok >> 24) & 0xFu;
            i += 1u + instLen;
        }
    }
    return true;
}

bool captureQuadPass(QuadPassCapture& cap, uint32_t passIdx, IDirect3DDevice9* dev,
                     const uint8_t* smBytes, const float matWorld[16], const float matProj[16]) {
    cap.attempted = true;
    cap.valid = false;

    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    IDirect3DVertexDeclaration9* vdecl = nullptr;
    if (FAILED(dev->GetVertexShader(&vs)) || !vs ||
        FAILED(dev->GetPixelShader(&ps)) || !ps ||
        FAILED(dev->GetVertexDeclaration(&vdecl)) || !vdecl) {
        if (vs) vs->Release();
        if (ps) ps->Release();
        if (vdecl) vdecl->Release();
        return false;
    }

    // Parse VS CTAB
    UINT vsBytes = 0;
    if (FAILED(vs->GetFunction(nullptr, &vsBytes)) || vsBytes < 8u || vsBytes > 65536u || (vsBytes & 3u) != 0u) {
        vs->Release(); ps->Release(); vdecl->Release();
        return false;
    }
    std::vector<DWORD> vsCode(vsBytes / 4u);
    if (FAILED(vs->GetFunction(vsCode.data(), &vsBytes))) {
        vs->Release(); ps->Release(); vdecl->Release();
        return false;
    }
    std::vector<QdCtabEntry> vsCtab;
    parseQdShaderCtab(vsCode.data(), vsCode.size(), vsCtab);

    // Parse PS CTAB
    UINT psBytes = 0;
    if (FAILED(ps->GetFunction(nullptr, &psBytes)) || psBytes < 8u || psBytes > 65536u || (psBytes & 3u) != 0u) {
        vs->Release(); ps->Release(); vdecl->Release();
        return false;
    }
    std::vector<DWORD> psCode(psBytes / 4u);
    if (FAILED(ps->GetFunction(psCode.data(), &psBytes))) {
        vs->Release(); ps->Release(); vdecl->Release();
        return false;
    }
    std::vector<QdCtabEntry> psCtab;
    parseQdShaderCtab(psCode.data(), psCode.size(), psCtab);

    // PS_Quad_WTex_* must have ZERO float/int/bool constants and only expected samplers
    int8_t tex0Stage = -1;
    int8_t tex1Stage = -1;
    for (const auto& e : psCtab) {
        if (e.regSet == 3u) { // SAMPLER
            if (e.nameLower == "sampletex0") tex0Stage = static_cast<int8_t>(e.regIdx);
            else if (e.nameLower == "sampletex1") tex1Stage = static_cast<int8_t>(e.regIdx);
            else {
                vs->Release(); ps->Release(); vdecl->Release();
                return false;
            }
        } else {
            vs->Release(); ps->Release(); vdecl->Release();
            return false;
        }
    }
    if ((passIdx >= 1u && tex0Stage != 0) || (passIdx == 2u && tex1Stage != 1)) {
        vs->Release(); ps->Release(); vdecl->Release();
        return false;
    }

    // Resolve VS matrix upload mode and self-verify against StateManager::vsConst right after retail draw
    const auto* smVsConst = reinterpret_cast<const float*>(smBytes + kSm_VsConstOff);
    bool hasW = false, hasV = false, hasP = false;
    QdMatBinding bw{}, bv{}, bp{};
    bool otherFloatConst = false;
    uint16_t single4Reg = 0u;
    int floatConstCount = 0;

    for (const auto& e : vsCtab) {
        if (e.regSet != 2u) {
            vs->Release(); ps->Release(); vdecl->Release();
            return false;
        }
        ++floatConstCount;
        if (e.nameLower == "_worldmatrix" && e.regCnt == 4u && e.regIdx + 4u <= 256u) {
            hasW = true; bw = QdMatBinding{e.regIdx, e.klass == 2u};
        } else if (e.nameLower == "_viewmatrix" && e.regCnt == 4u && e.regIdx + 4u <= 256u) {
            hasV = true; bv = QdMatBinding{e.regIdx, e.klass == 2u};
        } else if (e.nameLower == "_projmatrix" && e.regCnt == 4u && e.regIdx + 4u <= 256u) {
            hasP = true; bp = QdMatBinding{e.regIdx, e.klass == 2u};
        } else {
            otherFloatConst = true;
            if (e.regCnt == 4u && e.regIdx + 4u <= 256u) {
                single4Reg = e.regIdx;
            }
        }
    }

    static constexpr float kIdent[16] = {
        1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1
    };

    QdVsMode mode = QdVsMode::None;
    uint16_t wvpReg = 0u;
    bool wvpTranspose = true;

    if (hasW && hasV && hasP && !otherFloatConst) {
        float expW[16], expV[16], expP[16];
        storeMat4(expW, matWorld, !bw.rowMajor);
        storeMat4(expV, kIdent,   !bv.rowMajor);
        storeMat4(expP, matProj,  !bp.rowMajor);
        if (maxAbsDiff16(expW, smVsConst + bw.reg * 4u) < 1e-4f &&
            maxAbsDiff16(expV, smVsConst + bv.reg * 4u) < 1e-4f &&
            maxAbsDiff16(expP, smVsConst + bp.reg * 4u) < 1e-4f) {
            mode = QdVsMode::Direct3Mat;
        }
    } else if (floatConstCount <= 1) {
        // Preshader-folded WorldViewProj into 4 float4 registers (typically c0..c3).
        const uint16_t reg = (floatConstCount == 1) ? single4Reg : 0u;
        float elemM[16], mulM[16], tmp[16];
        computeElemWvp(elemM, matWorld, matProj);
        computeMulWvp(mulM, matWorld, matProj);
        const float* actual = smVsConst + reg * 4u;

        storeMat4(tmp, elemM, true);
        if (maxAbsDiff16(tmp, actual) < 1e-4f) {
            mode = QdVsMode::PreshaderElemWvp; wvpReg = reg; wvpTranspose = true;
        } else {
            storeMat4(tmp, elemM, false);
            if (maxAbsDiff16(tmp, actual) < 1e-4f) {
                mode = QdVsMode::PreshaderElemWvp; wvpReg = reg; wvpTranspose = false;
            } else {
                storeMat4(tmp, mulM, true);
                if (maxAbsDiff16(tmp, actual) < 1e-4f) {
                    mode = QdVsMode::PreshaderMulWvp; wvpReg = reg; wvpTranspose = true;
                } else {
                    storeMat4(tmp, mulM, false);
                    if (maxAbsDiff16(tmp, actual) < 1e-4f) {
                        mode = QdVsMode::PreshaderMulWvp; wvpReg = reg; wvpTranspose = false;
                    }
                }
            }
        }
    }

    if (mode == QdVsMode::None) {
        vs->Release(); ps->Release(); vdecl->Release();
        return false;
    }

    cap.vs = vs;
    cap.ps = ps;
    cap.vdecl = vdecl;
    cap.vsMode = mode;
    cap.matWorld = bw;
    cap.matView = bv;
    cap.matProj = bp;
    cap.wvpReg = wvpReg;
    cap.wvpTranspose = wvpTranspose;
    cap.tex0Stage = tex0Stage;
    cap.tex1Stage = tex1Stage;
    cap.valid = true;
    return true;
}

inline bool smHasPendingForQuad(const uint8_t* smBytes) noexcept {
    if (smBytes[kSm_RsPendingOff] != 0u) return true;
    if (smBytes[kSm_TexPendingOff] != 0u) return true;
    if (smBytes[kSm_SampBaseOff + kSm_SampPendingRel] != 0u) return true;
    if (smBytes[kSm_SampBaseOff + kSm_SampStride + kSm_SampPendingRel] != 0u) return true;
    if (smBytes[kSm_RenderTargetDirtyOff] != 0u) return true;
    if (smBytes[kSm_DepthStencilDirtyOff] != 0u) return true;
    if (*reinterpret_cast<const uint32_t*>(smBytes + kSm_DirtyVDeclOff) != 0u) return true;
    if (*reinterpret_cast<const uint32_t*>(smBytes + kSm_DirtyVsOff) != 0u) return true;
    if (*reinterpret_cast<const uint32_t*>(smBytes + kSm_DirtyPsOff) != 0u) return true;
    if (*reinterpret_cast<const uint32_t*>(smBytes + kSm_StreamDirty0Off) != 0u) return true;
    if (*reinterpret_cast<const uint32_t*>(smBytes + kSm_VsConstMinOff) != 0xFFFFFFFFu) return true;
    return false;
}

inline uint32_t smReadRsDevice(const uint8_t* smBytes, uint32_t rs) noexcept {
    return *reinterpret_cast<const uint32_t*>(smBytes + kSm_RsCellsOff + rs * 16u);
}

inline uint32_t smReadSampDevice(const uint8_t* smBytes, uint32_t stage, uint32_t type) noexcept {
    return *reinterpret_cast<const uint32_t*>(
        smBytes + kSm_SampBaseOff + stage * kSm_SampStride + kSm_SampCellsRel + type * 16u);
}

inline IDirect3DBaseTexture9* smReadTexDevice(const uint8_t* smBytes, uint32_t stage) noexcept {
    return *reinterpret_cast<IDirect3DBaseTexture9* const*>(smBytes + kSm_TexCellsOff + stage * 16u);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookQuadDrawerFlush(void* self) {
    if (!self || !g_rendBaseHud) {
        if (g_origQuadFlush) g_origQuadFlush(self);
        return;
    }

    auto* base = static_cast<uint8_t*>(self);
    // Retail early-outs (0x1008CFDC..0x1008CFFA): disabled / uninitialized -> clear vertCount
    if (base[0x11] != 0u || base[0x5C] == 0u) {
        *reinterpret_cast<uint32_t*>(base + 0x60) = 0u;
        return;
    }
    const uint32_t vertCount = *reinterpret_cast<const uint32_t*>(base + 0x60);
    if (vertCount == 0u) {
        return;
    }
    if (base[0x54] != 0u || vertCount >= 0x6000u) {
        ++g_hudQuadFb;
        g_origQuadFlush(self);
        return;
    }

    void* rendBaseObj = *reinterpret_cast<void**>(g_rendBaseHud + kRendGlobal_RendererBase);
    void* sm = *reinterpret_cast<void**>(g_rendBaseHud + kRendGlobal_StateManager);
    void* effect = *reinterpret_cast<void**>(base + 0x18);
    void* vbWrap = *reinterpret_cast<void**>(base + 0x108094);
    if (!rendBaseObj || !sm || !effect || !vbWrap) {
        ++g_hudQuadFb;
        g_origQuadFlush(self);
        return;
    }
    IDirect3DDevice9* dev = *reinterpret_cast<IDirect3DDevice9**>(static_cast<uint8_t*>(rendBaseObj) + 0x0C);
    IDirect3DVertexBuffer9* d3dVb = *reinterpret_cast<IDirect3DVertexBuffer9**>(static_cast<uint8_t*>(vbWrap) + 0x08);
    const uint32_t vbStride = *reinterpret_cast<const uint32_t*>(static_cast<uint8_t*>(vbWrap) + 0x28);
    if (!dev || !d3dVb || vbStride != 44u) {
        ++g_hudQuadFb;
        g_origQuadFlush(self);
        return;
    }

    void* d3dxEffect = *reinterpret_cast<void**>(static_cast<uint8_t*>(effect) + 0x08);
    if (!d3dxEffect) {
        ++g_hudQuadFb;
        g_origQuadFlush(self);
        return;
    }

    if (dev != g_qdDevice || effect != g_qdEffect || d3dxEffect != g_qdD3dxEffect) {
        clearQuadDrawerCaches();
        g_qdDevice = dev;
        g_qdEffect = effect;
        g_qdD3dxEffect = d3dxEffect;
    }

    // Update sticky ID3DXEffect parameter mirrors matching QuadDrawer::uploadStateParams (0x1008BA90)
    const uint8_t alphaBlend = base[0x10806C];
    if (alphaBlend != 0u) {
        g_qdStickySrcBlend  = mapQuadBlend(*reinterpret_cast<const uint32_t*>(base + 0x108070));
        g_qdStickyDestBlend = mapQuadBlend(*reinterpret_cast<const uint32_t*>(base + 0x108074));
    }
    const int32_t alphaFuncEnum = *reinterpret_cast<const int32_t*>(base + 0x108078);
    if (alphaFuncEnum != -1) {
        g_qdStickyAlphaTest = true;
        g_qdStickyAlphaFunc = mapQuadCmp(static_cast<uint32_t>(alphaFuncEnum));
        g_qdStickyAlphaRef  = static_cast<uint32_t>(base[0x108080]);
    }

    // Resolve textures & passIndex (0 = NoTex, 1 = Tex, 2 = Masked)
    // FXParameter unwraps EngineTexture* (+0x2C on Ref2Tex) -> IDirect3DBaseTexture9* at EngineTexture+0x08.
    void* tex0Wrap = *reinterpret_cast<void**>(base + 0x108064);
    void* engTex0 = tex0Wrap ? *reinterpret_cast<void**>(static_cast<uint8_t*>(tex0Wrap) + 0x2C) : nullptr;
    IDirect3DBaseTexture9* d3dTex0 = engTex0 ? *reinterpret_cast<IDirect3DBaseTexture9**>(static_cast<uint8_t*>(engTex0) + 0x08) : nullptr;
    IDirect3DBaseTexture9* d3dTex1 = nullptr;
    uint32_t passIndex = 0u;
    if (engTex0) {
        void* tex1Wrap = *reinterpret_cast<void**>(base + 0x108068);
        if (tex1Wrap) {
            void* engTex1 = *reinterpret_cast<void**>(static_cast<uint8_t*>(tex1Wrap) + 0x2C);
            d3dTex1 = engTex1 ? *reinterpret_cast<IDirect3DBaseTexture9**>(static_cast<uint8_t*>(engTex1) + 0x08) : nullptr;
            passIndex = 2u;
        } else {
            passIndex = 1u;
        }
    }

    // Fetch current RenderView matrices (same virtual calls as 0x1008BBB9..0x1008BC02)
    void** rbVt = *reinterpret_cast<void***>(rendBaseObj);
    void* renderView = reinterpret_cast<FnRendGetView>(rbVt[0x48 / 4])(rendBaseObj);
    if (!renderView) {
        ++g_hudQuadFb;
        g_origQuadFlush(self);
        return;
    }
    void** rvVt = *reinterpret_cast<void***>(renderView);
    const float* matWorld = reinterpret_cast<FnViewGetMat>(rvVt[0x64 / 4])(renderView);
    const float* matProj  = reinterpret_cast<FnViewGetMat>(rvVt[0x6C / 4])(renderView);
    if (!matWorld || !matProj) {
        ++g_hudQuadFb;
        g_origQuadFlush(self);
        return;
    }

    auto* smBytes = static_cast<uint8_t*>(sm);
    QuadPassCapture& cap = g_qdPasses[passIndex];
    if (!cap.attempted) {
        float wCopy[16], pCopy[16];
        std::memcpy(wCopy, matWorld, 64u);
        std::memcpy(pCopy, matProj, 64u);
        ++g_hudQuadFb;
        g_origQuadFlush(self);
        captureQuadPass(cap, passIndex, dev, smBytes, wCopy, pCopy);
        return;
    }
    if (!cap.valid) {
        ++g_hudQuadFb;
        g_origQuadFlush(self);
        return;
    }

    // Flush any pending StateManager state ONCE (e.g. first HUD draw after PostProd::pop).
    // Because we restore dev to StateManager's exact mirrors at the end without touching StateManager,
    // all subsequent HUD QuadDrawer flushes see 0 pending and skip preDraw completely!
    if (smHasPendingForQuad(smBytes) && g_fnQdStateMgrPreDraw) {
        g_fnQdStateMgrPreDraw(sm);
    }

    // Keep QuadDrawer::m_passIndex in sync
    *reinterpret_cast<uint32_t*>(base + 0x14) = passIndex;

    // 1. Dynamic VB ring lock + copy + unlock (matches 0x1008D0C3..0x1008D128)
    uint32_t vbOffset = *reinterpret_cast<uint32_t*>(base + 0x58);
    if (vbOffset + vertCount >= 0x6000u) {
        vbOffset = 0u;
        *reinterpret_cast<uint32_t*>(base + 0x58) = 0u;
    }
    void* locked = (vbOffset == 0u)
        ? g_fnVbLock(vbWrap, 0u, 0u, D3DLOCK_DISCARD)
        : g_fnVbLock(vbWrap, vbOffset, vertCount, D3DLOCK_NOOVERWRITE);
    if (!locked) {
        g_fnVbUnlock(vbWrap);
        *reinterpret_cast<uint32_t*>(base + 0x60) = 0u;
        return;
    }
    std::memcpy(locked, base + 0x64, static_cast<size_t>(vertCount) * 44u);
    g_fnVbUnlock(vbWrap);

    // 2. Bind VS, PS, VDecl, Stream0 directly on device (only when different from StateManager mirror)
    auto* const prevVs    = *reinterpret_cast<IDirect3DVertexShader9**>(smBytes + kSm_CurVsOff);
    auto* const prevPs    = *reinterpret_cast<IDirect3DPixelShader9**>(smBytes + kSm_CurPsOff);
    auto* const prevVDecl = *reinterpret_cast<IDirect3DVertexDeclaration9**>(smBytes + kSm_CurVDeclOff);
    auto* const prevVb    = *reinterpret_cast<IDirect3DVertexBuffer9**>(smBytes + kSm_StreamVB0Off);
    const uint32_t prevVbOff    = *reinterpret_cast<const uint32_t*>(smBytes + kSm_StreamOffset0Off);
    const uint32_t prevVbStride = *reinterpret_cast<const uint32_t*>(smBytes + kSm_StreamStride0Off);

    if (prevVs != cap.vs) dev->SetVertexShader(cap.vs);
    if (prevPs != cap.ps) dev->SetPixelShader(cap.ps);
    if (prevVDecl != cap.vdecl) dev->SetVertexDeclaration(cap.vdecl);
    if (prevVb != d3dVb || prevVbOff != 0u || prevVbStride != 44u) {
        dev->SetStreamSource(0u, d3dVb, 0u, 44u);
    }

    // 3. Upload VS matrix constants directly
    static constexpr float kIdent[16] = {
        1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1
    };
    const auto* smVsConst = reinterpret_cast<const float*>(smBytes + kSm_VsConstOff);
    if (cap.vsMode == QdVsMode::Direct3Mat) {
        float mW[16], mV[16], mP[16];
        storeMat4(mW, matWorld, !cap.matWorld.rowMajor);
        storeMat4(mV, kIdent,   !cap.matView.rowMajor);
        storeMat4(mP, matProj,  !cap.matProj.rowMajor);
        dev->SetVertexShaderConstantF(cap.matWorld.reg, mW, 4u);
        dev->SetVertexShaderConstantF(cap.matView.reg,  mV, 4u);
        dev->SetVertexShaderConstantF(cap.matProj.reg,  mP, 4u);
    } else {
        float wvp[16], outM[16];
        if (cap.vsMode == QdVsMode::PreshaderElemWvp) computeElemWvp(wvp, matWorld, matProj);
        else                                          computeMulWvp(wvp, matWorld, matProj);
        storeMat4(outM, wvp, cap.wvpTranspose);
        dev->SetVertexShaderConstantF(cap.wvpReg, outM, 4u);
    }

    // 4. Bind textures & sampler states (only when different from StateManager mirror)
    IDirect3DBaseTexture9* prevTex0 = smReadTexDevice(smBytes, 0u);
    IDirect3DBaseTexture9* prevTex1 = smReadTexDevice(smBytes, 1u);
    const bool setTex0 = (passIndex >= 1u) && (prevTex0 != d3dTex0);
    const bool setTex1 = (passIndex == 2u) && (prevTex1 != d3dTex1);
    if (setTex0) dev->SetTexture(0u, d3dTex0);
    if (setTex1) dev->SetTexture(1u, d3dTex1);

    struct SavedState { uint32_t id; uint32_t prev; };
    SavedState savedRs[9];
    int nSavedRs = 0;
    auto applyRs = [&](uint32_t rs, uint32_t want) {
        const uint32_t cur = smReadRsDevice(smBytes, rs);
        if (cur != want) {
            savedRs[nSavedRs++] = SavedState{rs, cur};
            dev->SetRenderState(static_cast<D3DRENDERSTATETYPE>(rs), want);
        }
    };

    const int32_t zFuncEnum = *reinterpret_cast<const int32_t*>(base + 0x10807C);
    const uint32_t wantZFunc = (zFuncEnum != -1) ? mapQuadCmp(static_cast<uint32_t>(zFuncEnum))
                                                 : static_cast<uint32_t>(D3DCMP_ALWAYS);
    const uint32_t wantZWrite = (zFuncEnum != -1) ? 1u : 0u;

    applyRs(D3DRS_ALPHABLENDENABLE, alphaBlend ? 1u : 0u);
    applyRs(D3DRS_SRCBLEND,         g_qdStickySrcBlend);
    applyRs(D3DRS_DESTBLEND,        g_qdStickyDestBlend);
    applyRs(D3DRS_ALPHATESTENABLE,  g_qdStickyAlphaTest ? 1u : 0u);
    applyRs(D3DRS_ALPHAFUNC,        g_qdStickyAlphaFunc);
    applyRs(D3DRS_ALPHAREF,         g_qdStickyAlphaRef);
    applyRs(D3DRS_ZENABLE,          D3DZB_TRUE);
    applyRs(D3DRS_ZFUNC,            wantZFunc);
    applyRs(D3DRS_ZWRITEENABLE,     wantZWrite);

    struct SavedSamp { uint32_t stage; uint32_t type; uint32_t prev; };
    SavedSamp savedSamp[10];
    int nSavedSamp = 0;
    auto applySamp = [&](uint32_t stage) {
        static constexpr uint32_t kTypes[5] = {
            D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER
        };
        static constexpr uint32_t kVals[5] = {
            D3DTADDRESS_CLAMP, D3DTADDRESS_CLAMP, D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTEXF_LINEAR
        };
        for (int i = 0; i < 5; ++i) {
            const uint32_t cur = smReadSampDevice(smBytes, stage, kTypes[i]);
            if (cur != kVals[i]) {
                savedSamp[nSavedSamp++] = SavedSamp{stage, kTypes[i], cur};
                dev->SetSamplerState(stage, static_cast<D3DSAMPLERSTATETYPE>(kTypes[i]), kVals[i]);
            }
        }
    };
    if (passIndex >= 1u) applySamp(0u);
    if (passIndex == 2u) applySamp(1u);

    // 5. Direct DrawPrimitive
    const uint32_t primCount = vertCount / 3u;
    if (primCount > 0u) {
        dev->DrawPrimitive(D3DPT_TRIANGLELIST, vbOffset, primCount);
    }

    // 6. Restore ONLY touched device states back to StateManager's exact mirrors
    for (int i = nSavedSamp - 1; i >= 0; --i) {
        dev->SetSamplerState(savedSamp[i].stage,
                             static_cast<D3DSAMPLERSTATETYPE>(savedSamp[i].type),
                             savedSamp[i].prev);
    }
    for (int i = nSavedRs - 1; i >= 0; --i) {
        dev->SetRenderState(static_cast<D3DRENDERSTATETYPE>(savedRs[i].id), savedRs[i].prev);
    }
    if (setTex1) dev->SetTexture(1u, prevTex1);
    if (setTex0) dev->SetTexture(0u, prevTex0);

    if (cap.vsMode == QdVsMode::Direct3Mat) {
        dev->SetVertexShaderConstantF(cap.matWorld.reg, smVsConst + cap.matWorld.reg * 4u, 4u);
        dev->SetVertexShaderConstantF(cap.matView.reg,  smVsConst + cap.matView.reg  * 4u, 4u);
        dev->SetVertexShaderConstantF(cap.matProj.reg,  smVsConst + cap.matProj.reg  * 4u, 4u);
    } else {
        dev->SetVertexShaderConstantF(cap.wvpReg, smVsConst + cap.wvpReg * 4u, 4u);
    }
    if (prevVb != d3dVb || prevVbOff != 0u || prevVbStride != 44u) {
        dev->SetStreamSource(0u, prevVb, prevVb ? prevVbOff : 0u, prevVb ? prevVbStride : 0u);
    }
    if (prevVDecl != cap.vdecl) dev->SetVertexDeclaration(prevVDecl);
    if (prevPs != cap.ps) dev->SetPixelShader(prevPs);
    if (prevVs != cap.vs) dev->SetVertexShader(prevVs);

    // 7. Advance VB cursor & reset buffered vertex count
    *reinterpret_cast<uint32_t*>(base + 0x58) = vbOffset + vertCount;
    *reinterpret_cast<uint32_t*>(base + 0x60) = 0u;
    ++g_hudQuadDirect;
}

bool installQuadDrawerBypass(HudOptLogFn logFn) {
    HMODULE rendMod = GetModuleHandleA("RendDX9.dll");
    if (!rendMod) return false;
    g_rendBaseHud = reinterpret_cast<uint8_t*>(rendMod);
    g_fnVbLock = reinterpret_cast<FnVbLock>(g_rendBaseHud + kRendFn_Vb_Lock);
    g_fnVbUnlock = reinterpret_cast<FnVbUnlock>(g_rendBaseHud + kRendFn_Vb_Unlock);
    g_fnQdStateMgrPreDraw = reinterpret_cast<FnStateMgrPreDraw>(g_rendBaseHud + kRendFn_StateMgr_PreDraw);

    static const uint8_t kExpectedQuadFlush[9] = {
        0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00
    };
    void* orig = nullptr;
    if (!patchDetourWithTrampoline(g_rendBaseHud + kRendFn_QuadDrawer_Flush,
                                   kExpectedQuadFlush, sizeof(kExpectedQuadFlush),
                                   reinterpret_cast<const void*>(&hookQuadDrawerFlush),
                                   &orig, g_qdStubPage, g_qdStubUsed,
                                   logFn, "QuadDrawer::flush")) {
        return false;
    }
    g_origQuadFlush = reinterpret_cast<FnQuadFlush>(orig);
    protectExecStubReadOnly(g_qdStubPage);
    g_qdHookInstalled = true;
    return true;
}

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

void* findObjectNoChain(NameTreeContainer* self, void* sys, const char* path,
                        const char* sep, size_t prefixLen);

PR_HOOK_ALIGN void* __fastcall hookFindObject(NameTreeContainer* self, void* /*edx*/, void* sys, const char* path);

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

    // Path contains a container separator: check leading sub-containers only.
    // Call findObjectNoChain for hooked container nodes to avoid O(K^2)/O(K^D)
    // redundant sibling-chain walks through cur->next on multi-segment misses.
    const size_t prefixLen = static_cast<size_t>(sep - path);
    for (NameTreeNode* cur = self->m_children; cur && !getNodeObject(cur); cur = cur->next) {
        if (!isNodeContainer(cur)) continue;
        void* fnFindPtr = cur->vptr[0x40 / 4];
        if (fnFindPtr == reinterpret_cast<void*>(&hookFindObject)) {
            void* found = findObjectNoChain(reinterpret_cast<NameTreeContainer*>(cur), sys, path, sep, prefixLen);
            if (found) return found;
        } else {
            auto fnFind = reinterpret_cast<FnNodeFindObj>(fnFindPtr);
            void* found = fnFind(cur, sys, path);
            if (found) return found;
        }
    }
    ++g_findMisses;
    return nullptr;
}

void* findObjectNoChain(NameTreeContainer* self, void* sys, const char* path,
                        const char* sep, size_t prefixLen) {
    if (!self->m_children) return nullptr;
    if (!self->m_name) {
        return searchChildren(self, sys, path);
    }
    if (sep && std::strlen(self->m_name) == prefixLen &&
        std::memcmp(self->m_name, path, prefixLen) == 0) {
        return searchChildren(self, sys, sep + 1);
    }
    return nullptr;
}

PR_HOOK_ALIGN void* __fastcall hookFindObject(NameTreeContainer* self, void* /*edx*/, void* sys, const char* path) {
    if (!path) return nullptr;
    const char* sep = findSep(path);
    const size_t prefixLen = sep ? static_cast<size_t>(sep - path) : 0u;
    void* obj = findObjectNoChain(self, sys, path, sep, prefixLen);
    if (obj) return obj;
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
        if (patchSlotExpected(&vtCont[10], expInsert,    reinterpret_cast<void*>(&hookInsert),         nullptr, logFn, "NameTreeCont::insert")) ++ok;
        if (patchSlotExpected(&vtCont[12], expEraseObj,  reinterpret_cast<void*>(&hookEraseObject),    reinterpret_cast<void**>(&g_origEraseObj), logFn, "NameTreeCont::eraseObj")) ++ok;
        if (patchSlotExpected(&vtCont[13], expEraseNode, reinterpret_cast<void*>(&hookEraseNode),      reinterpret_cast<void**>(&g_origEraseNode), logFn, "NameTreeCont::eraseNode")) ++ok;
        if (patchSlotExpected(&vtCont[15], expContClose, reinterpret_cast<void*>(&hookContainerClose), reinterpret_cast<void**>(&g_origContainerClose), logFn, "NameTreeCont::close")) ++ok;
        if (patchSlotExpected(&vtCont[16], expFindObj,   reinterpret_cast<void*>(&hookFindObject),     nullptr, logFn, "NameTreeCont::findObj")) ++ok;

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
                                  nullptr,
                                  logFn, "Ref2::preRender")) ++h2Ok;
            if (patchSlotExpected(reinterpret_cast<void**>(vtRef2 + 0xB4),
                                  reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_Ref2_PostRender),
                                  reinterpret_cast<void*>(&hookRef2PostRender),
                                  nullptr,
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

        const bool qdOk = installQuadDrawerBypass(logFn);
        g_hInstalled = (h2Ok > 0 || h3Ok > 0 || h4Ok > 0 || qdOk);
        if (logFn) {
            logFn("hud_render installed: H2=%d/2(close=%d) H3=%d/4 H4=%d/4 quadDirect=%d",
                  h2Ok, closeHooked ? 1 : 0, h3Ok, h4Ok, qdOk ? 1 : 0);
        }
    }

    g_installed = g_l8Installed || g_hInstalled;
    return g_installed;
}

void resetHudOptCaches() {
    ++g_ref2CloseGen;
    g_cachedQuadDrawer = nullptr;
    clearQuadDrawerCaches();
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
        logFn("hud_render: quadHit=%llu boolSkip=%llu updCullSkip=%llu rndCullSkip=%llu quadDirect=%llu quadFb=%llu",
              static_cast<unsigned long long>(g_hudQuadCacheHit),
              static_cast<unsigned long long>(g_hudBoolSkip),
              static_cast<unsigned long long>(g_hudUpdCullSkip),
              static_cast<unsigned long long>(g_hudRndCullSkip),
              static_cast<unsigned long long>(g_hudQuadDirect),
              static_cast<unsigned long long>(g_hudQuadFb));
    }
}

} // namespace propti
