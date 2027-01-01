#include "disconnect_opt.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "timing.h"

namespace propti {

namespace {

// ---------------------------------------------------------------------------
// D1: O(N) ObjectTemplateManager::deleteAll(true)
// ---------------------------------------------------------------------------
constexpr uint32_t kFlagRuntimeCreated = 0x4000u;

// Verified ObjectTemplateManager layout offsets (PRBF2.exe v1.9.0.1)
constexpr uintptr_t kOffTree         = 0x0C; // VC7.1 std::map<uint32_t, IObjectTemplate*> (_Myhead +0x10, _Mysize +0x14)
constexpr uintptr_t kOffFolders      = 0x18; // VC7.1 std::map<uint32_t, VC71String> (_Myhead +0x1C, _Mysize +0x20)
constexpr uintptr_t kOffIdCounter    = 0x24; // uint32_t m_objectTemplateIdCounter
// +0x28 is m_soundObjectTemplateIdCounter (MUST NOT be reset)
constexpr uintptr_t kOffListHead     = 0x34; // m_globalTemplateList._Myhead
constexpr uintptr_t kOffListSize     = 0x38; // m_globalTemplateList._Mysize
constexpr uintptr_t kOffNameHashes   = 0x3C; // Hash m_objTemplateNameHashes
constexpr uintptr_t kOffActiveTmpl   = 0x54; // IObjectTemplate* m_activeTemplate

// Verified RB-tree _Isnil byte offsets from disassembly (0x5D0879, 0x4D8369)
constexpr uintptr_t kOffTreeNodeIsNil   = 0x15;
constexpr uintptr_t kOffFolderNodeIsNil = 0x2D;

// Verified IObjectTemplate vtable slots
constexpr int kTmplSlotRelease  = 0x08 / 4;
constexpr int kTmplSlotGetName  = 0x28 / 4;
constexpr int kTmplSlotGetId    = 0x40 / 4;
constexpr int kTmplSlotGetFlags = 0x44 / 4;

struct ObjListNode {
    ObjListNode* next; // +0x00
    ObjListNode* prev; // +0x04
    void* val;         // +0x08 IObjectTemplate*
};
static_assert(sizeof(ObjListNode) == 12, "ObjListNode must be 12 bytes on x86-32");

using FnDeleteAll   = void(__thiscall*)(void* self, uint8_t onlyRuntimeCreated);
using FnOpDelete    = void(__cdecl*)(void* ptr);
using FnHashRemove  = uint8_t(__thiscall*)(void* hash, const VC71String* name);
using FnHashClear   = void(__thiscall*)(void* hash);
using FnTreeErase   = uint32_t(__thiscall*)(void* tree, const uint32_t* pId);
using FnTreeClear   = void(__thiscall*)(void* tree, void* rootNode);
using FnFolderErase = void(__thiscall*)(void* map, const uint32_t* pId);
using FnFolderClear = void(__thiscall*)(void* map, void* rootNode);

using FnTmplRelease  = void(__thiscall*)(void* tmpl);
using FnTmplGetName  = const VC71String*(__thiscall*)(void* tmpl);
using FnTmplGetId    = uint32_t(__thiscall*)(void* tmpl);
using FnTmplGetFlags = uint32_t(__thiscall*)(void* tmpl);

FnDeleteAll   g_origDeleteAll = nullptr;
FnOpDelete    g_fnOpDelete    = nullptr;
FnHashRemove  g_fnHashRemove  = nullptr;
FnHashClear   g_fnHashClear   = nullptr;
FnTreeErase   g_fnTreeErase   = nullptr;
FnTreeClear   g_fnTreeClear   = nullptr;
FnFolderErase g_fnFolderErase = nullptr;
FnFolderClear g_fnFolderClear = nullptr;

// ---------------------------------------------------------------------------
// D2: Interruptible 20 ms select() wakeup in net client/server threads
// ---------------------------------------------------------------------------
constexpr uint32_t kSelectSliceUs    = 20000u; // 20 ms
constexpr uint32_t kSelectMaxTotalMs = 3000u;  // matches retail 3.0f timeout
constexpr size_t   kWinFdSetMax      = 64u;
constexpr uintptr_t kOffNetClientStop      = 0x118; // NetClient::m_stopRequested
constexpr uintptr_t kOffNetServerThreadPtr = 0x08;  // NetServerThread::m_server
constexpr uintptr_t kOffNetServerStop      = 0x570; // NetServer::m_stopRequested
constexpr uintptr_t kOffISocketHandle      = 0x04;  // ISocket::m_socket

struct WinFdSet {
    uint32_t  fd_count;
    uintptr_t fd_array[kWinFdSetMax];
};
static_assert(sizeof(WinFdSet) == 4 + 64 * 4, "WinFdSet layout mismatch on x86-32");

struct WinTimeVal {
    int32_t tv_sec;
    int32_t tv_usec;
};
static_assert(sizeof(WinTimeVal) == 8, "WinTimeVal layout mismatch on x86-32");

using FnWs2Select = int(__stdcall*)(int nfds, void* readfds, void* writefds,
                                    void* exceptfds, const void* timeout);

FnWs2Select g_fnSelect = nullptr;
uint8_t*    g_stubPage = nullptr;
size_t      g_stubUsed = 0u;

// ---------------------------------------------------------------------------
// Shared state & telemetry
// ---------------------------------------------------------------------------
bool  g_installedD1 = false;
bool  g_installedD2 = false;
LogFn g_logFn       = nullptr;

std::atomic<bool> g_inDeleteAll{false};

struct UniquePtrList {
    std::vector<void*> items;
    std::vector<void*> table;
    size_t mask = 0u;

