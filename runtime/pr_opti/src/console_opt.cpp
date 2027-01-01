#include "console_opt.h"

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "tex_prefetch_opt.h"
#include "timing.h"

namespace propti {

namespace {

using FnExecLine = void(__thiscall*)(
    void* self, const VC71String* cmd, VC71String* out,
    bool outputToConsole, bool outputError, bool addToHistory,
    bool suppressEcho, bool fullAccess);

using FnHandleCmd = int(__thiscall*)(void* self, const VC71String* line, VC71String* out, int access);
using FnPushLevel = bool(__thiscall*)(void* self);
using FnPopLevel = bool(__thiscall*)(void* self);
using FnEvalCond = bool(__thiscall*)(
    void* self, const VC71String* a0, const VC71String* a1, const VC71String* a2,
    bool* outResult, VC71String* outErr);
using FnGetVar = bool(__thiscall*)(void* self, const VC71String* name, VC71String* outVal);
using FnEchoLine = void(__thiscall*)(void* self, const VC71String* msg);
using FnStrCtor = void(__thiscall*)(VC71String* s);
using FnStrDtor = void(__thiscall*)(VC71String* s);
using FnStrAssignCStr = VC71String*(__thiscall*)(VC71String* s, const char* cstr);
using FnStrAppendStr = VC71String*(__thiscall*)(VC71String* s, const VC71String* other);

using FnCoGetInt = int(__thiscall*)(void* co);
using FnCoGetBool = bool(__thiscall*)(void* co);
using FnCoGetPtr = void*(__thiscall*)(void* co);
using FnCoExecute = VC71String*(__thiscall*)(void* co, VC71String* retBuf, VC71String* args, int argCount);
using FnCoRegUnreg = bool(__thiscall*)(void* self, void* list);
using FnCmdHook = bool(__fastcall*)(const char* line, size_t len);

inline bool invokeCmdHook(FnCmdHook cmdHook, const char* lp, size_t len) {
    if (!cmdHook) return false;
    if (len < 1020u) {
        char hookBuf[1024];
        std::memcpy(hookBuf, lp, len);
        hookBuf[len] = '\0';
        return cmdHook(hookBuf, len);
    }
    std::string hookStr(lp, len);
    return cmdHook(hookStr.c_str(), len);
}

// Verified retail PRBF2.exe v1.9.0.1 ConsoleObjects mutation RVAs (both __thiscall bool(list&), ret 0x4).
constexpr uintptr_t kFn_ConsoleObjects_Register   = 0x0C4030; // 0x004C4030
constexpr uintptr_t kFn_ConsoleObjects_Unregister = 0x0C4290; // 0x004C4290

struct ScratchFrame {
    bool inited = false;
    VC71String args[13];
    VC71String singleLine;
    VC71String resStr;
    VC71String varName;
};

constexpr int kMaxRecDepth = 16;
ScratchFrame g_frames[kMaxRecDepth];
int g_recDepth = 0;

struct RecDepthGuard {
    int& depth;
    int idx;
    explicit RecDepthGuard(int& d) : depth(d), idx(d++) {}
    ~RecDepthGuard() { --depth; }
    RecDepthGuard(const RecDepthGuard&) = delete;
    RecDepthGuard& operator=(const RecDepthGuard&) = delete;
};

uintptr_t g_exeBase = 0;
FnExecLine g_origExecLine = nullptr;
FnHandleCmd g_fnHandleCmd = nullptr;
FnPushLevel g_fnPushLevel = nullptr;
FnPopLevel g_fnPopLevel = nullptr;
FnEvalCond g_fnEvalCond = nullptr;
FnGetVar g_fnGetVar = nullptr;
FnStrCtor g_fnStrCtor = nullptr;
FnStrDtor g_fnStrDtor = nullptr;
FnStrAssignCStr g_fnStrAssignCStr = nullptr;
FnStrAppendStr g_fnStrAppendStr = nullptr;

// Multi-entry O(1) mirror of ConsoleObjects+0x0C (std::multimap<VC71String, ConsoleObject*, _stricmp>).
// 8B open-addressed slot table + compact entry array + contiguous lowercase key arena + obj list.
// Key is lowercased (objectName + methodName) with NO dot, matching retail ConsoleObjects.
constexpr uint32_t kCoEmptySlot = 0xFFFFFFFFu;

struct CoSlot {
    uint32_t hashTag  = 0u;
    uint32_t entryIdx = kCoEmptySlot;
};
static_assert(sizeof(CoSlot) == 8, "CoSlot must be 8 bytes");

struct CoEntry {
    uint64_t hash     = 0u; // FNV-1a 64-bit hash of lowercased key
    uint32_t keyOff   = 0u; // offset into keyArena
    uint32_t objStart = 0u; // offset into objs
    uint32_t objCount = 0u; // number of ConsoleObject* entries
    uint16_t keyLen   = 0u; // length in bytes (1..511)
    uint16_t pad      = 0u;
};

struct FlatCoIndex {
    std::vector<CoSlot>  slots;
    std::vector<CoEntry> entries;
    size_t mask = 0;
    std::vector<char>  keyArena;
    std::vector<void*> objs;

