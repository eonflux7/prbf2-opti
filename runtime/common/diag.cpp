#include "diag.h"

#include <cpuid.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace prdiag {

namespace {

// ---------------------------------------------------------------------------
// Minimal public-domain SHA-256 implementation (zero external deps)
// ---------------------------------------------------------------------------
struct Sha256 {
    uint32_t state[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    uint64_t totalBits = 0;
    uint8_t buf[64]{};
    size_t bufLen = 0;

    static inline uint32_t rotr(uint32_t x, uint32_t n) noexcept {
        return (x >> n) | (x << (32u - n));
    }

    void compress(const uint8_t block[64]) noexcept {
        static constexpr uint32_t k[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
        };
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
        uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t s1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ ((~e) & g);
            const uint32_t t1 = h + s1 + ch + k[i] + w[i];
            const uint32_t s0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t t2 = s0 + maj;
            h = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        state[0] += a; state[1] += b; state[2] += c; state[3] += d;
        state[4] += e; state[5] += f; state[6] += g; state[7] += h;
    }

    void update(const uint8_t* data, size_t len) noexcept {
        totalBits += static_cast<uint64_t>(len) * 8u;
        size_t i = 0;
        if (bufLen > 0) {
            while (i < len && bufLen < 64) {
                buf[bufLen++] = data[i++];
            }
            if (bufLen == 64) {
                compress(buf);
                bufLen = 0;
            }
        }
        while (i + 64 <= len) {
            compress(data + i);
            i += 64;
        }
        while (i < len) {
            buf[bufLen++] = data[i++];
        }
    }

    std::string finalHex() {
        buf[bufLen++] = 0x80u;
        if (bufLen > 56) {
            while (bufLen < 64) buf[bufLen++] = 0;
            compress(buf);
            bufLen = 0;
        }
        while (bufLen < 56) buf[bufLen++] = 0;
        for (int i = 7; i >= 0; --i) {
            buf[bufLen++] = static_cast<uint8_t>((totalBits >> (i * 8)) & 0xFFu);
        }
        compress(buf);

        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.resize(64);
        for (int i = 0; i < 8; ++i) {
            for (int j = 0; j < 8; ++j) {
                out[i * 8 + j] = kHex[(state[i] >> ((7 - j) * 4)) & 0xFu];
            }
        }
        return out;
    }
};

std::string toLowerCopy(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string basenameOf(const std::string& p) {
    size_t pos = p.find_last_of("\\/");
    return (pos == std::string::npos) ? p : p.substr(pos + 1);
}

bool ensureDirRecursive(const std::string& dir) {
    if (dir.empty()) return false;
    DWORD attrs = GetFileAttributesA(dir.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return true;
    }
    size_t slash = dir.find_last_of("\\/");
    if (slash != std::string::npos && slash > 0) {
        std::string parent = dir.substr(0, slash);
        if (!(parent.size() == 2 && parent[1] == ':')) {
            ensureDirRecursive(parent);
        }
    }
    if (CreateDirectoryA(dir.c_str(), nullptr)) return true;
    DWORD err = GetLastError();
    return err == ERROR_ALREADY_EXISTS;
}

std::string makePrevLogPath(const std::string& path) {
    size_t dot = path.find_last_of('.');
    size_t slash = path.find_last_of("\\/");
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        return path.substr(0, dot) + ".prev" + path.substr(dot);
    }
    return path + ".prev";
}

bool tryInitLogFileInDir(const std::string& dir, const char* fileName, bool rotate, std::string& outPath) {
    if (dir.empty()) return false;
    if (!ensureDirRecursive(dir)) return false;
    std::string candidate = dir + "\\" + fileName;
    if (rotate) {
        DWORD attrs = GetFileAttributesA(candidate.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            std::string prev = makePrevLogPath(candidate);
            MoveFileExA(candidate.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }
    std::FILE* fp = std::fopen(candidate.c_str(), rotate ? "wb" : "ab");
    if (!fp) return false;
    std::fclose(fp);
    outPath = candidate;
    return true;
}

bool isMemReadable(const void* ptr, size_t len) noexcept {
    if (!ptr || len == 0) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    const uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    if (p < base) return false;
    const uintptr_t off = p - base;
    return off < mbi.RegionSize && len <= (mbi.RegionSize - off);
}

bool equalsIgnoreCase(const std::string& a, const char* b) {
    if (!b) return false;
    size_t n = std::strlen(b);
    if (a.size() != n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------------------
// Crash handler state (shared via named mutex across pr_opti.dll / pr_qol.dll)
// ---------------------------------------------------------------------------
std::atomic<uint32_t> g_levelResets{0};
std::atomic<uint32_t> g_deviceResets{0};
DWORD g_startTickMs = 0;

struct CrashConfig {
    char component[32]{};
    char version[32]{};
    char gitSha[32]{};
    char logDir[MAX_PATH]{};
    LogSink* sink = nullptr;
    bool writeMinidump = true;
    LPTOP_LEVEL_EXCEPTION_FILTER prevFilter = nullptr;
    std::atomic<bool> installed{false};
    std::atomic<bool> handled{false};
};

CrashConfig g_crash{};

const char* exceptionCodeName(DWORD code) noexcept {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:         return "ACCESS_VIOLATION";
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:    return "ARRAY_BOUNDS_EXCEEDED";
        case EXCEPTION_DATATYPE_MISALIGNMENT:    return "DATATYPE_MISALIGNMENT";
        case EXCEPTION_FLT_DIVIDE_BY_ZERO:       return "FLT_DIVIDE_BY_ZERO";
        case EXCEPTION_FLT_INVALID_OPERATION:    return "FLT_INVALID_OPERATION";
        case EXCEPTION_ILLEGAL_INSTRUCTION:      return "ILLEGAL_INSTRUCTION";
        case EXCEPTION_IN_PAGE_ERROR:            return "IN_PAGE_ERROR";
        case EXCEPTION_INT_DIVIDE_BY_ZERO:       return "INT_DIVIDE_BY_ZERO";
        case EXCEPTION_NONCONTINUABLE_EXCEPTION: return "NONCONTINUABLE_EXCEPTION";
        case EXCEPTION_PRIV_INSTRUCTION:         return "PRIV_INSTRUCTION";
        case EXCEPTION_STACK_OVERFLOW:           return "STACK_OVERFLOW";
        case 0xE06D7363u:                        return "MSVC_CXX_EXCEPTION";
        default:                                 return "UNKNOWN";
    }
}

void formatAddrModule(uintptr_t addr, char* out, size_t outSize) noexcept {
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(addr), &mod) && mod) {
        char modPath[MAX_PATH] = {};
        DWORD n = GetModuleFileNameA(mod, modPath, MAX_PATH);
        const char* baseName = "<unknown>";
        if (n > 0 && n < MAX_PATH) {
            const char* slash = std::strrchr(modPath, '\\');
            baseName = slash ? (slash + 1) : modPath;
        }
        uintptr_t rva = addr - reinterpret_cast<uintptr_t>(mod);
        std::snprintf(out, outSize, "%s+0x%08lX", baseName, static_cast<unsigned long>(rva));
    } else {
        std::snprintf(out, outSize, "<unmapped>");
    }
}

using FnMiniDumpWriteDump = BOOL(WINAPI*)(
    HANDLE hProcess,
    DWORD ProcessId,
    HANDLE hFile,
    UINT DumpType,
    void* ExceptionParam,
    void* UserStreamParam,
    void* CallbackParam);

struct MiniDumpExceptionInfo {
    DWORD threadId;
    EXCEPTION_POINTERS* exceptionPointers;
    BOOL clientPointers;
};

bool tryWriteMinidump(const char* dmpPath, EXCEPTION_POINTERS* ep) noexcept {
    HMODULE dbghelp = LoadLibraryA("dbghelp.dll");
    if (!dbghelp) return false;
    auto pWriteDump = reinterpret_cast<FnMiniDumpWriteDump>(
        reinterpret_cast<void*>(GetProcAddress(dbghelp, "MiniDumpWriteDump")));
    if (!pWriteDump) return false;

    HANDLE hFile = CreateFileA(dmpPath, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) return false;

    MiniDumpExceptionInfo mei{};
    mei.threadId = GetCurrentThreadId();
    mei.exceptionPointers = ep;
    mei.clientPointers = FALSE;

    // MiniDumpNormal (0x0) | MiniDumpWithThreadInfo (0x1000) | MiniDumpWithUnloadedModules (0x20)
    // Fall back to pure MiniDumpNormal if extended flags fail (e.g. older dbghelp / Wine).
    BOOL ok = pWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hFile,
                         0x00001020u, ep ? &mei : nullptr, nullptr, nullptr);
    if (!ok) {
        SetFilePointer(hFile, 0, nullptr, FILE_BEGIN);
        SetEndOfFile(hFile);
        ok = pWriteDump(GetCurrentProcess(), GetCurrentProcessId(), hFile,
                        0x00000000u, ep ? &mei : nullptr, nullptr, nullptr);
    }
    CloseHandle(hFile);
    return ok != FALSE;
}

LONG WINAPI unhandledExceptionFilter(EXCEPTION_POINTERS* ep) {
    if (!g_crash.handled.exchange(true, std::memory_order_acq_rel)) {
        // Cross-DLL dedup so if both pr_opti.dll and pr_qol.dll are loaded, only one writes the report.
        char evName[64];
        std::snprintf(evName, sizeof(evName), "Local\\PROptiCrashWritten_%lu",
                      static_cast<unsigned long>(GetCurrentProcessId()));
        HANDLE hEv = CreateEventA(nullptr, TRUE, FALSE, evName);
        bool alreadyWritten = (hEv != nullptr && GetLastError() == ERROR_ALREADY_EXISTS);

        if (!alreadyWritten && ep && ep->ExceptionRecord && g_crash.logDir[0] != '\0') {
            SYSTEMTIME st{};
            GetLocalTime(&st);

            const DWORD code = ep->ExceptionRecord->ExceptionCode;
            const uintptr_t addr = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
            char faultSym[160] = {};
            formatAddrModule(addr, faultSym, sizeof(faultSym));

            const DWORD uptimeMs = g_startTickMs ? (GetTickCount() - g_startTickMs) : 0;

            char crashLogPath[MAX_PATH] = {};
            std::snprintf(crashLogPath, sizeof(crashLogPath), "%s\\pr_opti_crash.log", g_crash.logDir);

            std::FILE* fp = std::fopen(crashLogPath, "wb");
            if (fp) {
                std::fprintf(fp, "=== PR Opti / PR QoL Crash Report ===\n");
                std::fprintf(fp, "Timestamp:  %04u-%02u-%02u %02u:%02u:%02u.%03u\n",
                             st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
                std::fprintf(fp, "Handler:    %s v%s (git=%s)\n",
                             g_crash.component, g_crash.version, g_crash.gitSha);
                std::fprintf(fp, "Process:    PID=%lu TID=%lu uptime=%.1fs levelResets=%u deviceResets=%u\n",
                             static_cast<unsigned long>(GetCurrentProcessId()),
                             static_cast<unsigned long>(GetCurrentThreadId()),
                             static_cast<double>(uptimeMs) / 1000.0,
                             static_cast<unsigned>(g_levelResets.load(std::memory_order_relaxed)),
                             static_cast<unsigned>(g_deviceResets.load(std::memory_order_relaxed)));
                std::fprintf(fp, "Exception:  0x%08lX (%s) at 0x%08lX [%s]\n",
                             static_cast<unsigned long>(code),
                             exceptionCodeName(code),
                             static_cast<unsigned long>(addr),
                             faultSym);
                if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
                    const ULONG_PTR op = ep->ExceptionRecord->ExceptionInformation[0];
                    const ULONG_PTR target = ep->ExceptionRecord->ExceptionInformation[1];
                    const char* opStr = (op == 0) ? "READ" : (op == 1) ? "WRITE" : (op == 8) ? "DEP_EXEC" : "OTHER";
                    std::fprintf(fp, "AV Detail:  %s address 0x%08lX\n",
                                 opStr, static_cast<unsigned long>(target));
                }

                if (ep->ContextRecord) {
                    const CONTEXT* c = ep->ContextRecord;
                    std::fprintf(fp, "\nRegisters (x86):\n");
                    std::fprintf(fp, "  EIP=0x%08lX  ESP=0x%08lX  EBP=0x%08lX  EFLAGS=0x%08lX\n",
                                 static_cast<unsigned long>(c->Eip),
                                 static_cast<unsigned long>(c->Esp),
                                 static_cast<unsigned long>(c->Ebp),
                                 static_cast<unsigned long>(c->EFlags));
                    std::fprintf(fp, "  EAX=0x%08lX  EBX=0x%08lX  ECX=0x%08lX  EDX=0x%08lX\n",
                                 static_cast<unsigned long>(c->Eax),
                                 static_cast<unsigned long>(c->Ebx),
                                 static_cast<unsigned long>(c->Ecx),
                                 static_cast<unsigned long>(c->Edx));
                    std::fprintf(fp, "  ESI=0x%08lX  EDI=0x%08lX\n",
                                 static_cast<unsigned long>(c->Esi),
                                 static_cast<unsigned long>(c->Edi));

                    // Frame-pointer walk (safe via VirtualQuery)
                    std::fprintf(fp, "\nCall Stack (EBP walk):\n");
                    std::fprintf(fp, "  #00 0x%08lX  %s\n", static_cast<unsigned long>(c->Eip), faultSym);
                    uintptr_t ebp = static_cast<uintptr_t>(c->Ebp);
                    for (int frame = 1; frame < 24 && ebp != 0 && (ebp & 3u) == 0; ++frame) {
                        if (!isMemReadable(reinterpret_cast<const void*>(ebp), 8)) break;
                        const uintptr_t nextEbp = *reinterpret_cast<const uintptr_t*>(ebp);
                        const uintptr_t retAddr = *reinterpret_cast<const uintptr_t*>(ebp + 4);
                        if (retAddr < 0x10000u) break;
                        char sym[160] = {};
                        formatAddrModule(retAddr, sym, sizeof(sym));
                        std::fprintf(fp, "  #%02d 0x%08lX  %s\n", frame, static_cast<unsigned long>(retAddr), sym);
                        if (nextEbp <= ebp) break;
                        ebp = nextEbp;
                    }

                    // Raw stack scan for return-address hints (helps when FPO/O2 omits frame pointers)
                    std::fprintf(fp, "\nStack Code Pointers (ESP scan):\n");
                    uintptr_t esp = static_cast<uintptr_t>(c->Esp) & ~static_cast<uintptr_t>(3u);
                    int shown = 0;
                    for (int i = 0; i < 64 && shown < 16; ++i) {
                        const uintptr_t slot = esp + static_cast<uintptr_t>(i) * 4u;
                        if (!isMemReadable(reinterpret_cast<const void*>(slot), 4)) break;
                        const uintptr_t val = *reinterpret_cast<const uintptr_t*>(slot);
                        if (val < 0x10000u) continue;
                        MEMORY_BASIC_INFORMATION mbi{};
                        if (VirtualQuery(reinterpret_cast<const void*>(val), &mbi, sizeof(mbi)) == 0) continue;
                        const DWORD execMask = PAGE_EXECUTE | PAGE_EXECUTE_READ |
                                               PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
                        if (mbi.State == MEM_COMMIT && (mbi.Protect & execMask) != 0) {
                            char sym[160] = {};
                            formatAddrModule(val, sym, sizeof(sym));
                            std::fprintf(fp, "  [ESP+0x%02X] 0x%08lX  %s\n",
                                         i * 4, static_cast<unsigned long>(val), sym);
                            ++shown;
                        }
                    }
                }

                // Loaded module map (critical for resolving any address to RVA)
                HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
                if (snap != INVALID_HANDLE_VALUE) {
                    std::fprintf(fp, "\nLoaded Modules:\n");
                    MODULEENTRY32 me{};
                    me.dwSize = sizeof(me);
                    if (Module32First(snap, &me)) {
                        do {
                            auto fpMod = inspectModule(me.hModule, false);
                            std::fprintf(fp, "  0x%08lX - 0x%08lX  ts=0x%08lX  %s\n",
                                         static_cast<unsigned long>(reinterpret_cast<uintptr_t>(me.modBaseAddr)),
                                         static_cast<unsigned long>(reinterpret_cast<uintptr_t>(me.modBaseAddr) + me.modBaseSize),
                                         static_cast<unsigned long>(fpMod.timeDateStamp),
                                         me.szModule);
                        } while (Module32Next(snap, &me));
                    }
                    CloseHandle(snap);
                }

                bool dmpOk = false;
                char dmpPath[MAX_PATH] = {};
                if (g_crash.writeMinidump) {
                    std::snprintf(dmpPath, sizeof(dmpPath), "%s\\pr_opti_crash.dmp", g_crash.logDir);
                    dmpOk = tryWriteMinidump(dmpPath, ep);
                    std::fprintf(fp, "\nMinidump:   %s (%s)\n", dmpOk ? dmpPath : "failed/unavailable",
                                 dmpOk ? "ok" : "skipped");
                }
                std::fclose(fp);

                if (g_crash.sink) {
                    g_crash.sink->writeForce(
                        "FATAL CRASH: code=0x%08lX (%s) at 0x%08lX [%s] tid=%lu uptime=%.1fs -> wrote %s (dmp=%d)",
                        static_cast<unsigned long>(code),
                        exceptionCodeName(code),
                        static_cast<unsigned long>(addr),
                        faultSym,
                        static_cast<unsigned long>(GetCurrentThreadId()),
                        static_cast<double>(uptimeMs) / 1000.0,
                        crashLogPath,
                        dmpOk ? 1 : 0);
                }
            }
        }
    }

    if (g_crash.prevFilter) {
        return g_crash.prevFilter(ep);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

// ---------------------------------------------------------------------------
// LogSink
// ---------------------------------------------------------------------------
void LogSink::init(const char* preferredDir, const char* fileName, const char* tagName, bool enableLog) {
    tag = tagName ? tagName : "pr";
    enabled = enableLog;
    fallbackUsed = false;

    const char* benchOut = std::getenv("PRBENCH_OUT_DIR");
    if (benchOut && benchOut[0] != '\0') {
        dir = benchOut;
        path = dir + "\\" + fileName;
        return;
    }

    std::string pref = (preferredDir && preferredDir[0]) ? std::string(preferredDir) : ".";
    if (tryInitLogFileInDir(pref, fileName, true, path)) {
        dir = pref;
        return;
    }

    // Fallback when PR:BF2 is inside a UAC-protected folder like C:\Program Files (x86)\...
    const char* localAppData = std::getenv("LOCALAPPDATA");
    if (localAppData && localAppData[0] != '\0') {
        std::string fbDir = std::string(localAppData) + "\\PROpti\\logs";
        if (tryInitLogFileInDir(fbDir, fileName, true, path)) {
            dir = fbDir;
            fallbackUsed = true;
            return;
        }
    }

    const char* tempDir = std::getenv("TEMP");
    if (tempDir && tempDir[0] != '\0') {
        std::string fbDir = std::string(tempDir) + "\\PROpti\\logs";
        if (tryInitLogFileInDir(fbDir, fileName, true, path)) {
            dir = fbDir;
            fallbackUsed = true;
            return;
        }
    }

    dir = pref;
    path = pref + "\\" + fileName;
}

void LogSink::writev(const char* fmt, va_list ap, bool forceWrite) {
    if ((!enabled && !forceWrite) || path.empty()) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);

    AcquireSRWLockExclusive(&lock);
    std::FILE* fp = std::fopen(path.c_str(), "ab");
    if (fp) {
        std::fprintf(fp, "%04u-%02u-%02u %02u:%02u:%02u.%03u [%s] ",
                     st.wYear, st.wMonth, st.wDay,
                     st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                     tag.c_str());
        std::vfprintf(fp, fmt, ap);
        std::fprintf(fp, "\n");
        std::fclose(fp);
    }
    ReleaseSRWLockExclusive(&lock);
}

void LogSink::write(const char* fmt, ...) {
    if (!enabled || path.empty()) return;
    va_list ap;
    va_start(ap, fmt);
    writev(fmt, ap, false);
    va_end(ap);
}

void LogSink::writeForce(const char* fmt, ...) {
    if (path.empty()) return;
    va_list ap;
    va_start(ap, fmt);
    writev(fmt, ap, true);
    va_end(ap);
}

// ---------------------------------------------------------------------------
// SHA-256 & PE Fingerprinting
// ---------------------------------------------------------------------------
std::string sha256File(const char* filePath) {
    if (!filePath || !filePath[0]) return {};
    std::FILE* fp = std::fopen(filePath, "rb");
    if (!fp) return {};

    Sha256 hasher;
    uint8_t buf[32768];
    for (;;) {
        size_t n = std::fread(buf, 1, sizeof(buf), fp);
        if (n > 0) hasher.update(buf, n);
        if (n < sizeof(buf)) break;
    }
    std::fclose(fp);
    return hasher.finalHex();
}

ModuleFingerprint inspectModule(HMODULE mod, bool computeHash) {
    ModuleFingerprint fp{};
    if (!mod) return fp;

    fp.base = reinterpret_cast<uintptr_t>(mod);
    char pathBuf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameA(mod, pathBuf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        fp.path = pathBuf;
        fp.basename = basenameOf(fp.path);
    }

    const auto* basePtr = reinterpret_cast<const uint8_t*>(mod);
    if (isMemReadable(basePtr, sizeof(IMAGE_DOS_HEADER))) {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(basePtr);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 && dos->e_lfanew < 0x10000) {
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(basePtr + dos->e_lfanew);
            if (isMemReadable(nt, sizeof(IMAGE_NT_HEADERS32)) && nt->Signature == IMAGE_NT_SIGNATURE) {
                fp.timeDateStamp = nt->FileHeader.TimeDateStamp;
                fp.sizeOfImage = nt->OptionalHeader.SizeOfImage;
                fp.checkSum = nt->OptionalHeader.CheckSum;
            }
        }
    }

    if (computeHash && !fp.path.empty()) {
        fp.sha256 = sha256File(fp.path.c_str());
    }
    return fp;
}

bool verifyRetailBinaries(HMODULE exeMod, HMODULE rendMod, bool allowUnverified, LogFn logFn) {
    const auto exeFp = inspectModule(exeMod, true);
    const auto rendFp = inspectModule(rendMod, true);

    const bool exeKnown = !exeFp.sha256.empty();
    const bool rendKnown = !rendFp.sha256.empty();
    const bool exeOk = !exeKnown || equalsIgnoreCase(exeFp.sha256, kRetailPrbf2ExeSha256);
    const bool rendOk = !rendKnown || equalsIgnoreCase(rendFp.sha256, kRetailRendDx9Sha256);

    if (logFn) {
        logFn("target PRBF2.exe:   base=0x%08lX img=0x%08lX ts=0x%08lX sha256=%.16s (%s)",
              static_cast<unsigned long>(exeFp.base),
              static_cast<unsigned long>(exeFp.sizeOfImage),
              static_cast<unsigned long>(exeFp.timeDateStamp),
              exeKnown ? exeFp.sha256.c_str() : "unreadable",
              !exeKnown ? "unknown" : (exeOk ? "verified v1.9.0.1" : "MISMATCH"));
        if (rendMod) {
            logFn("target RendDX9.dll: base=0x%08lX img=0x%08lX ts=0x%08lX sha256=%.16s (%s)",
                  static_cast<unsigned long>(rendFp.base),
                  static_cast<unsigned long>(rendFp.sizeOfImage),
                  static_cast<unsigned long>(rendFp.timeDateStamp),
                  rendKnown ? rendFp.sha256.c_str() : "unreadable",
                  !rendKnown ? "unknown" : (rendOk ? "verified v1.9.0.1" : "MISMATCH"));
        }
    }

    if (exeOk && rendOk) {
        return true;
    }

    if (allowUnverified) {
        if (logFn) {
            logFn("WARN: unverified PRBF2.exe / RendDX9.dll binary; continuing because allow_unverified=1");
        }
        return true;
    }

    if (logFn) {
        logFn("WARN: unverified PRBF2.exe / RendDX9.dll binary (game updated or non-retail build). "
              "Standing down safely to avoid crashes; update PR Opti/QoL or set allow_unverified=1 to override.");
    }
    return false;
}

bool isThreadSafeMemoryDll(HMODULE memMod, std::string& outStatus) {
    if (!memMod) {
        outStatus = "Memory.dll not loaded";
        return false;
    }

    using FnGetStatus = char*(__cdecl*)(const char*);
    auto pGetStatus = reinterpret_cast<FnGetStatus>(
        reinterpret_cast<void*>(GetProcAddress(memMod, "?getStatus@memory@hfe@dice@@YAPADPBD@Z")));
    if (!pGetStatus) {
        outStatus = "getStatus export missing";
        return false;
    }

    const char* st = pGetStatus(nullptr);
    if (!st || !isMemReadable(st, 1)) {
        outStatus = "null/unreadable status";
        return false;
    }

    std::string cleaned;
    for (size_t i = 0; i < 120 && st[i] != '\0'; ++i) {
        char c = st[i];
        if (c == '\r' || c == '\n') continue;
        cleaned.push_back(c);
    }
    outStatus = cleaned;
    std::string low = toLowerCopy(cleaned);
    return low.find("pr_opti") != std::string::npos || low.find("thread-safe") != std::string::npos;
}

// ---------------------------------------------------------------------------
// Environment & Conflict Module Census
// ---------------------------------------------------------------------------
void logEnvironmentCensus(LogFn logFn, HMODULE selfMod) {
    if (!logFn) return;

    // 1. OS & Wine/Proton version
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    std::string osStr = "Windows (unknown)";
    if (ntdll) {
        using FnRtlGetVersion = LONG(WINAPI*)(OSVERSIONINFOEXW*);
        auto pRtlGetVersion = reinterpret_cast<FnRtlGetVersion>(
            reinterpret_cast<void*>(GetProcAddress(ntdll, "RtlGetVersion")));
        if (pRtlGetVersion) {
            OSVERSIONINFOEXW osv{};
            osv.dwOSVersionInfoSize = sizeof(osv);
            if (pRtlGetVersion(&osv) == 0) {
                char buf[96];
                std::snprintf(buf, sizeof(buf), "Windows %lu.%lu (build %lu)",
                              static_cast<unsigned long>(osv.dwMajorVersion),
                              static_cast<unsigned long>(osv.dwMinorVersion),
                              static_cast<unsigned long>(osv.dwBuildNumber));
                osStr = buf;
            }
        }
    }

    BOOL isWow64 = FALSE;
    IsWow64Process(GetCurrentProcess(), &isWow64);

    std::string wineStr = "native";
    if (ntdll) {
        using FnWineVer = const char*(__cdecl*)();
        auto pWineVer = reinterpret_cast<FnWineVer>(
            reinterpret_cast<void*>(GetProcAddress(ntdll, "wine_get_version")));
        auto pWineBuild = reinterpret_cast<FnWineVer>(
            reinterpret_cast<void*>(GetProcAddress(ntdll, "wine_get_build_id")));
        if (pWineVer) {
            const char* v = pWineVer();
            const char* b = pWineBuild ? pWineBuild() : nullptr;
            wineStr = std::string("Wine ") + (v ? v : "?");
            if (b && b[0]) {
                wineStr += " [";
                wineStr += b;
                wineStr += "]";
            }
        }
    }

    // 2. CPU brand + cores + RAM
    char cpuBrand[49] = {};
    unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (__get_cpuid(0x80000000u, &eax, &ebx, &ecx, &edx) && eax >= 0x80000004u) {
        for (unsigned int i = 0; i < 3; ++i) {
            __get_cpuid(0x80000002u + i, &eax, &ebx, &ecx, &edx);
            std::memcpy(cpuBrand + i * 16 + 0, &eax, 4);
            std::memcpy(cpuBrand + i * 16 + 4, &ebx, 4);
            std::memcpy(cpuBrand + i * 16 + 8, &ecx, 4);
            std::memcpy(cpuBrand + i * 16 + 12, &edx, 4);
        }
        cpuBrand[48] = '\0';
    }
    const char* cpuTrim = cpuBrand;
    while (*cpuTrim == ' ') ++cpuTrim;

    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    MEMORYSTATUSEX memStat{};
    memStat.dwLength = sizeof(memStat);
    GlobalMemoryStatusEx(&memStat);
    const unsigned long ramMb = static_cast<unsigned long>(memStat.ullTotalPhys / (1024ull * 1024ull));

    logFn("env: pid=%lu os=\"%s\" wow64=%d runtime=\"%s\" cpu=\"%s\" cores=%lu ram=%luMB",
          static_cast<unsigned long>(GetCurrentProcessId()),
          osStr.c_str(),
          isWow64 ? 1 : 0,
          wineStr.c_str(),
          cpuTrim[0] ? cpuTrim : "unknown",
          static_cast<unsigned long>(si.dwNumberOfProcessors),
          ramMb);

    // 3. Loaded key modules & potential third-party overlay/hook conflict census
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) return;