    void reserve(size_t n) {
        items.reserve(n);
        size_t cap = 16u;
        while (cap < n * 2u && cap < (size_t{1} << 24)) {
            cap <<= 1u;
        }
        table.assign(cap, nullptr);
        mask = cap - 1u;
    }

    bool pushUnique(void* p) {
        if (!p) return false;
        if (table.empty() || (items.size() + 1u) * 2u > table.size()) {
            rehash(table.empty() ? 64u : table.size() * 2u);
        }
        size_t idx = hashPtr(p) & mask;
        while (table[idx] != nullptr) {
            if (table[idx] == p) return false;
            idx = (idx + 1u) & mask;
        }
        table[idx] = p;
        items.push_back(p);
        return true;
    }

private:
    static size_t hashPtr(void* p) noexcept {
        uint32_t x = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(p) >> 3);
        x = (x ^ (x >> 16)) * 0x45D9F3Bu;
        x = (x ^ (x >> 16)) * 0x45D9F3Bu;
        return x ^ (x >> 16);
    }

    void rehash(size_t newCap) {
        table.assign(newCap, nullptr);
        mask = newCap - 1u;
        for (void* p : items) {
            size_t idx = hashPtr(p) & mask;
            while (table[idx] != nullptr) idx = (idx + 1u) & mask;
            table[idx] = p;
        }
    }
};

struct DeleteAllGuard {
    std::atomic<bool>& flag;
    ~DeleteAllGuard() { flag.store(false, std::memory_order_release); }
};

std::atomic<uint64_t> g_statDeleteAllCalls{0};
std::atomic<uint64_t> g_statBulkClears{0};
std::atomic<uint64_t> g_statSelectiveClears{0};
std::atomic<uint64_t> g_statTemplatesDeleted{0};
std::atomic<uint64_t> g_statTotalQpcTicks{0};

std::atomic<uint64_t> g_statClientSleeps{0};
std::atomic<uint64_t> g_statServerSleeps{0};
std::atomic<uint64_t> g_statEarlyWakes{0};

template <typename FnClear>
void resetVc71Map(uint8_t* mapPtr, uintptr_t isNilOff, FnClear fnClear) {
    auto* head = *reinterpret_cast<Vc71TreeNode**>(mapPtr + 0x04);
    if (!head || !isReadable(head, isNilOff + 1u)) return;

    Vc71TreeNode* root = head->parent;
    if (root && root != head && isReadable(root, isNilOff + 1u)) {
        const uint8_t isNil = *reinterpret_cast<const uint8_t*>(
            reinterpret_cast<const uint8_t*>(root) + isNilOff);
        if (isNil == 0u) {
            fnClear(mapPtr, root);
        }
    }
    head->parent = head;
    head->left   = head;
    head->right  = head;
    *reinterpret_cast<uint32_t*>(mapPtr + 0x08) = 0u;
}

PR_HOOK_ALIGN void __fastcall hookObjTmplDeleteAll(void* self, void* /*edx*/,
                                                   uint8_t onlyRuntimeCreated) {
    if (!onlyRuntimeCreated || !self || !isReadable(self, kOffActiveTmpl + sizeof(void*))) {
        g_origDeleteAll(self, onlyRuntimeCreated);
        return;
    }
    if (g_inDeleteAll.exchange(true, std::memory_order_acq_rel)) {
        g_origDeleteAll(self, onlyRuntimeCreated);
        return;
    }
    DeleteAllGuard reentrancyGuard{g_inDeleteAll};

    auto* base = static_cast<uint8_t*>(self);
    auto* listHead = *reinterpret_cast<ObjListNode**>(base + kOffListHead);
    auto* listSizePtr = reinterpret_cast<uint32_t*>(base + kOffListSize);
    auto* activeTmplPtr = reinterpret_cast<void**>(base + kOffActiveTmpl);
    auto* idCounterPtr = reinterpret_cast<uint32_t*>(base + kOffIdCounter);

    if (!listHead || !isReadable(listHead, sizeof(ObjListNode))) {
        g_origDeleteAll(self, onlyRuntimeCreated);
        return;
    }

    const int64_t t0 = qpcNow();
    const uint32_t initialSize = *listSizePtr;

    // Fast exit for an already-empty list (matches retail 0x730830).
    if (listHead->next == listHead) {
        *activeTmplPtr = nullptr;
        *idCounterPtr = 0u;
        const int64_t dt = qpcNow() - t0;
        const uint64_t callIdx = g_statDeleteAllCalls.fetch_add(1u, std::memory_order_relaxed) + 1u;
        if (dt > 0) g_statTotalQpcTicks.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
        if (g_logFn && callIdx <= 16u) {
            g_logFn("D1 deleteAll(true): mode=empty deleted=0 elapsed=%.2fms", qpcToMs(dt));
        }
        return;
    }

    // Pre-scan m_globalTemplateList once to validate integrity, detect bulk-clear eligibility,
    // and record flagged templates in a packed bitset so selective pass 2 skips getFlags().
    const uint32_t maxIters = (initialSize <= UINT32_MAX - 64u) ? (initialSize + 64u) : UINT32_MAX;
    uint32_t nodeCount = 0u;
    uint32_t flaggedCount = 0u;
    bool allFlagged = true;

    ReadRangeCache nodeCache;
    ReadRangeCache tmplCache;
    ReadRangeCache vtCache;

    std::vector<uint64_t> flaggedBits;
    if (initialSize > 0u && initialSize <= (1u << 24)) {
        flaggedBits.reserve((initialSize + 63u) >> 6u);
    }

    ObjListNode* cur = listHead->next;
    while (cur != listHead) {
        if (nodeCount >= maxIters || !cur || !nodeCache.isReadable(cur, sizeof(ObjListNode))) {
            g_origDeleteAll(self, onlyRuntimeCreated);
            return;
        }
        const uint32_t idx = nodeCount++;
        const uint32_t wordIdx = idx >> 6u;
        if (wordIdx >= flaggedBits.size()) {
            flaggedBits.push_back(0u);
        }
        void* tmpl = cur->val;
        if (!tmpl || !tmplCache.isReadable(tmpl, sizeof(void*))) {
            allFlagged = false;
        } else {
            void** vt = vtblOf(tmpl);
            if (!vt || !vtCache.isReadable(&vt[kTmplSlotGetFlags], sizeof(void*))) {
                g_origDeleteAll(self, onlyRuntimeCreated);
                return;
            }
            auto getFlags = reinterpret_cast<FnTmplGetFlags>(vt[kTmplSlotGetFlags]);
            if ((getFlags(tmpl) & kFlagRuntimeCreated) != 0u) {
                ++flaggedCount;
                flaggedBits[wordIdx] |= (uint64_t{1} << (idx & 63u));
            } else {
                allFlagged = false;
            }
        }
        cur = cur->next;
    }

    UniquePtrList toRelease;
    uint32_t deletedCount = 0u;
    const char* mode = "selective";

    if (allFlagged) {
        // Bulk-clear O(N) path: unlink/free list, bulk-clear hash & both trees, reset fields, then release().
        mode = "bulk";
        toRelease.reserve(nodeCount);

        cur = listHead->next;
        while (cur != listHead) {
            ObjListNode* next = cur->next;
            if (cur->val) toRelease.pushUnique(cur->val);
            g_fnOpDelete(cur);
            cur = next;
        }
        listHead->next = listHead;
        listHead->prev = listHead;
        *listSizePtr = 0u;

        g_fnHashClear(base + kOffNameHashes);
        resetVc71Map(base + kOffFolders, kOffFolderNodeIsNil, g_fnFolderClear);
        resetVc71Map(base + kOffTree, kOffTreeNodeIsNil, g_fnTreeClear);

        *activeTmplPtr = nullptr;
        *idCounterPtr = 0u;

        for (void* tmpl : toRelease.items) {
            void** vt = vtblOf(tmpl);
            auto release = reinterpret_cast<FnTmplRelease>(vt[kTmplSlotRelease]);
            release(tmpl);
        }
        deletedCount = static_cast<uint32_t>(toRelease.items.size());
        g_statBulkClears.fetch_add(1u, std::memory_order_relaxed);
    } else {
        // Selective O(N) path: unlink in O(1) instead of retail's O(N^2) std::list::remove.
        toRelease.reserve(flaggedCount);

        uint32_t idx = 0u;
        cur = listHead->next;
        while (cur != listHead) {
            ObjListNode* next = cur->next;
            void* tmpl = cur->val;
            const bool remove = (idx < nodeCount) &&
                                ((flaggedBits[idx >> 6u] & (uint64_t{1} << (idx & 63u))) != 0u);
            ++idx;
            if (remove) {
                if (tmpl == *activeTmplPtr) {
                    *activeTmplPtr = nullptr;
                }
                cur->prev->next = cur->next;
                cur->next->prev = cur->prev;
                if (*listSizePtr > 0u) --(*listSizePtr);
                g_fnOpDelete(cur);

                if (toRelease.pushUnique(tmpl)) {
                    void** vt = vtblOf(tmpl);
                    auto getName = reinterpret_cast<FnTmplGetName>(vt[kTmplSlotGetName]);
                    auto getId   = reinterpret_cast<FnTmplGetId>(vt[kTmplSlotGetId]);

                    const VC71String* name = getName(tmpl);
                    if (name) {
                        g_fnHashRemove(base + kOffNameHashes, name);
                    }
                    const uint32_t id = getId(tmpl);
                    g_fnTreeErase(base + kOffTree, &id);
                    g_fnFolderErase(base + kOffFolders, &id);
                }
            }
            cur = next;
        }

        *activeTmplPtr = nullptr;
        *idCounterPtr = 0u;

        for (void* tmpl : toRelease.items) {
            void** vt = vtblOf(tmpl);
            auto release = reinterpret_cast<FnTmplRelease>(vt[kTmplSlotRelease]);
            release(tmpl);
        }
        deletedCount = static_cast<uint32_t>(toRelease.items.size());
        g_statSelectiveClears.fetch_add(1u, std::memory_order_relaxed);
    }

    const int64_t dt = qpcNow() - t0;
    const uint64_t callIdx = g_statDeleteAllCalls.fetch_add(1u, std::memory_order_relaxed) + 1u;
    g_statTemplatesDeleted.fetch_add(deletedCount, std::memory_order_relaxed);
    if (dt > 0) g_statTotalQpcTicks.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);