    void clear() {
        slots.clear();
        entries.clear();
        mask = 0;
        keyArena.clear();
        objs.clear();
    }
};

bool g_installed = false;
bool g_profileEnabled = false;
DWORD g_mainThreadId = 0u;
FnCoRegUnreg g_origCoRegister = nullptr;
FnCoRegUnreg g_origCoUnregister = nullptr;
uint8_t* g_coStubPage = nullptr;
size_t g_coStubUsed = 0u;
std::atomic<uint32_t> g_coMapGen{0u};
uint32_t g_indexedCoMapGen = 0xFFFFFFFFu;
void* g_indexedMgr = nullptr;
void* g_indexedMapHead = nullptr;
void* g_indexedMapRoot = nullptr;
void* g_indexedMapLeft = nullptr;
void* g_indexedMapRight = nullptr;
uint32_t g_indexedMapSize = 0xFFFFFFFFu;
uint32_t g_indexRebuilds = 0;
FlatCoIndex g_coIndex;

PR_HOOK_ALIGN bool __fastcall hookCoRegister(void* self, void* /*edx*/, void* list) {
    const bool ret = g_origCoRegister ? g_origCoRegister(self, list) : false;
    g_coMapGen.fetch_add(1u, std::memory_order_acq_rel);
    return ret;
}

PR_HOOK_ALIGN bool __fastcall hookCoUnregister(void* self, void* /*edx*/, void* list) {
    const bool ret = g_origCoUnregister ? g_origCoUnregister(self, list) : false;
    g_coMapGen.fetch_add(1u, std::memory_order_acq_rel);
    return ret;
}

inline uint64_t hashLowerConcat(const char* a, size_t na, const char* b, size_t nb) {
    uint64_t h = kFnv1a64Offset;
    for (size_t i = 0; i < na; ++i) {
        h ^= toLowerAscii(static_cast<unsigned char>(a[i]));
        h *= kFnv1a64Prime;
    }
    for (size_t i = 0; i < nb; ++i) {
        h ^= toLowerAscii(static_cast<unsigned char>(b[i]));
        h *= kFnv1a64Prime;
    }
    return h;
}

inline bool ieqConcat(const char* a, size_t na, const char* b, size_t nb,
                      const char* lowerKey, size_t lowerLen) {
    if (na + nb != lowerLen) return false;
    for (size_t i = 0; i < na; ++i) {
        if (static_cast<char>(toLowerAscii(static_cast<unsigned char>(a[i]))) != lowerKey[i]) return false;
    }
    for (size_t i = 0; i < nb; ++i) {
        if (static_cast<char>(toLowerAscii(static_cast<unsigned char>(b[i]))) != lowerKey[na + i]) return false;
    }
    return true;
}

uint64_t g_fastBlankRem = 0;
uint64_t g_fastCtrl = 0;
uint64_t g_fastUnknownCo = 0;
uint64_t g_fastExec = 0;
uint64_t g_cacheHits = 0;
uint64_t g_cacheMisses = 0;
uint64_t g_fallbacks = 0;
uint64_t g_fbDirectCmd = 0;
uint64_t g_fbFlag = 0;
uint64_t g_fbComp = 0;
uint64_t g_fbHook = 0;
uint64_t g_fbLevel = 0;
uint64_t g_fbLvlNull = 0;
uint64_t g_fbLvlWhile = 0;
uint64_t g_fbLvlIf = 0;
uint64_t g_fbNoDot = 0;
uint64_t g_fbNoDotIf = 0;
uint64_t g_fbNoDotRun = 0;
uint64_t g_fbNoDotVar = 0;
uint64_t g_fbVar = 0;
uint64_t g_fbCo = 0;
uint64_t g_fbOther = 0;
int64_t g_fastTicks = 0;
int64_t g_fbTicks = 0;

void ensureFrameInit(ScratchFrame& f) {
    if (f.inited) return;
    for (int i = 0; i < 13; ++i) g_fnStrCtor(&f.args[i]);
    g_fnStrCtor(&f.singleLine);
    g_fnStrCtor(&f.resStr);
    g_fnStrCtor(&f.varName);
    f.inited = true;
}

inline void assignVc71(VC71String& dst, const char* data, size_t len) {
    // In VC7.1 std::string the buffer is exclusively owned (never refcounted/COW).
    // Safe for both SSO (capacity < 16, 15 chars + NUL) and grown heap buffers (capacity >= 16).
    if (len <= dst.capacity && dst.capacity <= 65536u) {
        char* outBuf = (dst.capacity < 16u) ? dst.bx.buf : const_cast<char*>(dst.bx.ptr);
        if (outBuf) {
            if (len > 0) std::memcpy(outBuf, data, len);
            outBuf[len] = '\0';
            dst.size = static_cast<uint32_t>(len);
            return;
        }
    }
    if (len < 1024u) {
        char tmp[1024];
        if (len > 0) std::memcpy(tmp, data, len);
        tmp[len] = '\0';
        g_fnStrAssignCStr(&dst, tmp);
    } else {
        std::string tmp(data, len);
        g_fnStrAssignCStr(&dst, tmp.c_str());
    }
}

inline void clearVc71(VC71String& dst) {
    if (dst.capacity < 16u) {
        dst.bx.buf[0] = '\0';
        dst.size = 0;
    } else if (dst.bx.ptr) {
        const_cast<char*>(dst.bx.ptr)[0] = '\0';
        dst.size = 0;
    }
}

inline bool isSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline bool ieqRem(const char* p, size_t len) {
    if (len < 3) return false;
    if ((p[0] | 0x20) != 'r' || (p[1] | 0x20) != 'e' || (p[2] | 0x20) != 'm') return false;
    return len == 3 || isSpace(p[3]);
}

// Rebuild flat O(1) multi-entry hash index from ConsoleObjects+0x0C RB-tree whenever size changes.
bool ensureConsoleObjIndex() {
    auto** mgrPtr = reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_ConsoleObjects);
    if (!mgrPtr || !*mgrPtr) return false;
    void* mgr = *mgrPtr;
    auto* mb = reinterpret_cast<uint8_t*>(mgr);
    void* head = *reinterpret_cast<void**>(mb + proffsets::exe::kConsoleObjects_MapHeadOff);
    uint32_t mapSize = *reinterpret_cast<uint32_t*>(mb + proffsets::exe::kConsoleObjects_MapSizeOff);
    const uint32_t curGen = g_coMapGen.load(std::memory_order_acquire);
    if (curGen == g_indexedCoMapGen &&
        mgr == g_indexedMgr && head == g_indexedMapHead && mapSize == g_indexedMapSize) {
        if (!head) return false;
        auto* hLinks = reinterpret_cast<void* const*>(head);
        if (hLinks[0] == g_indexedMapLeft && hLinks[1] == g_indexedMapRoot &&
            hLinks[2] == g_indexedMapRight) {
            return true;
        }
    }
    void* curLeft = nullptr;
    void* curRoot = nullptr;
    void* curRight = nullptr;
    if (head && isReadable(head, 12)) {
        auto* hLinks = reinterpret_cast<void* const*>(head);
        curLeft = hLinks[0];
        curRoot = hLinks[1];
        curRight = hLinks[2];
    }
    if (!head || mapSize > 200000u) return false;
    const auto* mapHead = reinterpret_cast<const Vc71MapHead*>(
        mb + proffsets::exe::kConsoleObjects_MapHeadOff - offsetof(Vc71MapHead, head));
    if (!isReadable(mapHead, sizeof(Vc71MapHead))) return false;

    g_coIndex.clear();
    if (mapSize == 0) {
        g_indexedCoMapGen = curGen;
        g_indexedMgr = mgr;
        g_indexedMapHead = head;
        g_indexedMapLeft = curLeft;
        g_indexedMapRoot = curRoot;
        g_indexedMapRight = curRight;
        g_indexedMapSize = mapSize;
        ++g_indexRebuilds;
        return true;
    }

    const uint32_t maxNodes = mapSize + 16u;
    const size_t tableCap = nextPow2(static_cast<size_t>(maxNodes) * 2u, 64u);
    const size_t mask = tableCap - 1u;
    g_coIndex.slots.assign(tableCap, CoSlot{});
    g_coIndex.entries.reserve(mapSize);
    g_coIndex.mask = mask;
    if (g_coIndex.keyArena.capacity() < static_cast<size_t>(mapSize) * 16u) {
        g_coIndex.keyArena.reserve(static_cast<size_t>(mapSize) * 16u);
    }

    struct TempEntry {
        uint32_t entryIdx;
        void* co;
    };
    std::vector<TempEntry> temp;
    temp.reserve(mapSize);

    // In-order iterative traversal via shared walkVc71Tree (node+0x0C=VC71String key, +0x28=ConsoleObject*)
    walkVc71Tree(mapHead, maxNodes, [&](Vc71TreeNode* node) {
        auto* cur = reinterpret_cast<uint8_t*>(node);
        const auto* keyStr = reinterpret_cast<const VC71String*>(cur + 0x0C);
        void* co = *reinterpret_cast<void**>(cur + 0x28);
        if (!co) return;

        const char* ks = nullptr;
        size_t n = 0u;
        if (!readVc71StringView(keyStr, ks, n) || n == 0u || n >= 512u) return;

        char lowerBuf[512];
        for (size_t i = 0; i < n; ++i) {
            lowerBuf[i] = static_cast<char>(toLowerAscii(ks[i]));
        }
        const uint64_t h = fnv1a64(lowerBuf, n);
        const uint32_t tag = static_cast<uint32_t>(h ^ (h >> 32));
        size_t idx = static_cast<size_t>(h) & mask;
        uint32_t entryIdx = kCoEmptySlot;
        for (;;) {
            CoSlot& s = g_coIndex.slots[idx];
            if (s.entryIdx == kCoEmptySlot) {
                const uint32_t keyOff = static_cast<uint32_t>(g_coIndex.keyArena.size());
                g_coIndex.keyArena.insert(g_coIndex.keyArena.end(), lowerBuf, lowerBuf + n);
                entryIdx = static_cast<uint32_t>(g_coIndex.entries.size());
                CoEntry e;
                e.hash     = h;
                e.keyOff   = keyOff;
                e.objStart = 0u;
                e.objCount = 1u;
                e.keyLen   = static_cast<uint16_t>(n);
                e.pad      = 0u;
                g_coIndex.entries.push_back(e);
                s = CoSlot{tag, entryIdx};
                break;
            }
            if (s.hashTag == tag) {
                CoEntry& e = g_coIndex.entries[s.entryIdx];
                if (e.hash == h && e.keyLen == n &&
                    std::memcmp(g_coIndex.keyArena.data() + e.keyOff, lowerBuf, n) == 0) {
                    ++e.objCount;
                    entryIdx = s.entryIdx;
                    break;
                }
            }
            idx = (idx + 1u) & mask;
        }
        temp.push_back(TempEntry{entryIdx, co});
    });