    static const char* kConflictPatterns[] = {
        "reshade", "rtsshooks", "gameoverlayrenderer", "discordhook", "nvspcap",
        "owclient", "specialk", "graphics-hook", "amdihk", "fraps", "d3dgear",
        "dgvoodoo", "d3d9_chain", "wined3d", "dxgi", "vulkan-1", "sweetfx",
        "enb", "playclaw", "bandicam", "medal", "rivatuner", "afterburner",
        "mangohud", "vkbasalt", "galaxygaming", "epicgames", "eosovh"
    };

    char sysDir[MAX_PATH] = {};
    char winDir[MAX_PATH] = {};
    GetSystemDirectoryA(sysDir, MAX_PATH);
    GetWindowsDirectoryA(winDir, MAX_PATH);
    std::string winDirLow = toLowerCopy(winDir);
    if (!winDirLow.empty() && winDirLow.back() != '\\') winDirLow.push_back('\\');

    std::string selfDirLow;
    if (selfMod) {
        auto selfFp = inspectModule(selfMod, false);
        size_t sl = selfFp.path.find_last_of('\\');
        if (sl != std::string::npos) selfDirLow = toLowerCopy(selfFp.path.substr(0, sl + 1));
    }

    std::vector<std::string> conflicts;
    std::vector<std::string> notable;
    int totalMods = 0;

