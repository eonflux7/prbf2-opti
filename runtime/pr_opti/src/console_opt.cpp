#include "console_opt.h"

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>

#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "timing.h"

namespace propti {

namespace {

using FnExecLine = void(__thiscall*)(
    void* self, const VC71String* cmd, VC71String* out,
    bool outputToConsole, bool outputError, bool addToHistory,
    bool suppressEcho, bool fullAccess);

using FnGetConsoleObj = void*(__thiscall*)(void* mgr, const VC71String* objName, const VC71String* methodName);
using FnStrCtor = void(__thiscall*)(VC71String* s);
using FnStrDtor = void(__thiscall*)(VC71String* s);
using FnStrAssignCStr = VC71String*(__thiscall*)(VC71String* s, const char* cstr);
using FnStrAppendStr = VC71String*(__thiscall*)(VC71String* s, const VC71String* other);

using FnCoGetInt = int(__thiscall*)(void* co);
using FnCoGetBool = bool(__thiscall*)(void* co);
using FnCoExecute = VC71String*(__thiscall*)(void* co, VC71String* retBuf, VC71String* args, int argCount);
using FnCmdHook = bool(__fastcall*)(const char* line, size_t len);

struct ScratchFrame {
    bool inited = false;
    VC71String args[13];
    VC71String objStr;
    VC71String methodStr;
    VC71String singleLine;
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
FnGetConsoleObj g_fnGetConsoleObj = nullptr;
FnStrCtor g_fnStrCtor = nullptr;
FnStrDtor g_fnStrDtor = nullptr;
FnStrAssignCStr g_fnStrAssignCStr = nullptr;
FnStrAppendStr g_fnStrAppendStr = nullptr;

struct CoCacheEntry {
    void* co = nullptr;
    std::string key;
};

bool g_installed = false;
bool g_logEnabled = false;
std::unordered_map<uint64_t, CoCacheEntry> g_coCache;

inline uint64_t hashLower(const char* p, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(p[i]);
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        h ^= c;
        h *= 1099511628211ULL;
    }
    return h;
}

inline bool ieqLower(const char* raw, size_t n, const std::string& lowerStr) {
    if (n != lowerStr.size()) return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        if (static_cast<char>(c) != lowerStr[i]) return false;
    }
    return true;
}

inline bool ieqLit(const char* p, size_t n, const char* lit, size_t litLen) {
    if (n != litLen) return false;
    for (size_t i = 0; i < n; ++i) {
        unsigned char c = static_cast<unsigned char>(p[i]);
        if (c >= 'A' && c <= 'Z') c = static_cast<unsigned char>(c - 'A' + 'a');
        if (static_cast<char>(c) != lit[i]) return false;
    }
    return true;
}

std::atomic<uint64_t> g_fastBlankRem{0};
std::atomic<uint64_t> g_fastExec{0};
std::atomic<uint64_t> g_cacheHits{0};
std::atomic<uint64_t> g_cacheMisses{0};
std::atomic<uint64_t> g_fallbacks{0};
std::atomic<uint64_t> g_fbFlag{0};
std::atomic<uint64_t> g_fbComp{0};
std::atomic<uint64_t> g_fbHook{0};
std::atomic<uint64_t> g_fbLevel{0};
std::atomic<uint64_t> g_fbNoDot{0};
std::atomic<uint64_t> g_fbVar{0};
std::atomic<uint64_t> g_fbCo{0};
std::atomic<uint64_t> g_fbOther{0};
std::atomic<int64_t> g_fastTicks{0};
std::atomic<int64_t> g_fbTicks{0};

void ensureFrameInit(ScratchFrame& f) {
    if (f.inited) return;
    for (int i = 0; i < 13; ++i) g_fnStrCtor(&f.args[i]);
    g_fnStrCtor(&f.objStr);
    g_fnStrCtor(&f.methodStr);
    g_fnStrCtor(&f.singleLine);
    f.inited = true;
}

inline void assignVc71(VC71String& dst, const char* data, size_t len) {
    if (len < 16u && dst.capacity < 16u) {
        if (len > 0) std::memcpy(dst.bx.buf, data, len);
        dst.bx.buf[len] = '\0';
        dst.size = static_cast<uint32_t>(len);
        return;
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

inline bool isSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

inline bool isNormalLevel(void* consoleSelf) {
    auto* base = reinterpret_cast<uint8_t*>(consoleSelf);
    void* lvl = *reinterpret_cast<void**>(base + proffsets::exe::kOldConsole_CurLevelOff);
    if (!lvl) return false;
    auto* lb = reinterpret_cast<uint8_t*>(lvl);
    if (*reinterpret_cast<int32_t*>(lb + proffsets::exe::kConsoleLevel_RemDepthOff) != 0) return false;
    if (*reinterpret_cast<int32_t*>(lb + proffsets::exe::kConsoleLevel_NoExecOff) != 0) return false;
    if (lb[proffsets::exe::kConsoleLevel_ReturningOff] != 0) return false;
    if (lb[proffsets::exe::kConsoleLevel_WhileRecOff] != 0) return false;
    if (lb[proffsets::exe::kConsoleLevel_IfOpenOff] != 0 &&
        lb[proffsets::exe::kConsoleLevel_ExecutingOff] == 0) {
        return false;
    }
    return true;
}

inline bool ieqRem(const char* p, size_t len) {
    if (len < 3) return false;
    if ((p[0] | 0x20) != 'r' || (p[1] | 0x20) != 'e' || (p[2] | 0x20) != 'm') return false;
    return len == 3 || isSpace(p[3]);
}

// Try to execute a single trimmed line via the zero-alloc fast path.
// Returns true if handled completely; false means caller must fall back to g_origExecLine.
bool tryFastDispatchLine(
    void* self, const char* line, size_t len,
    VC71String* out, bool fullAccess, ScratchFrame& frame) {
    if (len == 0 || len >= 1020) return false;

    // Fast skip `rem ...` comments when level is normal
    if (ieqRem(line, len)) {
        g_fastBlankRem.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    // Parse first token (must contain '.', e.g. ObjectTemplate.setPosition)
    size_t i = 0;
    while (i < len && !isSpace(line[i])) ++i;
    size_t tokLen = i;
    const char* dot = static_cast<const char*>(std::memchr(line, '.', tokLen));
    if (!dot || dot == line || dot == line + tokLen - 1) { g_fbNoDot.fetch_add(1, std::memory_order_relaxed); return false; }

    size_t objLen = static_cast<size_t>(dot - line);
    size_t methLen = tokLen - objLen - 1;
    if (std::memchr(line, '>', len) != nullptr) { g_fbOther.fetch_add(1, std::memory_order_relaxed); return false; } // handles both '>' redirect and '->' capture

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
                if (line[i] == '\\') return false; // let original handle escapes
                ++i;
            }
            if (i >= len) return false; // unclosed quote
            size_t n = static_cast<size_t>((line + i) - start);
            ++i; // consume closing '"'
            argSpans[argCount++] = Span{start, n};
        } else {
            const char* start = line + i;
            while (i < len && !isSpace(line[i])) {
                if (line[i] == '"') return false;
                ++i;
            }
            size_t n = static_cast<size_t>((line + i) - start);
            // Reject variable/constant references (v_* or c_*)
            if (n >= 2 && start[1] == '_' && ((start[0] | 0x20) == 'v' || (start[0] | 0x20) == 'c')) {
                g_fbVar.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
            argSpans[argCount++] = Span{start, n};
        }
    }

    // Zero-allocation FNV-1a hash lookup for "object.method"
    if (tokLen >= 256u) return false;
    uint64_t h = hashLower(line, tokLen);

    void* co = nullptr;
    void** coVt = nullptr;
    bool alreadyCheckedActive = false;
    auto it = g_coCache.find(h);
    if (it != g_coCache.end() && ieqLower(line, tokLen, it->second.key)) {
        co = it->second.co;
        coVt = *reinterpret_cast<void***>(co);
        auto isActive = reinterpret_cast<FnCoGetBool>(coVt[0x2C / 4]);
        if (!isActive(co)) {
            co = nullptr;
            coVt = nullptr;
        } else {
            alreadyCheckedActive = true;
            g_cacheHits.fetch_add(1, std::memory_order_relaxed);
        }
    }

    if (!co) {
        void** mgrPtr = reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_ConsoleObjects);
        if (!mgrPtr || !*mgrPtr) return false;
        assignVc71(frame.objStr, line, objLen);
        assignVc71(frame.methodStr, dot + 1, methLen);
        co = g_fnGetConsoleObj(*mgrPtr, &frame.objStr, &frame.methodStr);
        g_cacheMisses.fetch_add(1, std::memory_order_relaxed);
        if (!co) {
            g_fbCo.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        std::string lowerKey(tokLen, '\0');
        for (size_t k = 0; k < tokLen; ++k) {
            unsigned char c = static_cast<unsigned char>(line[k]);
            lowerKey[k] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c);
        }
        g_coCache[h] = CoCacheEntry{co, std::move(lowerKey)};
        coVt = *reinterpret_cast<void***>(co);
    }

    if (!alreadyCheckedActive) {
        auto fnIsActive = reinterpret_cast<FnCoGetBool>(coVt[0x2C / 4]);
        if (!fnIsActive(co)) { g_fbCo.fetch_add(1, std::memory_order_relaxed); return false; }
    }

    // Access check (matches PRBF2.exe 0x69FCE5..0x69FD18)
    auto* selfBytes = reinterpret_cast<uint8_t*>(self);
    int callerAccess = (fullAccess || (selfBytes[proffsets::exe::kOldConsole_AccessOff] & 2)) ? 7 : 1;
    auto fnGetAccess = reinterpret_cast<FnCoGetInt>(coVt[0x14 / 4]);
    int objAccess = fnGetAccess(co);
    if (objAccess & 4) {
        if (selfBytes[proffsets::exe::kOldConsole_FromArchiveOff] == 0) { g_fbOther.fetch_add(1, std::memory_order_relaxed); return false; }
        if ((callerAccess & 2) == 0) { g_fbOther.fetch_add(1, std::memory_order_relaxed); return false; }
    } else if ((callerAccess & objAccess) == 0) {
        g_fbOther.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    // Type & arg-count validation (fall back on error or getter-with-args)
    auto fnGetType = reinterpret_cast<FnCoGetInt>(coVt[0x10 / 4]);
    if (fnGetType(co) == 2 && argCount > 0) { g_fbOther.fetch_add(1, std::memory_order_relaxed); return false; }
    auto fnMinArgs = reinterpret_cast<FnCoGetInt>(coVt[0x24 / 4]);
    auto fnMaxArgs = reinterpret_cast<FnCoGetInt>(coVt[0x28 / 4]);
    if (argCount < fnMinArgs(co) || argCount > fnMaxArgs(co)) { g_fbOther.fetch_add(1, std::memory_order_relaxed); return false; }

    // Populate reusable VC7.1 argument strings
    for (int a = 0; a < argCount; ++a) {
        assignVc71(frame.args[a], argSpans[a].p, argSpans[a].n);
    }

    // Set active console global (matches PRBF2.exe 0x69FF98) and invoke ConsoleObject::execute
    *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_ActiveConsole) = self;
    VC71String retBuf{};
    auto fnExec = reinterpret_cast<FnCoExecute>(coVt[0x54 / 4]);
    fnExec(co, &retBuf, frame.args, argCount);

    if (retBuf.size > 0 && out) {
        g_fnStrAppendStr(out, &retBuf);
    }
    if (retBuf.capacity >= 16u) {
        g_fnStrDtor(&retBuf);
    }

    g_fastExec.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void __fastcall hookExecuteLine(
    void* self, void* /*edx*/, const VC71String* cmd, VC71String* out,
    bool outputToConsole, bool outputError, bool addToHistory,
    bool suppressEcho, bool fullAccess) {
    if (!cmd || outputToConsole || addToHistory || g_recDepth >= kMaxRecDepth) {
        g_fbFlag.fetch_add(1, std::memory_order_relaxed);
        g_fallbacks.fetch_add(1, std::memory_order_relaxed);
        const int64_t t0 = g_logEnabled ? qpcNow() : 0;
        g_origExecLine(self, cmd, out, outputToConsole, outputError, addToHistory, suppressEcho, fullAccess);
        if (g_logEnabled) g_fbTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
        return;
    }

    auto* selfBytes = reinterpret_cast<uint8_t*>(self);
    if (*reinterpret_cast<void**>(selfBytes + proffsets::exe::kOldConsole_CompilerOff) != nullptr) {
        g_fbComp.fetch_add(1, std::memory_order_relaxed);
        g_fallbacks.fetch_add(1, std::memory_order_relaxed);
        const int64_t t0 = g_logEnabled ? qpcNow() : 0;
        g_origExecLine(self, cmd, out, outputToConsole, outputError, addToHistory, suppressEcho, fullAccess);
        if (g_logEnabled) g_fbTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
        return;
    }
    auto cmdHook = reinterpret_cast<FnCmdHook>(
        *reinterpret_cast<void**>(selfBytes + proffsets::exe::kOldConsole_CmdHookOff));

    const char* data = cmd->c_str();
    size_t totalLen = cmd->size;
    if (!data || totalLen == 0) return;

    RecDepthGuard depthGuard(g_recDepth);
    ScratchFrame& frame = g_frames[depthGuard.idx];
    ensureFrameInit(frame);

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
            g_fastBlankRem.fetch_add(1, std::memory_order_relaxed);
            continue;
        }

        // Retail handleCommand invokes m_handleCommandHook(rawLine, rawLen) first (e.g. rhooks.dll)
        if (cmdHook && len < 1020u) {
            char hookBuf[1024];
            std::memcpy(hookBuf, data + lineStart, len);
            hookBuf[len] = '\0';
            if (cmdHook(hookBuf, len)) {
                g_fbHook.fetch_add(1, std::memory_order_relaxed);
                continue;
            }
        }

        if (isNormalLevel(self)) {
            const int64_t t0 = g_logEnabled ? qpcNow() : 0;
            if (tryFastDispatchLine(self, data + lineStart, len, out, fullAccess, frame)) {
                if (g_logEnabled) g_fastTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
                continue;
            }
        } else {
            // Fast-skip dead lines inside beginRem, returning, or non-executing if branches
            void* lvl = *reinterpret_cast<void**>(selfBytes + proffsets::exe::kOldConsole_CurLevelOff);
            if (lvl) {
                auto* lb = reinterpret_cast<uint8_t*>(lvl);
                const char* lp = data + lineStart;
                size_t kwLen = 0;
                while (kwLen < len && !isSpace(lp[kwLen])) ++kwLen;

                if (lb[proffsets::exe::kConsoleLevel_ReturningOff] != 0) {
                    g_fastBlankRem.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
                if (*reinterpret_cast<int32_t*>(lb + proffsets::exe::kConsoleLevel_RemDepthOff) > 0) {
                    if (!ieqLit(lp, kwLen, "beginrem", 8) && !ieqLit(lp, kwLen, "endrem", 6)) {
                        g_fastBlankRem.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                } else if (*reinterpret_cast<int32_t*>(lb + proffsets::exe::kConsoleLevel_NoExecOff) > 0) {
                    if (!ieqLit(lp, kwLen, "beginnoexecution", 16) && !ieqLit(lp, kwLen, "endnoexecution", 14) &&
                        !ieqLit(lp, kwLen, "beginrem", 8) && !ieqLit(lp, kwLen, "endrem", 6)) {
                        g_fastBlankRem.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                } else if (lb[proffsets::exe::kConsoleLevel_WhileRecOff] == 0 &&
                           lb[proffsets::exe::kConsoleLevel_IfOpenOff] != 0 &&
                           lb[proffsets::exe::kConsoleLevel_ExecutingOff] == 0) {
                    if (!ieqLit(lp, kwLen, "if", 2) &&
                        !ieqLit(lp, kwLen, "elseif", 6) &&
                        !ieqLit(lp, kwLen, "else", 4) &&
                        !ieqLit(lp, kwLen, "endif", 5) &&
                        !ieqLit(lp, kwLen, "beginrem", 8) &&
                        !ieqLit(lp, kwLen, "endrem", 6) &&
                        !ieqLit(lp, kwLen, "beginnoexecution", 16) &&
                        !ieqLit(lp, kwLen, "endnoexecution", 14)) {
                        g_fastBlankRem.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                }
            }
            g_fbLevel.fetch_add(1, std::memory_order_relaxed);
        }

        // Fall back to retail executeLine for this single line (keywords, vars, blocks, errors).
        // Retail executeLine tests ios_base::eofbit after getline('\n'), so a trailing '\n' is mandatory!
        g_fallbacks.fetch_add(1, std::memory_order_relaxed);
        const int64_t t0 = g_logEnabled ? qpcNow() : 0;
        if (len + 1 < 1024u) {
            char lineBuf[1024];
            std::memcpy(lineBuf, data + lineStart, len);
            lineBuf[len] = '\n';
            lineBuf[len + 1] = '\0';
            assignVc71(frame.singleLine, lineBuf, len + 1);
        } else {
            std::string lineStr(data + lineStart, len);
            lineStr.push_back('\n');
            assignVc71(frame.singleLine, lineStr.c_str(), lineStr.size());
        }
        g_origExecLine(self, &frame.singleLine, out, outputToConsole, outputError, addToHistory, suppressEcho, fullAccess);
        if (g_logEnabled) g_fbTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
    }
}

} // namespace

void invalidateConsoleCache() {
    g_coCache.clear();
}

void installConsoleOptHooks(HMODULE exeMod, const Config& cfg, ConsoleOptLogFn logFn) {
    if (!cfg.optFastConsole || !exeMod || g_installed) return;

    g_logEnabled = cfg.logEnabled;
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

    g_fnGetConsoleObj = reinterpret_cast<FnGetConsoleObj>(g_exeBase + proffsets::exe::kFn_ConsoleObj_Get);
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

    const int slot = proffsets::exe::kSlot_OldConsole_ExecLine;
    const uintptr_t expectedFn = g_exeBase + proffsets::exe::kFn_OldConsole_ExecuteLine;
    void* origExec = nullptr;
    if (!patchVtableSlot(vt, static_cast<size_t>(slot), expectedFn,
                         reinterpret_cast<const void*>(&hookExecuteLine),
                         &origExec, logFn, "OldConsole::executeLine")) {
        return;
    }
    g_origExecLine = reinterpret_cast<FnExecLine>(origExec);

    g_coCache.reserve(4096);
    g_installed = true;
    if (logFn) logFn("L6 fast_console installed on OldConsole::executeLine (orig=%p)", reinterpret_cast<void*>(g_origExecLine));
}

void logConsoleOptStats(ConsoleOptLogFn logFn) {
    if (!logFn || !g_installed) return;
    const int64_t freq = qpcFreq();
    const double toMs = freq > 0 ? (1000.0 / static_cast<double>(freq)) : 0.0;
    logFn("L6 fast_console stats: fastExec=%llu (%.1fms) blankRem=%llu fallbacks=%llu (%.1fms) | cache(hits=%llu misses=%llu entries=%u)",
          static_cast<unsigned long long>(g_fastExec.load(std::memory_order_relaxed)),
          static_cast<double>(g_fastTicks.load(std::memory_order_relaxed)) * toMs,
          static_cast<unsigned long long>(g_fastBlankRem.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fallbacks.load(std::memory_order_relaxed)),
          static_cast<double>(g_fbTicks.load(std::memory_order_relaxed)) * toMs,
          static_cast<unsigned long long>(g_cacheHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_cacheMisses.load(std::memory_order_relaxed)),
          static_cast<unsigned>(g_coCache.size()));
    logFn("L6 fallback reasons: flag=%llu comp=%llu hook=%llu level=%llu noDot=%llu var=%llu co=%llu other=%llu",
          static_cast<unsigned long long>(g_fbFlag.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbComp.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbHook.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbLevel.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbNoDot.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbVar.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbCo.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_fbOther.load(std::memory_order_relaxed)));
}

} // namespace propti