    // Compact per-key ConsoleObject* lists into a single contiguous array, preserving in-order order.
    uint32_t offset = 0;
    for (CoEntry& e : g_coIndex.entries) {
        e.objStart = offset;
        offset += e.objCount;
        e.objCount = 0u;
    }
    g_coIndex.objs.resize(offset);
    for (const TempEntry& te : temp) {
        CoEntry& e = g_coIndex.entries[te.entryIdx];
        g_coIndex.objs[e.objStart + e.objCount++] = te.co;
    }

    g_indexedCoMapGen = curGen;
    g_indexedMgr = mgr;
    g_indexedMapHead = head;
    g_indexedMapLeft = curLeft;
    g_indexedMapRoot = curRoot;
    g_indexedMapRight = curRight;
    g_indexedMapSize = mapSize;
    ++g_indexRebuilds;
    return true;
}

void* findActiveInIndex(const char* obj, size_t objLen, const char* meth, size_t methLen) {
    if (g_coIndex.mask == 0) return nullptr;
    const size_t totalLen = objLen + methLen;
    if (totalLen == 0 || totalLen >= 512u) return nullptr;
    const uint64_t h = hashLowerConcat(obj, objLen, meth, methLen);
    const uint32_t tag = static_cast<uint32_t>(h ^ (h >> 32));
    size_t idx = static_cast<size_t>(h) & g_coIndex.mask;
    for (;;) {
        const CoSlot& s = g_coIndex.slots[idx];
        if (s.entryIdx == kCoEmptySlot) return nullptr;
        if (s.hashTag == tag) {
            const CoEntry& e = g_coIndex.entries[s.entryIdx];
            if (e.hash == h && e.keyLen == totalLen &&
                ieqConcat(obj, objLen, meth, methLen, g_coIndex.keyArena.data() + e.keyOff, e.keyLen)) {
                void* const* objPtr = g_coIndex.objs.data() + e.objStart;
                for (uint32_t i = 0; i < e.objCount; ++i) {
                    void* co = objPtr[i];
                    void** coVt = *reinterpret_cast<void***>(co);
                    auto fnIsActive = reinterpret_cast<FnCoGetBool>(coVt[0x2C / 4]);
                    if (fnIsActive(co)) return co;
                }
                return nullptr;
            }
        }
        idx = (idx + 1u) & g_coIndex.mask;
    }
}

// Exact mirror of retail ConsoleObjects::getConsoleObject (PRBF2.exe 0x4C3D60).
void* lookupConsoleObjFast(const char* obj, size_t objLen, const char* meth, size_t methLen) {
    void* co = findActiveInIndex(obj, objLen, meth, methLen);
    if (co) return co;

    if (methLen > 3) {
        if (ieqLit(meth, 3, "get", 3)) {
            co = findActiveInIndex(obj, objLen, meth + 3, methLen - 3);
            if (co) {
                void** coVt = *reinterpret_cast<void***>(co);
                auto fnGetType = reinterpret_cast<FnCoGetInt>(coVt[0x10 / 4]);
                int t = fnGetType(co);
                if (t == 1 || t == 3) return co;
            }
        }
        if (ieqLit(meth, 3, "set", 3)) {
            co = findActiveInIndex(obj, objLen, meth + 3, methLen - 3);
            if (co) {
                void** coVt = *reinterpret_cast<void***>(co);
                auto fnGetType = reinterpret_cast<FnCoGetInt>(coVt[0x10 / 4]);
                int t = fnGetType(co);
                if (t == 1 || t == 2) return co;
            }
        }
    }
    return nullptr;
}

// Count simple whitespace-separated args after first token (returns -1 if quotes/special syntax).
int countSimpleArgs(const char* line, size_t len, size_t startPos) {
    size_t i = startPos;
    int count = 0;
    while (i < len) {
        while (i < len && isSpace(line[i])) ++i;
        if (i >= len) break;
        if (line[i] == '"') {
            ++i;
            while (i < len && line[i] != '"') {
                if (line[i] == '\\') return -1;
                ++i;
            }
            if (i >= len) return -1;
            ++i;
        } else {
            while (i < len && !isSpace(line[i])) ++i;
        }
        ++count;
    }
    return count;
}

// Evaluate `if` or `elseIf` condition args (1..3 tokens) via OldConsole::evalCondition (0x69CB00).
// Resolves v_* via OldConsole::getVar (0x69D440); falls back on c_* or complex escapes/errors.
bool tryEvalCondTokens(void* self, const char* line, size_t len, size_t startPos,
                       ScratchFrame& frame, bool& outCond) {
    if (!g_fnEvalCond || !g_fnGetVar) return false;
    struct Span { const char* p; size_t n; bool quoted; };
    Span spans[3];
    int argc = 0;
    size_t i = startPos;
    while (i < len) {
        while (i < len && isSpace(line[i])) ++i;
        if (i >= len) break;
        if (argc >= 3) return false;
        if (line[i] == '"') {
            ++i;
            const char* st = line + i;
            while (i < len && line[i] != '"') {
                if (line[i] == '\\') return false;
                ++i;
            }
            if (i >= len) return false;
            spans[argc++] = Span{st, static_cast<size_t>((line + i) - st), true};
            ++i;
        } else {
            const char* st = line + i;
            while (i < len && !isSpace(line[i])) {
                if (line[i] == '"') return false;
                ++i;
            }
            spans[argc++] = Span{st, static_cast<size_t>((line + i) - st), false};
        }
    }
    if (argc < 1 || argc > 3) return false;

    for (int a = 0; a < argc; ++a) {
        const auto& sp = spans[a];
        if (!sp.quoted && sp.n >= 2 && sp.p[1] == '_') {
            char c0 = static_cast<char>(toLowerAscii(sp.p[0]));
            if (c0 == 'c') return false; // let handleCommand resolve c_* constants
            if (c0 == 'v') {
                assignVc71(frame.varName, sp.p, sp.n);
                clearVc71(frame.args[a]);
                if (!g_fnGetVar(self, &frame.varName, &frame.args[a])) {
                    return false; // unknown var -> let handleCommand handle error
                }
                continue;
            }
        }
        assignVc71(frame.args[a], sp.p, sp.n);
    }
    for (int a = argc; a < 3; ++a) {
        clearVc71(frame.args[a]);
    }
    clearVc71(frame.resStr);
    bool condVal = false;
    if (!g_fnEvalCond(self, &frame.args[0], &frame.args[1], &frame.args[2], &condVal, &frame.resStr)) {
        return false;
    }
    outCond = condVal;
    return true;
}

enum class CtrlResult {
    NotHandled, // fall back to retail
    Ctrl,       // handled as control flow (g_fastCtrl already incremented)
    Skip,       // skipped blank/rem/noexec/if-skip (g_fastBlankRem already incremented)
};

// Shared control-flow handler for both normal execution and non-normal block states.
// Exact match to PRBF2.exe 0x69EE85..0x69F8E5.
CtrlResult tryHandleControlFlow(
    void* self, uint8_t* selfBytes, uint8_t* lvl,
    const char* line, size_t len, size_t kwLen,
    bool inNormalState, bool fullAccess, FnCmdHook cmdHook, ScratchFrame& frame) {
    const int32_t levelDepth = *reinterpret_cast<int32_t*>(selfBytes + proffsets::exe::kOldConsole_LevelDepthOff);
    auto* remDepth = reinterpret_cast<int32_t*>(lvl + proffsets::exe::kConsoleLevel_RemDepthOff);
    auto* noExec   = reinterpret_cast<int32_t*>(lvl + proffsets::exe::kConsoleLevel_NoExecOff);

    auto hookConsumed = [&]() {
        if (invokeCmdHook(cmdHook, line, len)) {
            ++g_fbHook;
            return true;
        }
        return false;
    };
    auto doneCtrl = [&]() {
        if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
        ++g_fastCtrl;
        return CtrlResult::Ctrl;
    };
    auto doneSkip = [&]() {
        if (hookConsumed()) return CtrlResult::Skip;
        if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
        ++g_fastBlankRem;
        return CtrlResult::Skip;
    };
    auto tryBeginRem = [&]() {
        if (levelDepth > 0 && *remDepth < 10) {
            if (hookConsumed()) return CtrlResult::Skip;
            ++(*remDepth);
            return doneCtrl();
        }
        return CtrlResult::NotHandled;
    };
    auto tryBeginNoExec = [&]() {
        if (levelDepth > 0 && *noExec < 10) {
            if (hookConsumed()) return CtrlResult::Skip;
            ++(*noExec);
            return doneCtrl();
        }
        return CtrlResult::NotHandled;
    };
    auto tryEndIfPop = [&]() {
        if (lvl[proffsets::exe::kConsoleLevel_IfOpenOff] != 0 && countSimpleArgs(line, len, kwLen) == 0) {
            if (hookConsumed()) return CtrlResult::Skip;
            g_fnPopLevel(self);
            return doneCtrl();
        }
        return CtrlResult::NotHandled;
    };
    auto tryElse = [&]() {
        if (lvl[proffsets::exe::kConsoleLevel_IfOpenOff] != 0 &&
            lvl[proffsets::exe::kConsoleLevel_HadElseOff] == 0 &&
            countSimpleArgs(line, len, kwLen) == 0) {
            if (hookConsumed()) return CtrlResult::Skip;
            lvl[proffsets::exe::kConsoleLevel_ExecutingOff] =
                (lvl[proffsets::exe::kConsoleLevel_HadTrueOff] == 0) ? 1 : 0;
            lvl[proffsets::exe::kConsoleLevel_HadElseOff] = 1;
            return doneCtrl();
        }
        return CtrlResult::NotHandled;
    };
    auto tryElseIf = [&]() {
        if (lvl[proffsets::exe::kConsoleLevel_IfOpenOff] != 0 &&
            lvl[proffsets::exe::kConsoleLevel_HadElseOff] == 0) {
            if (lvl[proffsets::exe::kConsoleLevel_HadTrueOff] != 0) {
                int argc = countSimpleArgs(line, len, kwLen);
                if (argc >= 1 && argc <= 3) {
                    if (hookConsumed()) return CtrlResult::Skip;
                    lvl[proffsets::exe::kConsoleLevel_ExecutingOff] = 0;
                    return doneCtrl();
                }
            } else {
                bool condVal = false;
                if (tryEvalCondTokens(self, line, len, kwLen, frame, condVal)) {
                    if (hookConsumed()) return CtrlResult::Skip;
                    lvl[proffsets::exe::kConsoleLevel_ExecutingOff] = condVal ? 1 : 0;
                    lvl[proffsets::exe::kConsoleLevel_HadTrueOff] = condVal ? 1 : 0;
                    return doneCtrl();
                }
            }
        }
        return CtrlResult::NotHandled;
    };

    const unsigned char c0 = (kwLen > 0u) ? toLowerAscii(line[0]) : 0u;

    if (inNormalState) {
        switch (kwLen) {
            case 2:
                if (c0 == 'i' && toLowerAscii(line[1]) == 'f') {
                    if (levelDepth > 0 && g_fnPushLevel) {
                        bool condVal = false;
                        if (tryEvalCondTokens(self, line, len, kwLen, frame, condVal)) {
                            if (hookConsumed()) return CtrlResult::Skip;
                            if (g_fnPushLevel(self)) {
                                auto* newLvl = reinterpret_cast<uint8_t*>(
                                    *reinterpret_cast<void**>(selfBytes + proffsets::exe::kOldConsole_CurLevelOff));
                                newLvl[proffsets::exe::kConsoleLevel_ExecutingOff] = condVal ? 1 : 0;
                                newLvl[proffsets::exe::kConsoleLevel_IfOpenOff] = 1;
                                newLvl[proffsets::exe::kConsoleLevel_HadTrueOff] = condVal ? 1 : 0;
                                return doneCtrl();
                            }
                        }
                    }
                    return CtrlResult::NotHandled;
                }
                break;
            case 4:
                if (c0 == 'e' && ieqLit(line, 4, "else", 4)) return tryElse();
                break;
            case 5:
                if (c0 == 'e' && ieqLit(line, 5, "endif", 5)) return tryEndIfPop();
                break;
            case 6:
                if (c0 == 'r' && ieqLit(line, 6, "return", 6)) {
                    if (levelDepth > 0) {
                        if (hookConsumed()) return CtrlResult::Skip;
                        lvl[proffsets::exe::kConsoleLevel_ReturningOff] = 1;
                        return doneCtrl();
                    }
                    return CtrlResult::NotHandled;
                }
                if (c0 == 'e' && ieqLit(line, 6, "elseif", 6)) return tryElseIf();
                break;
            case 8:
                if (c0 == 'b' && ieqLit(line, 8, "beginrem", 8)) return tryBeginRem();
                break;
            case 16:
                if (c0 == 'b' && ieqLit(line, 16, "beginnoexecution", 16)) return tryBeginNoExec();
                break;
            default:
                break;
        }
        return CtrlResult::NotHandled;
    }

    // Non-normal level state: handle block boundaries directly in C++
    if (*remDepth > 0) {
        if (kwLen == 6 && c0 == 'e' && ieqLit(line, 6, "endrem", 6)) {
            if (hookConsumed()) return CtrlResult::Skip;
            --(*remDepth);
            return doneCtrl();
        }
        if (kwLen == 8 && c0 == 'b' && ieqLit(line, 8, "beginrem", 8)) {
            return tryBeginRem();
        }
        return doneSkip();
    }

    if (*noExec > 0) {
        switch (kwLen) {
            case 2:
                if (c0 == 'i' && toLowerAscii(line[1]) == 'f') return CtrlResult::NotHandled;
                break;
            case 3:
                if (c0 == 'v' && ieqLit(line, 3, "var", 3)) return CtrlResult::NotHandled;
                break;
            case 4:
                if ((c0 == 'e' && (ieqLit(line, 4, "else", 4) || ieqLit(line, 4, "exit", 4))) ||
                    (c0 == 'q' && ieqLit(line, 4, "quit", 4))) {
                    return CtrlResult::NotHandled;
                }
                break;
            case 5:
                if ((c0 == 'e' && ieqLit(line, 5, "endif", 5)) ||
                    (c0 == 'w' && ieqLit(line, 5, "while", 5)) ||
                    (c0 == 'c' && ieqLit(line, 5, "const", 5))) {
                    return CtrlResult::NotHandled;
                }
                break;
            case 6:
                if ((c0 == 'e' && (ieqLit(line, 6, "elseif", 6) || ieqLit(line, 6, "endrem", 6))) ||
                    (c0 == 'r' && ieqLit(line, 6, "return", 6))) {
                    return CtrlResult::NotHandled;
                }
                break;
            case 8:
                if (c0 == 'b' && ieqLit(line, 8, "beginrem", 8)) return tryBeginRem();
                if (c0 == 'e' && ieqLit(line, 8, "endwhile", 8)) return CtrlResult::NotHandled;
                break;
            case 14:
                if (c0 == 'e' && ieqLit(line, 14, "endnoexecution", 14)) {
                    if (hookConsumed()) return CtrlResult::Skip;
                    --(*noExec);
                    return doneCtrl();
                }
                break;
            case 16:
                if (c0 == 'b' && ieqLit(line, 16, "beginnoexecution", 16)) return tryBeginNoExec();
                break;
            default:
                break;
        }
        if (kwLen >= 2 && c0 == 'v' && line[1] == '_') {
            return CtrlResult::NotHandled;
        }
        if (lvl[proffsets::exe::kConsoleLevel_WhileRecOff] != 0) {
            return CtrlResult::NotHandled;
        }
        if (lvl[proffsets::exe::kConsoleLevel_IfOpenOff] == 0 ||
            lvl[proffsets::exe::kConsoleLevel_ExecutingOff] != 0) {
            return doneSkip();
        }
        // Otherwise both *noExec > 0 and ifSkipping are active: fall through to ifSkipping below.
    }

    // ifSkipping (IfOpenOff != 0 && ExecutingOff == 0)
    auto* nestedIf = reinterpret_cast<int32_t*>(lvl + proffsets::exe::kConsoleLevel_NestedIfOff);
    switch (kwLen) {
        case 2:
            if (c0 == 'i' && toLowerAscii(line[1]) == 'f') {
                if (hookConsumed()) return CtrlResult::Skip;
                ++(*nestedIf);
                return doneCtrl();
            }
            break;
        case 4:
            if (c0 == 'e' && ieqLit(line, 4, "else", 4)) {
                if (*nestedIf == 0) {
                    CtrlResult r = tryElse();
                    if (r != CtrlResult::NotHandled) return r;
                }
                return CtrlResult::NotHandled;
            }
            break;
        case 5:
            if (c0 == 'e' && ieqLit(line, 5, "endif", 5)) {
                if (*nestedIf > 0) {
                    if (hookConsumed()) return CtrlResult::Skip;
                    --(*nestedIf);
                    return doneCtrl();
                }
                CtrlResult r = tryEndIfPop();
                if (r != CtrlResult::NotHandled) return r;
                return CtrlResult::NotHandled;
            }
            break;
        case 6:
            if (c0 == 'e') {
                if (ieqLit(line, 6, "elseif", 6)) {
                    if (*nestedIf == 0) {
                        CtrlResult r = tryElseIf();
                        if (r != CtrlResult::NotHandled) return r;
                    }
                    return CtrlResult::NotHandled;
                }
                if (ieqLit(line, 6, "endrem", 6)) {
                    return CtrlResult::NotHandled;
                }
            }
            break;
        case 8:
            if (c0 == 'b' && ieqLit(line, 8, "beginrem", 8)) {
                CtrlResult r = tryBeginRem();
                if (r != CtrlResult::NotHandled) return r;
            }
            break;
        case 14:
            if (c0 == 'e' && ieqLit(line, 14, "endnoexecution", 14)) {
                return CtrlResult::NotHandled;
            }
            break;
        case 16:
            if (c0 == 'b' && ieqLit(line, 16, "beginnoexecution", 16)) {
                CtrlResult r = tryBeginNoExec();
                if (r != CtrlResult::NotHandled) return r;
            }
            break;
        default:
            break;
    }
    return doneSkip();
}

inline bool startsWithCI(const char* p, size_t n, const char* lit, size_t litLen) noexcept {
    if (n < litLen) return false;
    for (size_t i = 0u; i < litLen; ++i) {
        if (static_cast<char>(toLowerAscii(static_cast<unsigned char>(p[i]))) != lit[i]) {
            return false;
        }
    }
    return true;
}

inline bool isAbsoluteVirtualSoundPath(const char* ap, size_t an,
                                        const char* cd, size_t cdLen) noexcept {
    while (an > 0u) {
        if (ap[0] == '/' || ap[0] == '\\') {
            ++ap;
            --an;
        } else if (an >= 2u && ap[0] == '.' && (ap[1] == '/' || ap[1] == '\\')) {
            ap += 2;
            an -= 2;
        } else {
            break;
        }
    }
    auto hasTopPrefix = [&](const char* name, size_t nameLen) noexcept {
        return an > nameLen && startsWithCI(ap, an, name, nameLen) &&
               (ap[nameLen] == '/' || ap[nameLen] == '\\');
    };
    if (hasTopPrefix("objects", 7u) ||
        hasTopPrefix("common", 6u) ||
        hasTopPrefix("menu", 4u) ||
        hasTopPrefix("sound", 5u) ||
        hasTopPrefix("levels", 6u)) {
        return true;
    }
    if (cd && cdLen > 0u) {
        while (cdLen > 0u) {
            if (cd[0] == '/' || cd[0] == '\\') {
                ++cd;
                --cdLen;
            } else if (cdLen >= 2u && cd[0] == '.' && (cd[1] == '/' || cd[1] == '\\')) {
                cd += 2;
                cdLen -= 2;
            } else {
                break;
            }
        }
        while (cdLen > 0u && (cd[cdLen - 1u] == '/' || cd[cdLen - 1u] == '\\')) {
            --cdLen;
        }
        if (cdLen > 0u && an > cdLen && (ap[cdLen] == '/' || ap[cdLen] == '\\')) {
            bool match = true;
            for (size_t i = 0u; i < cdLen; ++i) {
                unsigned char ca = toLowerAscii(static_cast<unsigned char>(ap[i]));
                unsigned char cb = toLowerAscii(static_cast<unsigned char>(cd[i]));
                if (ca == '\\') ca = '/';
                if (cb == '\\') cb = '/';
                if (ca != cb) {
                    match = false;
                    break;
                }
            }
            if (match) return true;
        }
    }
    return false;
}

// Try to execute a single trimmed line via the zero-alloc fast path (level is normal).
// Returns true if handled completely; false means caller must fall back to handleCommand/executeLine.
bool tryFastDispatchLine(
    void* self, const char* line, size_t len,
    VC71String* out, bool outputError, bool fullAccess, FnCmdHook cmdHook, ScratchFrame& frame,
    bool& outRedirectChecked, bool& outHasRedirect) {
    outRedirectChecked = false;
    outHasRedirect = false;
    if (len == 0 || len >= 1020) return false;

    auto* selfBytes = reinterpret_cast<uint8_t*>(self);
    auto* lvl = reinterpret_cast<uint8_t*>(*reinterpret_cast<void**>(selfBytes + proffsets::exe::kOldConsole_CurLevelOff));

    // Parse first token
    size_t i = 0;
    while (i < len && !isSpace(line[i])) ++i;
    size_t tokLen = i;

    const char* dot = static_cast<const char*>(std::memchr(line, '.', tokLen));
    if (!dot || dot == line || dot == line + tokLen - 1) {
        if (tryHandleControlFlow(self, selfBytes, lvl, line, len, tokLen, true, fullAccess, cmdHook, frame) !=
            CtrlResult::NotHandled) {
            return true;
        }

        // Categorize remaining dot-less fallbacks for profiling visibility
        if (ieqLit(line, tokLen, "if", 2) || ieqLit(line, tokLen, "elseif", 6)) {
            ++g_fbNoDotIf;
        } else if (ieqLit(line, tokLen, "run", 3) || ieqLit(line, tokLen, "include", 7)) {
            ++g_fbNoDotRun;
        } else if (ieqLit(line, tokLen, "var", 3) || ieqLit(line, tokLen, "const", 5) ||
                   (tokLen >= 2 && line[1] == '_' && ((line[0] | 0x20) == 'v' || (line[0] | 0x20) == 'c'))) {
            ++g_fbNoDotVar;
        }
        ++g_fbNoDot;
        return false;
    }

    size_t objLen = static_cast<size_t>(dot - line);
    size_t methLen = tokLen - objLen - 1;
    outRedirectChecked = true;
    if (std::memchr(line, '>', len) != nullptr) {
        outHasRedirect = true;
        ++g_fbOther;
        return false;
    }

    // Tokenize remaining arguments (up to 13), rejecting v_/c_ variables & complex escapes
    struct Span { const char* p; size_t n; };
    Span argSpans[13];
    int argCount = 0;

    while (i < len) {
        while (i < len && isSpace(line[i])) ++i;
        if (i >= len) break;
        if (argCount >= 13) return false;

        if (line[i] == '"') {
            ++i;
            const char* start = line + i;
            while (i < len && line[i] != '"') {
                if (line[i] == '\\') return false;
                ++i;
            }
            if (i >= len) return false;
            size_t n = static_cast<size_t>((line + i) - start);
            ++i;
            argSpans[argCount++] = Span{start, n};
        } else {
            const char* start = line + i;
            while (i < len && !isSpace(line[i])) {
                if (line[i] == '"') return false;
                ++i;
            }
            size_t n = static_cast<size_t>((line + i) - start);
            if (n >= 2 && start[1] == '_' && ((start[0] | 0x20) == 'v' || (start[0] | 0x20) == 'c')) {
                ++g_fbVar;
                return false;
            }
            argSpans[argCount++] = Span{start, n};
        }
    }

    if (tokLen >= 256u) return false;

    // O(1) multi-entry ConsoleObjects hash index lookup (exact mirror of 0x4C3D60)
    if (!ensureConsoleObjIndex()) {
        ++g_cacheMisses;
        ++g_fbCo;
        return false;
    }

    void* co = lookupConsoleObjFast(line, objLen, dot + 1, methLen);
    ++g_cacheHits;

    if (!co) {
        // Retail handleCommand (0x69FCC5..0x69FD33) assigns "Unknown object or method!" and returns
        // rc=2 (error). In executeLine (0x6A1005..0x6A1025), rc=2 ONLY echoes when outputError!=0
        // (it does NOT check m_echo). OldConsole::run always passes outputError=false and discards `out`.
        if (!outputError) {
            if (invokeCmdHook(cmdHook, line, len)) {
                ++g_fbHook;
                return true;
            }
            if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
            ++g_fastUnknownCo;
            return true;
        }
        ++g_fbCo;
        return false;
    }

    void** coVt = *reinterpret_cast<void***>(co);

    // Access check (matches PRBF2.exe 0x69FCE5..0x69FD18)
    int callerAccess = (fullAccess || (selfBytes[proffsets::exe::kOldConsole_AccessOff] & 2)) ? 7 : 1;
    auto fnGetAccess = reinterpret_cast<FnCoGetInt>(coVt[0x14 / 4]);
    int objAccess = fnGetAccess(co);
    if (objAccess & 4) {
        if (selfBytes[proffsets::exe::kOldConsole_FromArchiveOff] == 0) { ++g_fbOther; return false; }
        if ((callerAccess & 2) == 0) { ++g_fbOther; return false; }
    } else if ((callerAccess & objAccess) == 0) {
        ++g_fbOther;
        return false;
    }

    // Property object guard (PRBF2.exe 0x0069FE71: getObject() at vtable slot 1, +0x04)
    auto fnGetObj = reinterpret_cast<FnCoGetPtr>(coVt[0x04 / 4]);
    if (fnGetObj(co) != nullptr) { ++g_fbOther; return false; }

    // Type & arg-count validation
    auto fnGetType = reinterpret_cast<FnCoGetInt>(coVt[0x10 / 4]);
    const int objType = fnGetType(co);
    if ((objType == 2 && argCount > 0) ||
        (objType == 3 && argCount == 0) ||
        ((objType == 1 || objType == 3) && argCount > 1)) {
        ++g_fbOther;
        return false;
    }
    auto fnMinArgs = reinterpret_cast<FnCoGetInt>(coVt[0x24 / 4]);
    auto fnMaxArgs = reinterpret_cast<FnCoGetInt>(coVt[0x28 / 4]);
    if (argCount < fnMinArgs(co) || argCount > fnMaxArgs(co)) { ++g_fbOther; return false; }

    // Invoke m_handleCommandHook (e.g. rhooks.dll) ONLY once committed to the C++ fast path,
    // so fallback lines to g_fnHandleCmd/g_origExecLine invoke the hook exactly once.
    if (invokeCmdHook(cmdHook, line, len)) {
        ++g_fbHook;
        return true;
    }

    // Populate reusable VC7.1 argument strings & capture .wav/.ogg hints for L7v2 sound prefetch
    for (int a = 0; a < argCount; ++a) {
        const size_t an = argSpans[a].n;
        const char* ap = argSpans[a].p;
        if (an >= 5u && ap[an - 4] == '.') {
            unsigned char c1 = toLowerAscii(ap[an - 3]);
            unsigned char c2 = toLowerAscii(ap[an - 2]);
            unsigned char c3 = toLowerAscii(ap[an - 1]);
            if ((c1 == 'w' && c2 == 'a' && c3 == 'v') || (c1 == 'o' && c2 == 'g' && c3 == 'g')) {
                recordSoundPrefetchHint(ap, an);
                const auto* curDir = reinterpret_cast<const VC71String*>(
                    selfBytes + proffsets::exe::kOldConsole_CurDirOff);
                if (curDir->size > 0 && curDir->size < 256u) {
                    const char* cd = curDir->c_str();
                    if (cd && !isAbsoluteVirtualSoundPath(ap, an, cd, curDir->size) &&
                        curDir->size + an + 2u < 512u) {
                        char joined[512];
                        std::memcpy(joined, cd, curDir->size);
                        size_t pos = curDir->size;
                        if (joined[pos - 1] != '/' && joined[pos - 1] != '\\') joined[pos++] = '/';
                        std::memcpy(joined + pos, ap, an);
                        recordSoundPrefetchHint(joined, pos + an);
                    }
                }
            }
        }
        assignVc71(frame.args[a], ap, an);
    }

    // Set active console global (matches PRBF2.exe 0x69FF98) and invoke ConsoleObject::execute
    *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_ActiveConsole) = self;
    VC71String retBuf{};
    auto fnExec = reinterpret_cast<FnCoExecute>(coVt[0x54 / 4]);
    fnExec(co, &retBuf, frame.args, argCount);