    MODULEENTRY32 me{};
    me.dwSize = sizeof(me);
    if (Module32First(snap, &me)) {
        do {
            ++totalMods;
            std::string nameLow = toLowerCopy(me.szModule);
            std::string pathLow = toLowerCopy(me.szExePath);

            bool isConflict = false;
            for (const char* pat : kConflictPatterns) {
                if (nameLow.find(pat) != std::string::npos) {
                    isConflict = true;
                    break;
                }
            }
            if (isConflict) {
                conflicts.push_back(me.szModule);
            }

            if (nameLow == "rhooks.dll" || nameLow == "bf2openal.dll" ||
                nameLow == "d3d9.dll" || nameLow == "d3d9_chain.dll" ||
                nameLow == "pr_opti.dll" || nameLow == "pr_qol.dll" ||
                nameLow == "memory.dll") {
                auto fp = inspectModule(me.hModule, false);
                char item[96];
                std::snprintf(item, sizeof(item), "%s(0x%08lX,ts=%08lX)",
                              me.szModule,
                              static_cast<unsigned long>(fp.sizeOfImage),
                              static_cast<unsigned long>(fp.timeDateStamp));
                notable.push_back(item);
            } else if (!winDirLow.empty() && pathLow.rfind(winDirLow, 0) != 0 &&
                       !selfDirLow.empty() && pathLow.rfind(selfDirLow, 0) != 0 &&
                       !isConflict && conflicts.size() < 24) {
                // External non-Windows, non-game-dir injected DLL
                conflicts.push_back(std::string(me.szModule) + "[ext]");
            }
        } while (Module32Next(snap, &me));
    }
    CloseHandle(snap);