    if (g_logFn && callIdx <= 16u) {
        g_logFn("D1 deleteAll(true): mode=%s deleted=%u/%u elapsed=%.2fms",
                mode, deletedCount, nodeCount, qpcToMs(dt));
    }
}

void sleepInterruptibleFallback(const volatile uint8_t* stopFlag, uint32_t maxMs) {
    uint32_t slept = 0u;
    while (slept < maxMs) {
        if (stopFlag && *stopFlag != 0u) {
            g_statEarlyWakes.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        Sleep(1u);
        ++slept;
    }
}

void interruptibleSelectSleep(const VC71Vector<void*>* sockVec,
                              const volatile uint8_t* stopFlag,
                              uint32_t maxTotalMs) {
    if (!g_fnSelect || !sockVec || !stopFlag || !isReadable(sockVec, sizeof(VC71Vector<void*>))) {
        sleepInterruptibleFallback(stopFlag, 5u);
        return;
    }
    if (*stopFlag != 0u) {
        g_statEarlyWakes.fetch_add(1u, std::memory_order_relaxed);
        return;
    }

    void* const* first = sockVec->first;
    void* const* last  = sockVec->last;
    if (!first || !last || last <= first) {
        sleepInterruptibleFallback(stopFlag, 5u);
        return;
    }
    const size_t nPtrs = static_cast<size_t>(last - first);
    if (nPtrs > 4096u || !isReadable(first, nPtrs * sizeof(void*))) {
        sleepInterruptibleFallback(stopFlag, 5u);
        return;
    }

    uintptr_t sockets[kWinFdSetMax];
    uint32_t sockCount = 0u;
    for (size_t i = 0u; i < nPtrs && sockCount < kWinFdSetMax; ++i) {
        const auto* iso = static_cast<const uint8_t*>(first[i]);
        if (!iso || !isReadable(iso + kOffISocketHandle, sizeof(uintptr_t))) continue;
        const uintptr_t s = *reinterpret_cast<const uintptr_t*>(iso + kOffISocketHandle);
        if (s == 0u || s == ~uintptr_t{0}) continue;
        bool dup = false;
        for (uint32_t j = 0u; j < sockCount; ++j) {
            if (sockets[j] == s) {
                dup = true;
                break;
            }
        }
        if (!dup) sockets[sockCount++] = s;
    }
    if (sockCount == 0u) {
        sleepInterruptibleFallback(stopFlag, 5u);
        return;
    }

    const int64_t freq = qpcFreq();
    const int64_t budgetTicks = (freq * static_cast<int64_t>(maxTotalMs)) / 1000;
    const int64_t deadline = qpcNow() + budgetTicks;
    const int64_t sliceTicks = (freq * static_cast<int64_t>(kSelectSliceUs)) / 1000000;
    for (;;) {
        if (*stopFlag != 0u) {
            g_statEarlyWakes.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        const int64_t remainingTicks = deadline - qpcNow();
        if (remainingTicks <= 0) {
            return;
        }
        int32_t sliceUs = static_cast<int32_t>(kSelectSliceUs);
        if (remainingTicks < sliceTicks) {
            const int64_t remUs = static_cast<int64_t>(
                (static_cast<double>(remainingTicks) * 1000000.0) / static_cast<double>(freq));
            if (remUs <= 0) {
                return;
            }
            sliceUs = static_cast<int32_t>(remUs);
        }

        WinFdSet readfds;
        readfds.fd_count = sockCount;
        std::memcpy(readfds.fd_array, sockets, sockCount * sizeof(uintptr_t));

        WinTimeVal tv{0, sliceUs};
        const int rc = g_fnSelect(0, &readfds, nullptr, nullptr, &tv);
        if (rc < 0) {
            sleepInterruptibleFallback(stopFlag, 5u);
            return;
        }
        if (rc > 0) {
            return;
        }
        if (*stopFlag != 0u) {
            g_statEarlyWakes.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
    }
}

PR_HOOK_ALIGN void __stdcall netClientSleepHook(void* netClient, const void* sockVec) {
    g_statClientSleeps.fetch_add(1u, std::memory_order_relaxed);
    if (!netClient) return;
    const auto* stopFlag = static_cast<const volatile uint8_t*>(netClient) + kOffNetClientStop;
    if (!isReadable(const_cast<const uint8_t*>(stopFlag), 1u)) return;
    interruptibleSelectSleep(static_cast<const VC71Vector<void*>*>(sockVec),
                             stopFlag, kSelectMaxTotalMs);
}

PR_HOOK_ALIGN void __stdcall netServerSleepHook(void* netServerThread, const void* sockVec) {
    g_statServerSleeps.fetch_add(1u, std::memory_order_relaxed);
    if (!netServerThread) return;
    const auto* base = static_cast<const uint8_t*>(netServerThread);
    if (!isReadable(base + kOffNetServerThreadPtr, sizeof(void*))) return;
    const auto* server = *reinterpret_cast<const uint8_t* const*>(base + kOffNetServerThreadPtr);
    if (!server || !isReadable(server + kOffNetServerStop, 1u)) return;
    const volatile uint8_t* stopFlag = server + kOffNetServerStop;
    interruptibleSelectSleep(static_cast<const VC71Vector<void*>*>(sockVec),
                             stopFlag, kSelectMaxTotalMs);
}

uint8_t* emitSleepStub(uint8_t ebpDisp, const void* targetHook) {
    // 11-byte stub:
    //   8D 45 <disp>  lea eax, [ebp + disp]  (3 bytes: 0..2)
    //   50            push eax               (1 byte:  3)
    //   56            push esi               (1 byte:  4)
    //   E8 <rel32>    call targetHook        (5 bytes: 5..9, __stdcall cleans 8 bytes)
    //   C3            ret                    (1 byte:  10)
    constexpr size_t kStubSize = 11u;
    uint8_t* stub = allocExecStub(g_stubPage, g_stubUsed, kStubSize, 16u);
    if (!stub) return nullptr;
    stub[0] = 0x8D;
    stub[1] = 0x45;
    stub[2] = ebpDisp;
    stub[3] = 0x50;
    stub[4] = 0x56;
    writeRel32Instr(stub + 5, 0xE8, 5u, targetHook);
    stub[10] = 0xC3;
    return stub;
}

void installD1(uint8_t* exeBase, LogFn logFn) {
    using namespace proffsets::exe;

    static const uint8_t kExpectedPrologue[7] = {0x55, 0x8B, 0xEC, 0x80, 0x7D, 0x08, 0x00};
    uint8_t* fnDeleteAll = exeBase + kFn_ObjTmplMgr_DeleteAll;
    if (!isReadable(fnDeleteAll, sizeof(kExpectedPrologue)) ||
        std::memcmp(fnDeleteAll, kExpectedPrologue, sizeof(kExpectedPrologue)) != 0) {
        if (logFn) logFn("D1 fast_disconnect: deleteAll prologue mismatch at %p, skipping", fnDeleteAll);
        return;
    }

    g_fnOpDelete    = reinterpret_cast<FnOpDelete>(exeBase + kFn_Exe_OpDelete);
    g_fnHashRemove  = reinterpret_cast<FnHashRemove>(exeBase + kFn_ObjTmplMgr_HashRemove);
    g_fnHashClear   = reinterpret_cast<FnHashClear>(exeBase + kFn_ObjTmplMgr_HashClear);
    g_fnTreeErase   = reinterpret_cast<FnTreeErase>(exeBase + kFn_ObjTmplMgr_TreeErase);
    g_fnTreeClear   = reinterpret_cast<FnTreeClear>(exeBase + kFn_ObjTmplMgr_TreeClear);
    g_fnFolderErase = reinterpret_cast<FnFolderErase>(exeBase + kFn_ObjTmplMgr_FolderErase);
    g_fnFolderClear = reinterpret_cast<FnFolderClear>(exeBase + kFn_ObjTmplMgr_FolderClear);

    auto** vtbl = reinterpret_cast<void**>(exeBase + kVtable_ObjectTemplateManager);
    if (patchVtableSlotRva(vtbl, static_cast<size_t>(kSlot_ObjTmplMgr_DeleteAll),
                           exeBase, kFn_ObjTmplMgr_DeleteAll,
                           reinterpret_cast<const void*>(&hookObjTmplDeleteAll),
                           reinterpret_cast<void**>(&g_origDeleteAll),
                           logFn, "ObjTmplMgr::deleteAll")) {
        g_installedD1 = true;
        if (logFn) {
            logFn("D1 fast_disconnect: installed O(N) ObjectTemplateManager::deleteAll(true) (vtbl=%p)", vtbl);
        }
    }
}

void installD2(uint8_t* exeBase, LogFn logFn) {
    using namespace proffsets::exe;

    void** iatSelect = reinterpret_cast<void**>(exeBase + kIat_Ws2_Select);
    if (!isReadable(iatSelect, sizeof(void*)) || !*iatSelect) {
        if (logFn) logFn("D2 fast_disconnect: WS2_32!select IAT slot unreadable/null, skipping");
        return;
    }
    g_fnSelect = reinterpret_cast<FnWs2Select>(*iatSelect);

    // Client: 68 00 00 40 40 | 8D 55 F0 | 52 | FF 50 20
    static const uint8_t kClientExpected[12] = {
        0x68, 0x00, 0x00, 0x40, 0x40,
        0x8D, 0x55, 0xF0,
        0x52,
        0xFF, 0x50, 0x20,
    };
    // Server: 68 00 00 40 40 | 8D 45 EC | 50 | FF 52 20
    static const uint8_t kServerExpected[12] = {
        0x68, 0x00, 0x00, 0x40, 0x40,
        0x8D, 0x45, 0xEC,
        0x50,
        0xFF, 0x52, 0x20,
    };

    uint8_t* clientSite = exeBase + kPatch_NetClient_SleepCall;
    uint8_t* serverSite = exeBase + kPatch_NetServer_SleepCall;

    const bool clientMatch = isReadable(clientSite, sizeof(kClientExpected)) &&
                             std::memcmp(clientSite, kClientExpected, sizeof(kClientExpected)) == 0;
    const bool serverMatch = isReadable(serverSite, sizeof(kServerExpected)) &&
                             std::memcmp(serverSite, kServerExpected, sizeof(kServerExpected)) == 0;
    if (!clientMatch && !serverMatch) {
        if (logFn) logFn("D2 fast_disconnect: net sleep call sites mismatched, skipping");
        return;
    }

    uint8_t* clientStub = clientMatch
        ? emitSleepStub(0xF0, reinterpret_cast<const void*>(&netClientSleepHook))
        : nullptr;
    uint8_t* serverStub = serverMatch
        ? emitSleepStub(0xEC, reinterpret_cast<const void*>(&netServerSleepHook))
        : nullptr;

    if (!clientStub && !serverStub) {
        if (logFn) logFn("D2 fast_disconnect: failed to allocate exec stub page, skipping");
        return;
    }

    FlushInstructionCache(GetCurrentProcess(), g_stubPage, g_stubUsed);
    protectExecStubReadOnly(g_stubPage);

    int patched = 0;
    if (clientStub && patchBytesToCall(clientSite, kClientExpected, sizeof(kClientExpected),
                                       clientStub, logFn, "NetClient::sleep")) {
        ++patched;
    }
    if (serverStub && patchBytesToCall(serverSite, kServerExpected, sizeof(kServerExpected),
                                       serverStub, logFn, "NetServer::sleep")) {
        ++patched;
    }

    g_installedD2 = (patched > 0);
    if (logFn) {
        logFn("D2 fast_disconnect: patched %d/2 net select() wakeups (select=%p)",
              patched, reinterpret_cast<void*>(g_fnSelect));
    }
}

} // namespace

void installDisconnectOptHooks(HMODULE exeMod, const Config& cfg, LogFn logFn) {
    if (!cfg.optFastDisconnect || !exeMod || (g_installedD1 && g_installedD2)) return;

    g_logFn = logFn;
    auto* exeBase = reinterpret_cast<uint8_t*>(exeMod);

    if (!g_installedD1) installD1(exeBase, logFn);
    if (!g_installedD2) installD2(exeBase, logFn);
}

void logDisconnectOptStats(LogFn logFn) {
    if (!logFn || (!g_installedD1 && !g_installedD2)) return;
    const uint64_t totalTicks = g_statTotalQpcTicks.load(std::memory_order_relaxed);
    logFn("D1/D2 fast_disconnect stats: deleteAll(calls=%llu bulk=%llu selective=%llu deleted=%llu total=%.2fms) | netSleep(client=%llu server=%llu earlyWakes=%llu)",
          static_cast<unsigned long long>(g_statDeleteAllCalls.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_statBulkClears.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_statSelectiveClears.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_statTemplatesDeleted.load(std::memory_order_relaxed)),
          qpcToMs(static_cast<int64_t>(totalTicks)),
          static_cast<unsigned long long>(g_statClientSleeps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_statServerSleeps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_statEarlyWakes.load(std::memory_order_relaxed)));
}

} // namespace propti