    if (fullAccess) {
        ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
    }
    if (retBuf.size > 0 && out) {
        g_fnStrAppendStr(out, &retBuf);
    }
    if (retBuf.capacity >= 16u) {
        g_fnStrDtor(&retBuf);
    }

    ++g_fastExec;
    return true;
}

inline bool startsWithRcon(const char* p, size_t len) {
    return len >= 5 &&
           toLowerAscii(p[0]) == 'r' && toLowerAscii(p[1]) == 'c' &&
           toLowerAscii(p[2]) == 'o' && toLowerAscii(p[3]) == 'n' && p[4] == ' ';
}

PR_HOOK_ALIGN void __fastcall hookExecuteLine(
    void* self, void* /*edx*/, const VC71String* cmd, VC71String* out,
    bool outputToConsole, bool outputError, bool addToHistory,
    bool suppressEcho, bool fullAccess) {
    if (!cmd || cmd == out || outputToConsole || addToHistory || g_recDepth >= kMaxRecDepth ||
        (g_mainThreadId != 0u && GetCurrentThreadId() != g_mainThreadId)) {
        ++g_fbFlag;
        ++g_fallbacks;
        const int64_t t0 = g_profileEnabled ? qpcNow() : 0;
        g_origExecLine(self, cmd, out, outputToConsole, outputError, addToHistory, suppressEcho, fullAccess);
        if (g_profileEnabled) g_fbTicks += qpcNow() - t0;
        return;
    }

    auto* selfBytes = reinterpret_cast<uint8_t*>(self);
    if (*reinterpret_cast<void**>(selfBytes + proffsets::exe::kOldConsole_CompilerOff) != nullptr) {
        ++g_fbComp;
        ++g_fallbacks;
        const int64_t t0 = g_profileEnabled ? qpcNow() : 0;
        g_origExecLine(self, cmd, out, outputToConsole, outputError, addToHistory, suppressEcho, fullAccess);
        if (g_profileEnabled) g_fbTicks += qpcNow() - t0;
        return;
    }

    const size_t totalLen = cmd->size;
    if (totalLen == 0u) return;
    const char* data = cmd->c_str();
    if (!data || totalLen > (16u * 1024u * 1024u)) {
        g_origExecLine(self, cmd, out, outputToConsole, outputError, addToHistory, suppressEcho, fullAccess);
        return;
    }

    RecDepthGuard depthGuard(g_recDepth);
    ScratchFrame& frame = g_frames[depthGuard.idx];
    ensureFrameInit(frame);

    const bool canDirectHandleCmd = !outputError;
    const int callerAccess =
        (fullAccess || (selfBytes[proffsets::exe::kOldConsole_AccessOff] & 2)) ? 7 : 1;

    size_t pos = 0;
    while (pos < totalLen) {
        size_t nl = pos;
        while (nl < totalLen && data[nl] != '\n') ++nl;
        size_t lineStart = pos;
        size_t lineEnd = nl;
        pos = (nl < totalLen) ? (nl + 1) : totalLen;

        // Trim leading/trailing whitespace & CR
        while (lineStart < lineEnd && (data[lineStart] == ' ' || data[lineStart] == '\t' || data[lineStart] == '\r')) {
            ++lineStart;
        }
        while (lineEnd > lineStart && (data[lineEnd - 1] == ' ' || data[lineEnd - 1] == '\t' || data[lineEnd - 1] == '\r')) {
            --lineEnd;
        }

        size_t len = lineEnd - lineStart;
        if (len == 0) {
            ++g_fastBlankRem;
            continue;
        }

        const char* lp = data + lineStart;
        // Re-read m_handleCommandHook per line so mid-script hook changes are never stale.
        const auto cmdHook = *reinterpret_cast<FnCmdHook const*>(
            selfBytes + proffsets::exe::kOldConsole_CmdHookOff);

        // Retail handleCommand (0x69EE91) ALWAYS skips `rem ...` first, regardless of level state!
        if (ieqRem(lp, len)) {
            if (invokeCmdHook(cmdHook, lp, len)) {
                ++g_fbHook;
                continue;
            }
            if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
            ++g_fastBlankRem;
            continue;
        }

        bool redirectChecked = false;
        bool hasRedirect = false;
        void* lvl = *reinterpret_cast<void**>(selfBytes + proffsets::exe::kOldConsole_CurLevelOff);
        if (lvl) {
            auto* lb = reinterpret_cast<uint8_t*>(lvl);
            if (lb[proffsets::exe::kConsoleLevel_ReturningOff] != 0) {
                if (invokeCmdHook(cmdHook, lp, len)) {
                    ++g_fbHook;
                    continue;
                }
                if (fullAccess) ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
                ++g_fastBlankRem;
                continue;
            }

            auto* remDepth = reinterpret_cast<int32_t*>(lb + proffsets::exe::kConsoleLevel_RemDepthOff);
            auto* noExec = reinterpret_cast<int32_t*>(lb + proffsets::exe::kConsoleLevel_NoExecOff);
            const bool whileRec = lb[proffsets::exe::kConsoleLevel_WhileRecOff] != 0;
            const bool ifSkipping = (lb[proffsets::exe::kConsoleLevel_IfOpenOff] != 0 &&
                                     lb[proffsets::exe::kConsoleLevel_ExecutingOff] == 0);

            if (*remDepth == 0 && *noExec == 0 && !whileRec && !ifSkipping) {
                const int64_t t0 = g_profileEnabled ? qpcNow() : 0;
                if (tryFastDispatchLine(self, lp, len, out, outputError, fullAccess, cmdHook, frame,
                                        redirectChecked, hasRedirect)) {
                    if (g_profileEnabled) g_fastTicks += qpcNow() - t0;
                    continue;
                }
            } else {
                size_t kwLen = 0;
                while (kwLen < len && !isSpace(lp[kwLen])) ++kwLen;

                if (*remDepth > 0 || *noExec > 0 || ifSkipping) {
                    if (tryHandleControlFlow(self, selfBytes, lb, lp, len, kwLen, false, fullAccess, cmdHook, frame) !=
                        CtrlResult::NotHandled) {
                        continue;
                    }
                    if (*remDepth == 0 && *noExec == 0 && ifSkipping) {
                        ++g_fbLvlIf;
                    }
                } else if (whileRec) {
                    ++g_fbLvlWhile;
                }
                ++g_fbLevel;
            }
        } else {
            ++g_fbLvlNull;
            ++g_fbLevel;
        }

        // Fall back to retail for this single line.
        // Fast fallback: invoke OldConsole::handleCommand directly (skips executeLine's 2 istringstreams!).
        ++g_fallbacks;
        const int64_t t0 = g_profileEnabled ? qpcNow() : 0;
        if (canDirectHandleCmd && g_fnHandleCmd && !hasRedirect &&
            (redirectChecked || std::memchr(lp, '>', len) == nullptr) &&
            !startsWithRcon(lp, len)) {
            assignVc71(frame.singleLine, lp, len);
            clearVc71(frame.resStr);
            int rc = g_fnHandleCmd(self, &frame.singleLine, &frame.resStr, callerAccess);
            if (rc == 3 && !suppressEcho && selfBytes[proffsets::exe::kOldConsole_EchoOff] != 0 &&
                frame.resStr.size > 0) {
                void** selfVt = *reinterpret_cast<void***>(self);
                auto fnEcho = reinterpret_cast<FnEchoLine>(selfVt[0x10 / 4]);
                fnEcho(self, &frame.resStr);
            }
            if (fullAccess) {
                ++(*reinterpret_cast<uint32_t*>(selfBytes + proffsets::exe::kOldConsole_LineCountOff));
            }
            if (frame.resStr.size > 0 && out) {
                g_fnStrAppendStr(out, &frame.resStr);
            }
            ++g_fbDirectCmd;
        } else {
            // Retail executeLine tests ios_base::eofbit after getline('\n'), so a trailing '\n' is mandatory!
            if (len + 1 < 1024u) {
                char lineBuf[1024];
                std::memcpy(lineBuf, lp, len);
                lineBuf[len] = '\n';
                lineBuf[len + 1] = '\0';
                assignVc71(frame.singleLine, lineBuf, len + 1);
            } else {
                std::string lineStr(lp, len);
                lineStr.push_back('\n');
                assignVc71(frame.singleLine, lineStr.c_str(), lineStr.size());
            }
            g_origExecLine(self, &frame.singleLine, out, outputToConsole, outputError, addToHistory, suppressEcho, fullAccess);
        }
        if (g_profileEnabled) g_fbTicks += qpcNow() - t0;
    }
}

} // namespace