    std::string keyJoined;
    for (size_t i = 0; i < notable.size(); ++i) {
        if (i > 0) keyJoined += " ";
        keyJoined += notable[i];
    }
    std::string confJoined;
    for (size_t i = 0; i < conflicts.size() && i < 20; ++i) {
        if (i > 0) confJoined += ", ";
        confJoined += conflicts[i];
    }

    logFn("mods: total=%d key=[%s] overlays_or_ext=[%s]",
          totalMods,
          keyJoined.empty() ? "none" : keyJoined.c_str(),
          confJoined.empty() ? "none" : confJoined.c_str());
}

// ---------------------------------------------------------------------------
// Breadcrumbs & Crash Handler
// ---------------------------------------------------------------------------
void noteLevelReset() {
    g_levelResets.fetch_add(1, std::memory_order_relaxed);
}

void noteDeviceReset() {
    g_deviceResets.fetch_add(1, std::memory_order_relaxed);
}

void installCrashHandler(const char* componentName,
                         const char* versionStr,
                         const char* gitShaStr,
                         const char* logDir,
                         LogSink* activeLogSink,
                         bool writeMinidump) {
    if (g_crash.installed.exchange(true, std::memory_order_acq_rel)) return;
    g_startTickMs = GetTickCount();
    std::snprintf(g_crash.component, sizeof(g_crash.component), "%s",
                  componentName ? componentName : "pr_opti");
    std::snprintf(g_crash.version, sizeof(g_crash.version), "%s",
                  versionStr ? versionStr : "unknown");
    std::snprintf(g_crash.gitSha, sizeof(g_crash.gitSha), "%s",
                  gitShaStr ? gitShaStr : "unknown");
    std::snprintf(g_crash.logDir, sizeof(g_crash.logDir), "%s",
                  logDir ? logDir : ".");
    g_crash.sink = activeLogSink;
    g_crash.writeMinidump = writeMinidump;
    g_crash.prevFilter = SetUnhandledExceptionFilter(&unhandledExceptionFilter);
}

} // namespace prdiag