void invalidateConsoleCache() {
    g_coIndex.clear();
    g_indexedCoMapGen = 0xFFFFFFFFu;
    g_indexedMgr = nullptr;
    g_indexedMapHead = nullptr;
    g_indexedMapLeft = nullptr;
    g_indexedMapRoot = nullptr;
    g_indexedMapRight = nullptr;
    g_indexedMapSize = 0xFFFFFFFFu;
}

void installConsoleOptHooks(HMODULE exeMod, const Config& cfg, ConsoleOptLogFn logFn) {
    if (!cfg.optFastConsole || !exeMod || g_installed) return;

    g_profileEnabled = cfg.profileEnabled;
    g_exeBase = reinterpret_cast<uintptr_t>(exeMod);
    void** conGlobal = reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_OldConsole);
    if (!isReadable(conGlobal, sizeof(void*)) || !*conGlobal || !isReadable(*conGlobal, sizeof(void*))) {
        if (logFn) logFn("L6 fast_console: OldConsole singleton not ready");
        return;
    }

    auto readIat = [&](uintptr_t rva) -> void* {
        void** slot = reinterpret_cast<void**>(g_exeBase + rva);
        return isReadable(slot, sizeof(void*)) ? *slot : nullptr;
    };

    g_fnHandleCmd     = reinterpret_cast<FnHandleCmd>(g_exeBase + proffsets::exe::kFn_OldConsole_HandleCmd);
    g_fnPushLevel     = reinterpret_cast<FnPushLevel>(g_exeBase + proffsets::exe::kFn_OldConsole_PushLevel);
    g_fnPopLevel      = reinterpret_cast<FnPopLevel>(g_exeBase + proffsets::exe::kFn_OldConsole_PopLevel);
    g_fnEvalCond      = reinterpret_cast<FnEvalCond>(g_exeBase + proffsets::exe::kFn_OldConsole_EvalCond);
    g_fnGetVar        = reinterpret_cast<FnGetVar>(g_exeBase + proffsets::exe::kFn_OldConsole_GetVar);
    g_fnStrCtor       = reinterpret_cast<FnStrCtor>(readIat(proffsets::exe::kIat_Vc71Str_Ctor));
    g_fnStrDtor       = reinterpret_cast<FnStrDtor>(readIat(proffsets::exe::kIat_Vc71Str_Dtor));
    g_fnStrAssignCStr = reinterpret_cast<FnStrAssignCStr>(readIat(proffsets::exe::kIat_Vc71Str_AssignCStr));
    g_fnStrAppendStr  = reinterpret_cast<FnStrAppendStr>(readIat(proffsets::exe::kIat_Vc71Str_AppendStr));

    if (!g_fnStrCtor || !g_fnStrDtor || !g_fnStrAssignCStr || !g_fnStrAppendStr) {
        if (logFn) logFn("L6 fast_console: missing MSVCP71 IAT pointers");
        return;
    }

    void** vt = *reinterpret_cast<void***>(*conGlobal);
    void** expectedVt = reinterpret_cast<void**>(g_exeBase + proffsets::exe::kVtable_OldConsole);
    if (vt != expectedVt) {
        if (logFn) {
            logFn("L6 fast_console: OldConsole vtable mismatch (actual=%p expected=%p)",
                  vt, expectedVt);
        }
        return;
    }

    g_mainThreadId = GetCurrentThreadId();

    static constexpr uint8_t kRegPrologue[9] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xA8, 0x00, 0x00, 0x00 };
    static constexpr uint8_t kUnregPrologue[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x7C };
    const bool regOk = patchDetourWithTrampoline(
        reinterpret_cast<uint8_t*>(g_exeBase + kFn_ConsoleObjects_Register),
        kRegPrologue, sizeof(kRegPrologue),
        reinterpret_cast<const void*>(&hookCoRegister),
        reinterpret_cast<void**>(&g_origCoRegister), g_coStubPage, g_coStubUsed,
        logFn, "ConsoleObjects::registerConsoleObjects");
    const bool unregOk = patchDetourWithTrampoline(
        reinterpret_cast<uint8_t*>(g_exeBase + kFn_ConsoleObjects_Unregister),
        kUnregPrologue, sizeof(kUnregPrologue),
        reinterpret_cast<const void*>(&hookCoUnregister),
        reinterpret_cast<void**>(&g_origCoUnregister), g_coStubPage, g_coStubUsed,
        logFn, "ConsoleObjects::unregisterConsoleObjects");
    if (g_coStubPage) {
        protectExecStubReadOnly(g_coStubPage, 4096u);
    }

    const int slot = proffsets::exe::kSlot_OldConsole_ExecLine;
    const uintptr_t expectedFn = g_exeBase + proffsets::exe::kFn_OldConsole_ExecuteLine;
    void* origExec = nullptr;
    if (!patchVtableSlot(vt, static_cast<size_t>(slot), expectedFn,
                         reinterpret_cast<const void*>(&hookExecuteLine),
                         &origExec, logFn, "OldConsole::executeLine")) {
        return;
    }
    g_origExecLine = reinterpret_cast<FnExecLine>(origExec);

    g_coIndex.slots.reserve(4096);
    g_coIndex.entries.reserve(2048);
    g_coIndex.keyArena.reserve(4096u * 20u);
    g_coIndex.objs.reserve(4096);
    g_installed = true;
    if (logFn) {
        logFn("L6v2 fast_console installed on OldConsole::executeLine (orig=%p, handleCmd=%p, coGen=%d/%d)",
              reinterpret_cast<void*>(g_origExecLine), reinterpret_cast<void*>(g_fnHandleCmd),
              regOk ? 1 : 0, unregOk ? 1 : 0);
    }
}

void logConsoleOptStats(ConsoleOptLogFn logFn) {
    if (!logFn || !g_installed) return;
    const int64_t freq = qpcFreq();
    const double toMs = freq > 0 ? (1000.0 / static_cast<double>(freq)) : 0.0;
    logFn("L6 fast_console stats: fastExec=%llu (%.1fms) ctrl=%llu unkCo=%llu blankRem=%llu fallbacks=%llu (direct=%llu, %.1fms) | idx(hits=%llu misses=%llu keys=%u reb=%u)",
          static_cast<unsigned long long>(g_fastExec),
          static_cast<double>(g_fastTicks) * toMs,
          static_cast<unsigned long long>(g_fastCtrl),
          static_cast<unsigned long long>(g_fastUnknownCo),
          static_cast<unsigned long long>(g_fastBlankRem),
          static_cast<unsigned long long>(g_fallbacks),
          static_cast<unsigned long long>(g_fbDirectCmd),
          static_cast<double>(g_fbTicks) * toMs,
          static_cast<unsigned long long>(g_cacheHits),
          static_cast<unsigned long long>(g_cacheMisses),
          static_cast<unsigned>(g_coIndex.entries.size()),
          g_indexRebuilds);
    logFn("L6 fallback reasons: flag=%llu comp=%llu hook=%llu level=%llu(null=%llu,while=%llu,if=%llu) noDot=%llu(if=%llu,run=%llu,var=%llu) var=%llu co=%llu other=%llu",
          static_cast<unsigned long long>(g_fbFlag),
          static_cast<unsigned long long>(g_fbComp),
          static_cast<unsigned long long>(g_fbHook),
          static_cast<unsigned long long>(g_fbLevel),
          static_cast<unsigned long long>(g_fbLvlNull),
          static_cast<unsigned long long>(g_fbLvlWhile),
          static_cast<unsigned long long>(g_fbLvlIf),
          static_cast<unsigned long long>(g_fbNoDot),
          static_cast<unsigned long long>(g_fbNoDotIf),
          static_cast<unsigned long long>(g_fbNoDotRun),
          static_cast<unsigned long long>(g_fbNoDotVar),
          static_cast<unsigned long long>(g_fbVar),
          static_cast<unsigned long long>(g_fbCo),
          static_cast<unsigned long long>(g_fbOther));
}

} // namespace propti
