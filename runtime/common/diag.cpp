#include "diag.h"
#include "loader_status.h"
#include "srw_lock.h"
#include "timing.h"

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

bool ensureDirRecursiveW(const std::wstring& dir) {
    if (dir.empty()) return false;
    DWORD attrs = GetFileAttributesW(dir.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return true;
    }
    size_t slash = dir.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 0) {
        std::wstring parent = dir.substr(0, slash);
        if (!(parent.size() == 2 && parent[1] == L':')) {
            ensureDirRecursiveW(parent);
        }
    }
    if (CreateDirectoryW(dir.c_str(), nullptr)) return true;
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
    std::wstring wDir = utf8ToWide(dir.c_str());
    if (!ensureDirRecursiveW(wDir)) return false;
    std::string candidate = dir + "\\" + fileName;
    std::wstring wCandidate = utf8ToWide(candidate.c_str());
    if (rotate) {
        DWORD attrs = GetFileAttributesW(wCandidate.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            std::string prev = makePrevLogPath(candidate);
            std::wstring wPrev = utf8ToWide(prev.c_str());
            MoveFileExW(wCandidate.c_str(), wPrev.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }
    std::FILE* fp = _wfopen(wCandidate.c_str(), rotate ? L"wb" : L"ab");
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
// Crash handler state (shared via named event across pr_opti.dll / pr_qol.dll)
// ---------------------------------------------------------------------------
std::atomic<uint32_t> g_levelResets{0};
std::atomic<uint32_t> g_deviceResets{0};
uint64_t g_startTickMs = 0;

using FnBf2WriteMiniDump = void(__fastcall*)(EXCEPTION_POINTERS* ep, const wchar_t* dmpPath);

struct CrashConfig {
    char component[32]{};
    char version[32]{};
    char gitSha[32]{};
    char logDirUtf8[MAX_PATH * 2]{};
    wchar_t logDirW[MAX_PATH * 2]{};
    LogSink* sink = nullptr;
    bool writeMinidump = true;
    LPTOP_LEVEL_EXCEPTION_FILTER prevFilter = nullptr;
    FnBf2WriteMiniDump origBf2WriteMiniDump = nullptr;
    HANDLE winMainSehHookEvent = nullptr;
    std::atomic<bool> installed{false};
    std::atomic<bool> handled{false};
};

CrashConfig g_crash{};
HANDLE g_crashRotateEvent = nullptr;
HANDLE g_crashWrittenEvent = nullptr;

// Static crash formatting buffer (used strictly inside unhandledExceptionFilter after atomic CAS)
// so we avoid CRT fopen/malloc and keep stack usage minimal even on EXCEPTION_STACK_OVERFLOW.
char g_crashReportBuf[32768]{};
size_t g_crashReportLen = 0;

PR_PRINTF_ATTR(1, 2) void crashAppendFmt(const char* fmt, ...) noexcept {
    if (g_crashReportLen + 1 >= sizeof(g_crashReportBuf)) return;
    va_list ap;
    va_start(ap, fmt);
    int n = std::vsnprintf(g_crashReportBuf + g_crashReportLen,
                           sizeof(g_crashReportBuf) - g_crashReportLen, fmt, ap);
    va_end(ap);
    if (n > 0) {
        const size_t avail = sizeof(g_crashReportBuf) - 1 - g_crashReportLen;
        g_crashReportLen += std::min(static_cast<size_t>(n), avail);
    }
}

uint32_t readPeTimestampNoAlloc(HMODULE mod) noexcept {
    if (!mod) return 0;
    const auto* basePtr = reinterpret_cast<const uint8_t*>(mod);
    if (!isMemReadable(basePtr, sizeof(IMAGE_DOS_HEADER))) return 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(basePtr);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew >= 0x10000) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(basePtr + dos->e_lfanew);
    if (!isMemReadable(nt, sizeof(IMAGE_NT_HEADERS32)) || nt->Signature != IMAGE_NT_SIGNATURE) return 0;
    return nt->FileHeader.TimeDateStamp;
}

const char* exceptionCodeName(DWORD code) noexcept {
    switch (code) {
        case EXCEPTION_ACCESS_VIOLATION:         return "ACCESS_VIOLATION";
        case EXCEPTION_ARRAY_BOUNDS_EXCEEDED:    return "ARRAY_BOUNDS_EXCEEDED";
        case EXCEPTION_BREAKPOINT:               return "BREAKPOINT";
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
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(addr), &mod) && mod) {
        wchar_t modPathW[MAX_PATH] = {};
        DWORD n = GetModuleFileNameW(mod, modPathW, MAX_PATH);
        char baseUtf8[260] = "<unknown>";
        if (n > 0 && n < MAX_PATH) {
            const wchar_t* slash = std::wcsrchr(modPathW, L'\\');
            const wchar_t* baseW = slash ? (slash + 1) : modPathW;
            int cvt = WideCharToMultiByte(CP_UTF8, 0, baseW, -1, baseUtf8, sizeof(baseUtf8), nullptr, nullptr);
            if (cvt <= 0) {
                std::snprintf(baseUtf8, sizeof(baseUtf8), "<unknown>");
            }
        }
        uintptr_t rva = addr - reinterpret_cast<uintptr_t>(mod);
        std::snprintf(out, outSize, "%s+0x%08lX", baseUtf8, static_cast<unsigned long>(rva));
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

bool tryWriteMinidump(const wchar_t* dmpPathW, EXCEPTION_POINTERS* ep) noexcept {
    HMODULE dbghelp = LoadLibraryW(L"dbghelp.dll");
    if (!dbghelp) return false;
    auto pWriteDump = reinterpret_cast<FnMiniDumpWriteDump>(
        reinterpret_cast<void*>(GetProcAddress(dbghelp, "MiniDumpWriteDump")));
    if (!pWriteDump) return false;

    HANDLE hFile = CreateFileW(dmpPathW, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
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

void writeCrashFileW(const wchar_t* pathW, const char* data, size_t len) noexcept {
    HANDLE h = CreateFileW(pathW, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    size_t done = 0;
    while (done < len) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - done, 65536u));
        DWORD written = 0;
        if (!WriteFile(h, data + done, chunk, &written, nullptr) || written == 0) break;
        done += written;
    }
    FlushFileBuffers(h);
    CloseHandle(h);
}

void appendRawFileW(const wchar_t* pathW, const char* data, size_t len, bool flush = false) noexcept {
    if (!pathW || pathW[0] == L'\0' || !data || len == 0) return;
    HANDLE h = CreateFileW(pathW, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(h, zero, nullptr, FILE_END)) {
        CloseHandle(h);
        return;
    }
    size_t done = 0;
    while (done < len) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - done, 65536u));
        DWORD written = 0;
        if (!WriteFile(h, data + done, chunk, &written, nullptr) || written == 0) break;
        done += written;
    }
    if (flush) FlushFileBuffers(h);
    CloseHandle(h);
}

void captureCrashReport(EXCEPTION_POINTERS* ep, const char* sourceTag) noexcept {
    if (g_crash.handled.exchange(true, std::memory_order_acq_rel)) return;

    // Cross-DLL dedup so if both pr_opti.dll and pr_qol.dll are loaded, only one writes the report.
    char evName[64];
    std::snprintf(evName, sizeof(evName), "Local\\PROptiCrashWritten_%lu",
                  static_cast<unsigned long>(GetCurrentProcessId()));
    HANDLE hEv = CreateEventA(nullptr, TRUE, FALSE, evName);
    g_crashWrittenEvent = hEv;
    const bool alreadyWritten = (hEv != nullptr && GetLastError() == ERROR_ALREADY_EXISTS);
    if (alreadyWritten || !ep || !ep->ExceptionRecord || g_crash.logDirW[0] == L'\0') {
        return;
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);

    const DWORD code = ep->ExceptionRecord->ExceptionCode;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(ep->ExceptionRecord->ExceptionAddress);
    char faultSym[160] = {};
    formatAddrModule(addr, faultSym, sizeof(faultSym));

    const uint64_t uptimeMs = g_startTickMs ? (GetTickCount64() - g_startTickMs) : 0;

    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    const bool haveMem = (GlobalMemoryStatusEx(&ms) != FALSE);

    static wchar_t crashLogPathW[MAX_PATH * 2 + 32]{};
    static char crashLogPathUtf8[MAX_PATH * 2 + 32]{};
    std::swprintf(crashLogPathW, sizeof(crashLogPathW) / sizeof(crashLogPathW[0]),
                  L"%ls\\pr_opti_crash.log", g_crash.logDirW);
    std::snprintf(crashLogPathUtf8, sizeof(crashLogPathUtf8),
                  "%s\\pr_opti_crash.log", g_crash.logDirUtf8);

    g_crashReportLen = 0;
    crashAppendFmt("=== PR Opti / PR QoL Crash Report ===\n");
    crashAppendFmt("Timestamp:  %04u-%02u-%02u %02u:%02u:%02u.%03u\n",
                   st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    crashAppendFmt("Handler:    %s v%s (git=%s) via %s\n",
                   g_crash.component, g_crash.version, g_crash.gitSha,
                   sourceTag ? sourceTag : "unknown");
    crashAppendFmt("Process:    PID=%lu TID=%lu uptime=%.1fs levelResets=%u deviceResets=%u\n",
                   static_cast<unsigned long>(GetCurrentProcessId()),
                   static_cast<unsigned long>(GetCurrentThreadId()),
                   static_cast<double>(uptimeMs) / 1000.0,
                   static_cast<unsigned>(g_levelResets.load(std::memory_order_relaxed)),
                   static_cast<unsigned>(g_deviceResets.load(std::memory_order_relaxed)));
    if (haveMem) {
        crashAppendFmt("Memory:     VA_avail=%luMB/%luMB phys_avail=%luMB/%luMB\n",
                       static_cast<unsigned long>(ms.ullAvailVirtual / (1024ull * 1024ull)),
                       static_cast<unsigned long>(ms.ullTotalVirtual / (1024ull * 1024ull)),
                       static_cast<unsigned long>(ms.ullAvailPhys / (1024ull * 1024ull)),
                       static_cast<unsigned long>(ms.ullTotalPhys / (1024ull * 1024ull)));
    }
    crashAppendFmt("Exception:  0x%08lX (%s) at 0x%08lX [%s]\n",
                   static_cast<unsigned long>(code),
                   exceptionCodeName(code),
                   static_cast<unsigned long>(addr),
                   faultSym);
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        const ULONG_PTR op = ep->ExceptionRecord->ExceptionInformation[0];
        const ULONG_PTR target = ep->ExceptionRecord->ExceptionInformation[1];
        const char* opStr = (op == 0) ? "READ" : (op == 1) ? "WRITE" : (op == 8) ? "DEP_EXEC" : "OTHER";
        crashAppendFmt("AV Detail:  %s address 0x%08lX\n",
                       opStr, static_cast<unsigned long>(target));
    }

    if (ep->ContextRecord) {
        const CONTEXT* c = ep->ContextRecord;
        crashAppendFmt("\nRegisters (x86):\n");
        crashAppendFmt("  EIP=0x%08lX  ESP=0x%08lX  EBP=0x%08lX  EFLAGS=0x%08lX\n",
                       static_cast<unsigned long>(c->Eip),
                       static_cast<unsigned long>(c->Esp),
                       static_cast<unsigned long>(c->Ebp),
                       static_cast<unsigned long>(c->EFlags));
        crashAppendFmt("  EAX=0x%08lX  EBX=0x%08lX  ECX=0x%08lX  EDX=0x%08lX\n",
                       static_cast<unsigned long>(c->Eax),
                       static_cast<unsigned long>(c->Ebx),
                       static_cast<unsigned long>(c->Ecx),
                       static_cast<unsigned long>(c->Edx));
        crashAppendFmt("  ESI=0x%08lX  EDI=0x%08lX\n",
                       static_cast<unsigned long>(c->Esi),
                       static_cast<unsigned long>(c->Edi));

        // Frame-pointer walk (safe via VirtualQuery)
        crashAppendFmt("\nCall Stack (EBP walk):\n");
        crashAppendFmt("  #00 0x%08lX  %s\n", static_cast<unsigned long>(c->Eip), faultSym);
        uintptr_t ebp = static_cast<uintptr_t>(c->Ebp);
        for (int frame = 1; frame < 24 && ebp != 0 && (ebp & 3u) == 0; ++frame) {
            if (!isMemReadable(reinterpret_cast<const void*>(ebp), 8)) break;
            const uintptr_t nextEbp = *reinterpret_cast<const uintptr_t*>(ebp);
            const uintptr_t retAddr = *reinterpret_cast<const uintptr_t*>(ebp + 4);
            if (retAddr < 0x10000u) break;
            char sym[160] = {};
            formatAddrModule(retAddr, sym, sizeof(sym));
            crashAppendFmt("  #%02d 0x%08lX  %s\n", frame, static_cast<unsigned long>(retAddr), sym);
            if (nextEbp <= ebp) break;
            ebp = nextEbp;
        }

        // Raw stack scan for return-address hints (helps when FPO/O2 omits frame pointers)
        crashAppendFmt("\nStack Code Pointers (ESP scan):\n");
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
                crashAppendFmt("  [ESP+0x%02X] 0x%08lX  %s\n",
                               i * 4, static_cast<unsigned long>(val), sym);
                ++shown;
            }
        }
    }

    // Loaded module map (critical for resolving any address to RVA)
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap != INVALID_HANDLE_VALUE) {
        crashAppendFmt("\nLoaded Modules:\n");
        static MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap, &me)) {
            do {
                char modUtf8[260] = {};
                if (WideCharToMultiByte(CP_UTF8, 0, me.szModule, -1, modUtf8, sizeof(modUtf8), nullptr, nullptr) <= 0) {
                    std::snprintf(modUtf8, sizeof(modUtf8), "<unknown>");
                }
                const uint32_t ts = readPeTimestampNoAlloc(me.hModule);
                crashAppendFmt("  0x%08lX - 0x%08lX  ts=0x%08lX  %s\n",
                               static_cast<unsigned long>(reinterpret_cast<uintptr_t>(me.modBaseAddr)),
                               static_cast<unsigned long>(reinterpret_cast<uintptr_t>(me.modBaseAddr) + me.modBaseSize),
                               static_cast<unsigned long>(ts),
                               modUtf8);
            } while (Module32NextW(snap, &me));
        }
        CloseHandle(snap);
    }

    // Write pr_opti_crash.log BEFORE invoking dbghelp.dll / MiniDumpWriteDump so
    // loader-lock, stack-overflow, or VA-exhaustion failures never lose the crash log.
    writeCrashFileW(crashLogPathW, g_crashReportBuf, g_crashReportLen);

    bool dmpOk = false;
    static wchar_t dmpPathW[MAX_PATH * 2 + 32]{};
    static char dmpPathUtf8[MAX_PATH * 2 + 32]{};
    if (g_crash.writeMinidump) {
        std::swprintf(dmpPathW, sizeof(dmpPathW) / sizeof(dmpPathW[0]),
                      L"%ls\\pr_opti_crash.dmp", g_crash.logDirW);
        std::snprintf(dmpPathUtf8, sizeof(dmpPathUtf8),
                      "%s\\pr_opti_crash.dmp", g_crash.logDirUtf8);
        dmpOk = tryWriteMinidump(dmpPathW, ep);
        const size_t prevLen = g_crashReportLen;
        crashAppendFmt("\nMinidump:   %s (%s)\n", dmpOk ? dmpPathUtf8 : "failed/unavailable",
                       dmpOk ? "ok" : "skipped");
        if (g_crashReportLen > prevLen) {
            appendRawFileW(crashLogPathW, g_crashReportBuf + prevLen,
                           g_crashReportLen - prevLen, true);
        }
    }

    if (g_crash.sink) {
        g_crash.sink->writeForceNoBlock(
            "FATAL CRASH (%s): code=0x%08lX (%s) at 0x%08lX [%s] tid=%lu uptime=%.1fs -> wrote %s (dmp=%d)",
            sourceTag ? sourceTag : "unknown",
            static_cast<unsigned long>(code),
            exceptionCodeName(code),
            static_cast<unsigned long>(addr),
            faultSym,
            static_cast<unsigned long>(GetCurrentThreadId()),
            static_cast<double>(uptimeMs) / 1000.0,
            crashLogPathUtf8,
            dmpOk ? 1 : 0);
    }
}

PR_HOOK_ALIGN LONG WINAPI unhandledExceptionFilter(EXCEPTION_POINTERS* ep) {
    captureCrashReport(ep, "UnhandledExceptionFilter");
    if (g_crash.prevFilter) {
        return g_crash.prevFilter(ep);
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

// Retail PRBF2.exe WinMain wraps the entire game loop in __try/__except that calls
// 0x00433CD0(__fastcall, ecx=EXCEPTION_POINTERS*, edx=dmpPath) from 0x00402BB8,
// returns EXCEPTION_EXECUTE_HANDLER, and exits WinMain with code 42 -> ExitProcess(42).
// Without hooking this call site, SetUnhandledExceptionFilter is never reached on main-thread crashes.
PR_HOOK_ALIGN void __fastcall hookWinMainExceptMiniDump(EXCEPTION_POINTERS* ep, const wchar_t* dmpPath) {
    captureCrashReport(ep, "WinMain __except");
    if (g_crash.origBf2WriteMiniDump) {
        g_crash.origBf2WriteMiniDump(ep, dmpPath);
    }
}

void installWinMainExceptCrashHook() noexcept {
    char evName[64];
    std::snprintf(evName, sizeof(evName), "Local\\PROptiWinMainSehHooked_%lu",
                  static_cast<unsigned long>(GetCurrentProcessId()));
    HANDLE hEv = CreateEventA(nullptr, TRUE, FALSE, evName);
    if (hEv && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hEv);
        return;
    }
    g_crash.winMainSehHookEvent = hEv;

    HMODULE exeMod = GetModuleHandleA(nullptr);
    if (!exeMod) return;
    const uintptr_t exeBase = reinterpret_cast<uintptr_t>(exeMod);
    auto* callSite = reinterpret_cast<uint8_t*>(exeBase + 0x002BB8u);
    auto* targetFn = reinterpret_cast<uint8_t*>(exeBase + 0x033CD0u);
    static constexpr uint8_t kExpectedCall[5] = { 0xE8, 0x13, 0x11, 0x03, 0x00 };
    static constexpr uint8_t kExpectedPrologue[6] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x14 };
    if (!isMemReadable(callSite, sizeof(kExpectedCall)) ||
        !isMemReadable(targetFn, sizeof(kExpectedPrologue))) {
        return;
    }
    if (std::memcmp(callSite, kExpectedCall, sizeof(kExpectedCall)) != 0 ||
        std::memcmp(targetFn, kExpectedPrologue, sizeof(kExpectedPrologue)) != 0) {
        return;
    }

    g_crash.origBf2WriteMiniDump = reinterpret_cast<FnBf2WriteMiniDump>(targetFn);
    DWORD oldProt = 0;
    if (!VirtualProtect(callSite, 5, PAGE_EXECUTE_READWRITE, &oldProt)) return;
    const int32_t rel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(&hookWinMainExceptMiniDump) - (reinterpret_cast<uintptr_t>(callSite) + 5u));
    callSite[0] = 0xE8u;
    std::memcpy(callSite + 1, &rel, 4);
    DWORD dummy = 0;
    VirtualProtect(callSite, 5, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), callSite, 5);
}

void rotatePriorCrashArtifactsOnce(const wchar_t* logDirW) {
    if (!logDirW || logDirW[0] == L'\0') return;
    if (!getEnvUtf8(L"PRBENCH_OUT_DIR").empty()) return;

    char evName[64];
    std::snprintf(evName, sizeof(evName), "Local\\PROptiCrashRotated_%lu",
                  static_cast<unsigned long>(GetCurrentProcessId()));
    HANDLE hEv = CreateEventA(nullptr, TRUE, FALSE, evName);
    if (hEv && GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(hEv);
        return;
    }
    // Keep handle open for process lifetime so sibling DLL sees ERROR_ALREADY_EXISTS.
    g_crashRotateEvent = hEv;

    const std::wstring base(logDirW);
    const std::wstring curLog = base + L"\\pr_opti_crash.log";
    const std::wstring prevLog = base + L"\\pr_opti_crash.prev.log";
    const std::wstring curDmp = base + L"\\pr_opti_crash.dmp";
    const std::wstring prevDmp = base + L"\\pr_opti_crash.prev.dmp";

    DWORD logAttrs = GetFileAttributesW(curLog.c_str());
    const bool hasCurLog = (logAttrs != INVALID_FILE_ATTRIBUTES && (logAttrs & FILE_ATTRIBUTE_DIRECTORY) == 0);
    DWORD dmpAttrs = GetFileAttributesW(curDmp.c_str());
    const bool hasCurDmp = (dmpAttrs != INVALID_FILE_ATTRIBUTES && (dmpAttrs & FILE_ATTRIBUTE_DIRECTORY) == 0);

    if (hasCurLog || hasCurDmp) {
        if (hasCurLog) {
            MoveFileExW(curLog.c_str(), prevLog.c_str(), MOVEFILE_REPLACE_EXISTING);
        } else {
            DeleteFileW(prevLog.c_str());
        }
        if (hasCurDmp) {
            MoveFileExW(curDmp.c_str(), prevDmp.c_str(), MOVEFILE_REPLACE_EXISTING);
        } else {
            DeleteFileW(prevDmp.c_str());
        }
    } else {
        // Previous session did not crash: clear 1-session-old crash artifacts so stale crashes don't linger forever.
        DeleteFileW(prevLog.c_str());
        DeleteFileW(prevDmp.c_str());
    }
}

} // namespace

// ---------------------------------------------------------------------------
// UTF-8 <-> UTF-16 Win32 Path Helpers
// ---------------------------------------------------------------------------
std::wstring utf8ToWide(const char* utf8) {
    if (!utf8 || !utf8[0]) return {};
    int needed = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, nullptr, 0);
    UINT cp = CP_UTF8;
    DWORD flags = MB_ERR_INVALID_CHARS;
    if (needed <= 0) {
        cp = CP_ACP;
        flags = 0;
        needed = MultiByteToWideChar(cp, flags, utf8, -1, nullptr, 0);
        if (needed <= 0) return {};
    }
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    MultiByteToWideChar(cp, flags, utf8, -1, out.data(), needed);
    return out;
}

std::string wideToUtf8(const wchar_t* wide, size_t len) {
    if (!wide || len == 0) return {};
    if (len == static_cast<size_t>(-1) && !wide[0]) return {};
    const int srcLen = (len == static_cast<size_t>(-1)) ? -1 : static_cast<int>(len);
    int needed = WideCharToMultiByte(CP_UTF8, 0, wide, srcLen, nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    const size_t outLen = (srcLen == -1) ? static_cast<size_t>(needed - 1) : static_cast<size_t>(needed);
    std::string out(outLen, '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide, srcLen, out.data(), needed, nullptr, nullptr);
    return out;
}

std::string getModuleDirUtf8(HMODULE mod) {
    wchar_t buf[MAX_PATH * 2] = {};
    DWORD n = GetModuleFileNameW(mod, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    if (n == 0 || n >= sizeof(buf) / sizeof(buf[0])) return ".";
    wchar_t* slash = std::wcsrchr(buf, L'\\');
    if (slash) *slash = L'\0';
    std::string dir = wideToUtf8(buf);
    return dir.empty() ? "." : dir;
}

std::string getEnvUtf8(const wchar_t* name) {
    if (!name || !name[0]) return {};
    DWORD needed = GetEnvironmentVariableW(name, nullptr, 0);
    if (needed == 0) return {};
    std::wstring wbuf(needed, L'\0');
    DWORD got = GetEnvironmentVariableW(name, wbuf.data(), needed);
    if (got == 0 || got >= needed) return {};
    wbuf.resize(got);
    return wideToUtf8(wbuf.c_str(), wbuf.size());
}

std::FILE* fopenUtf8(const char* utf8Path, const wchar_t* mode) {
    if (!utf8Path || !utf8Path[0] || !mode) return nullptr;
    std::wstring wPath = utf8ToWide(utf8Path);
    if (wPath.empty()) return nullptr;
    return _wfopen(wPath.c_str(), mode);
}

// ---------------------------------------------------------------------------
// LogSink
// ---------------------------------------------------------------------------
void LogSink::init(const char* preferredDir, const char* fileName, const char* tagName, bool enableLog) {
    tag = tagName ? tagName : "pr";
    enabled = enableLog;
    fallbackUsed = false;
    pathW[0] = L'\0';

    auto storePathW = [&]() {
        std::wstring wp = utf8ToWide(path.c_str());
        if (!wp.empty() && wp.size() < MAX_PATH) {
            std::memcpy(pathW, wp.c_str(), (wp.size() + 1) * sizeof(wchar_t));
        } else {
            pathW[0] = L'\0';
        }
    };

    std::string benchOut = getEnvUtf8(L"PRBENCH_OUT_DIR");
    if (!benchOut.empty()) {
        dir = benchOut;
        path = dir + "\\" + fileName;
        storePathW();
        return;
    }

    std::string pref = (preferredDir && preferredDir[0]) ? std::string(preferredDir) : ".";
    if (tryInitLogFileInDir(pref, fileName, true, path)) {
        dir = pref;
        storePathW();
        return;
    }

    // Fallback when PR:BF2 is inside a UAC-protected folder like C:\Program Files (x86)\...
    std::string localAppData = getEnvUtf8(L"LOCALAPPDATA");
    if (!localAppData.empty()) {
        std::string fbDir = localAppData + "\\PROpti\\logs";
        if (tryInitLogFileInDir(fbDir, fileName, true, path)) {
            dir = fbDir;
            fallbackUsed = true;
            storePathW();
            return;
        }
    }

    std::string tempDir = getEnvUtf8(L"TEMP");
    if (!tempDir.empty()) {
        std::string fbDir = tempDir + "\\PROpti\\logs";
        if (tryInitLogFileInDir(fbDir, fileName, true, path)) {
            dir = fbDir;
            fallbackUsed = true;
            storePathW();
            return;
        }
    }

    dir = pref;
    path = pref + "\\" + fileName;
    storePathW();
}

void LogSink::writeRawv(const char* fmt, va_list ap, bool forceWrite) noexcept {
    if (!fmt || (!enabled && !forceWrite) || pathW[0] == L'\0') return;
    if (!TryAcquireSRWLockExclusive(&lock)) {
        return;
    }

    SYSTEMTIME st{};
    GetLocalTime(&st);

    char buf[2048];
    int prefixLen = std::snprintf(buf, sizeof(buf),
                                  "%04u-%02u-%02u %02u:%02u:%02u.%03u [%s] ",
                                  st.wYear, st.wMonth, st.wDay,
                                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                                  tag.c_str());
    size_t len = 0;
    if (prefixLen > 0) {
        len = std::min(static_cast<size_t>(prefixLen), sizeof(buf) - 2u);
        if (len + 2u < sizeof(buf)) {
            int msgLen = std::vsnprintf(buf + len, sizeof(buf) - len - 1u, fmt, ap);
            if (msgLen > 0) {
                const size_t avail = sizeof(buf) - len - 2u;
                len += std::min(static_cast<size_t>(msgLen), avail);
            }
        }
        buf[len++] = '\n';
        buf[len] = '\0';
    }
    if (len > 0) {
        appendRawFileW(pathW, buf, len, false);
    }
    ReleaseSRWLockExclusive(&lock);
}

void LogSink::writev(const char* fmt, va_list ap, bool forceWrite, bool nonBlocking) {
    if (!fmt || (!enabled && !forceWrite)) return;

    // Never allocate heap memory or acquire CRT stdio locks during crash/detach/non-blocking writes.
    if (nonBlocking || detaching.load(std::memory_order_acquire)) {
        writeRawv(fmt, ap, forceWrite);
        return;
    }
    if (path.empty()) return;

    SYSTEMTIME st{};
    GetLocalTime(&st);

    AcquireSRWLockExclusive(&lock);
    if (detaching.load(std::memory_order_acquire)) {
        ReleaseSRWLockExclusive(&lock);
        writeRawv(fmt, ap, forceWrite);
        return;
    }

    std::FILE* fp = fopenUtf8(path.c_str(), L"ab");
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

void LogSink::writeForceNoBlock(const char* fmt, ...) {
    if (pathW[0] == L'\0') return;
    va_list ap;
    va_start(ap, fmt);
    writeRawv(fmt, ap, true);
    va_end(ap);
}

// ---------------------------------------------------------------------------
// SHA-256 & PE Fingerprinting
// ---------------------------------------------------------------------------
std::string sha256File(const char* filePath) {
    if (!filePath || !filePath[0]) return {};
    std::FILE* fp = fopenUtf8(filePath, L"rb");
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
    wchar_t pathBufW[MAX_PATH * 2] = {};
    DWORD n = GetModuleFileNameW(mod, pathBufW, static_cast<DWORD>(sizeof(pathBufW) / sizeof(pathBufW[0])));
    if (n > 0 && n < sizeof(pathBufW) / sizeof(pathBufW[0])) {
        fp.path = wideToUtf8(pathBufW, n);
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

namespace {

constexpr uint32_t kSharedBinVerifyMagic = 0x50524256u; // "PRBV"
constexpr uint32_t kBinVerifyBitExe = 1u << 0;
constexpr uint32_t kBinVerifyBitRend = 1u << 1;

struct SharedBinVerify {
    std::atomic<uint32_t> magic;
    uint32_t pid;
    uint64_t exeSize;
    uint64_t exeWriteTime;
    uint64_t rendSize;
    uint64_t rendWriteTime;
    std::atomic<uint32_t> verifiedMask;
    std::atomic<uint32_t> okMask;
};
static_assert(std::atomic<uint32_t>::is_always_lock_free, "SharedBinVerify atomics must be lock-free");

struct BinVerifyMapping {
    HANDLE handle = nullptr;
    SharedBinVerify* view = nullptr;
    uint32_t pid = 0;
};

BinVerifyMapping g_binVerifyMapping{};
INIT_ONCE g_binVerifyOnce = INIT_ONCE_STATIC_INIT;

PR_HOOK_ALIGN BOOL CALLBACK initSharedBinVerifyOnce(PINIT_ONCE, PVOID, PVOID*) {
    BinVerifyMapping m{};
    const DWORD pid = GetCurrentProcessId();
    char mapName[64];
    std::snprintf(mapName, sizeof(mapName), "Local\\PROptiBinVerify_%lu",
                  static_cast<unsigned long>(pid));
    HANDLE hMap = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                     0, sizeof(SharedBinVerify), mapName);
    if (!hMap) return TRUE;
    const bool created = (GetLastError() != ERROR_ALREADY_EXISTS);
    void* ptr = MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedBinVerify));
    if (!ptr) {
        CloseHandle(hMap);
        return TRUE;
    }
    auto* sbv = static_cast<SharedBinVerify*>(ptr);
    if (created) {
        sbv->pid = pid;
        sbv->exeSize = 0;
        sbv->exeWriteTime = 0;
        sbv->rendSize = 0;
        sbv->rendWriteTime = 0;
        sbv->verifiedMask.store(0u, std::memory_order_relaxed);
        sbv->okMask.store(0u, std::memory_order_relaxed);
        sbv->magic.store(kSharedBinVerifyMagic, std::memory_order_release);
    }
    m.handle = hMap;
    m.view = sbv;
    m.pid = pid;
    g_binVerifyMapping = m;
    return TRUE;
}

// Keep a process-lifetime handle open (intentionally leaked at exit) so the second
// DLL (pr_opti.dll / pr_qol.dll) always finds the same mapping within this process.
const BinVerifyMapping& getSharedBinVerifyMapping() {
    InitOnceExecuteOnce(&g_binVerifyOnce, &initSharedBinVerifyOnce, nullptr, nullptr);
    return g_binVerifyMapping;
}

bool queryFileStamp(const std::string& path, uint64_t& outSize, uint64_t& outWriteTime) {
    if (path.empty()) return false;
    std::wstring wPath = utf8ToWide(path.c_str());
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(wPath.c_str(), GetFileExInfoStandard, &fad)) return false;
    outSize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
              static_cast<uint64_t>(fad.nFileSizeLow);
    outWriteTime = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                   static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
    return true;
}

} // namespace

BinaryVerifyResult verifyRetailBinariesDetailed(HMODULE exeMod, HMODULE rendMod, bool allowUnverified, LogFn logFn) {
    BinaryVerifyResult res{};
    auto exeFp = inspectModule(exeMod, false);
    auto rendFp = inspectModule(rendMod, false);

    const BinVerifyMapping& shared = getSharedBinVerifyMapping();
    SharedBinVerify* sbv = shared.view;
    const bool sbvReady = (sbv != nullptr &&
                           sbv->magic.load(std::memory_order_acquire) == kSharedBinVerifyMagic &&
                           sbv->pid == shared.pid);

    auto verifyOne = [&](ModuleFingerprint& fp, uint32_t bit, const char* expectedSha256,
                         uint64_t* cachedSize, uint64_t* cachedWriteTime,
                         bool& outKnown, bool& outOk, bool& outCached) {
        outKnown = false;
        outOk = true;
        outCached = false;
        if (fp.path.empty()) return;

        uint64_t fileSize = 0;
        uint64_t writeTime = 0;
        const bool haveStamp = queryFileStamp(fp.path, fileSize, writeTime);

        if (sbvReady && cachedSize && cachedWriteTime && haveStamp &&
            (sbv->verifiedMask.load(std::memory_order_acquire) & bit) != 0u &&
            *cachedSize == fileSize &&
            *cachedWriteTime == writeTime) {
            outKnown = true;
            outOk = (sbv->okMask.load(std::memory_order_relaxed) & bit) != 0u;
            outCached = true;
            return;
        }

        fp.sha256 = sha256File(fp.path.c_str());
        outKnown = !fp.sha256.empty();
        outOk = !outKnown || equalsIgnoreCase(fp.sha256, expectedSha256);

        if (sbvReady && cachedSize && cachedWriteTime && haveStamp && outKnown) {
            *cachedSize = fileSize;
            *cachedWriteTime = writeTime;
            if (outOk) {
                sbv->okMask.fetch_or(bit, std::memory_order_relaxed);
            } else {
                sbv->okMask.fetch_and(~bit, std::memory_order_relaxed);
            }
            sbv->verifiedMask.fetch_or(bit, std::memory_order_release);
        }
    };

    bool exeKnown = false, exeOk = true, exeCached = false;
    bool rendKnown = false, rendOk = true, rendCached = false;

    verifyOne(exeFp, kBinVerifyBitExe, kRetailPrbf2ExeSha256,
              sbv ? &sbv->exeSize : nullptr,
              sbv ? &sbv->exeWriteTime : nullptr,
              exeKnown, exeOk, exeCached);
    if (rendMod) {
        verifyOne(rendFp, kBinVerifyBitRend, kRetailRendDx9Sha256,
                  sbv ? &sbv->rendSize : nullptr,
                  sbv ? &sbv->rendWriteTime : nullptr,
                  rendKnown, rendOk, rendCached);
    }

    if (logFn) {
        const char* exeHashStr = exeCached ? (exeOk ? kRetailPrbf2ExeSha256 : "mismatch")
                                           : (exeKnown ? exeFp.sha256.c_str() : "unreadable");
        const char* exeStatus = !exeKnown ? "unknown"
                              : exeCached ? (exeOk ? "verified v1.9.0.1, cached" : "MISMATCH, cached")
                                          : (exeOk ? "verified v1.9.0.1" : "MISMATCH");
        logFn("target PRBF2.exe:   base=0x%08lX img=0x%08lX ts=0x%08lX sha256=%.16s (%s)",
              static_cast<unsigned long>(exeFp.base),
              static_cast<unsigned long>(exeFp.sizeOfImage),
              static_cast<unsigned long>(exeFp.timeDateStamp),
              exeHashStr,
              exeStatus);
        if (rendMod) {
            const char* rendHashStr = rendCached ? (rendOk ? kRetailRendDx9Sha256 : "mismatch")
                                                 : (rendKnown ? rendFp.sha256.c_str() : "unreadable");
            const char* rendStatus = !rendKnown ? "unknown"
                                   : rendCached ? (rendOk ? "verified v1.9.0.1, cached" : "MISMATCH, cached")
                                                : (rendOk ? "verified v1.9.0.1" : "MISMATCH");
            logFn("target RendDX9.dll: base=0x%08lX img=0x%08lX ts=0x%08lX sha256=%.16s (%s)",
                  static_cast<unsigned long>(rendFp.base),
                  static_cast<unsigned long>(rendFp.sizeOfImage),
                  static_cast<unsigned long>(rendFp.timeDateStamp),
                  rendHashStr,
                  rendStatus);
        }
    }

    res.exeOk = exeOk;
    res.rendOk = rendOk;
    if (exeOk && rendOk) {
        res.allowed = true;
        return res;
    }

    if (allowUnverified) {
        if (logFn) {
            logFn("WARN: unverified PRBF2.exe / RendDX9.dll binary; continuing because allow_unverified=1");
        }
        res.allowed = true;
        return res;
    }

    if (logFn) {
        logFn("WARN: unverified PRBF2.exe / RendDX9.dll binary (game updated or non-retail build). "
              "Standing down safely to avoid crashes; update PR Opti/QoL or set allow_unverified=1 to override.");
    }
    res.allowed = false;
    return res;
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

    wchar_t winDirW[MAX_PATH * 2] = {};
    DWORD wn = GetWindowsDirectoryW(winDirW, static_cast<DWORD>(sizeof(winDirW) / sizeof(winDirW[0])));
    std::string winDirLow = (wn > 0) ? toLowerCopy(wideToUtf8(winDirW, wn)) : std::string();
    if (!winDirLow.empty() && winDirLow.back() != '\\') winDirLow.push_back('\\');

    std::string selfDirLow;
    if (selfMod) {
        auto selfFp = inspectModule(selfMod, false);
        size_t sl = selfFp.path.find_last_of('\\');
        if (sl != std::string::npos) selfDirLow = toLowerCopy(selfFp.path.substr(0, sl + 1));
    }

    std::vector<std::string> conflicts;
    std::vector<std::string> notable;
    bool dxvkActive = false;
    bool dxvkFromLoader = false;
    if (HMODULE loaderMod = GetModuleHandleA("d3d9.dll")) {
        auto fn = reinterpret_cast<prloader::FnGetLoaderStatus>(
            reinterpret_cast<void*>(GetProcAddress(loaderMod, "PrLoader_GetStatus")));
        if (fn) {
            if (const prloader::LoaderStatus* st = fn()) {
                if (st->structSize >= sizeof(prloader::LoaderStatus) &&
                    st->abiVersion == prloader::kLoaderStatusAbiVersion &&
                    st->d3dBackend[0] != '\0') {
                    dxvkFromLoader = true;
                    dxvkActive = (std::strncmp(st->d3dBackend, "DXVK", 4) == 0);
                }
            }
        }
    }
    if (!dxvkFromLoader) {
        dxvkActive = (GetModuleHandleA("d3d9_dxvk.dll") != nullptr ||
                      GetModuleHandleA("winevulkan.dll") != nullptr);
    }
    int totalMods = 0;

    MODULEENTRY32W me{};
    me.dwSize = sizeof(me);
    if (Module32FirstW(snap, &me)) {
        do {
            ++totalMods;
            std::string modName = wideToUtf8(me.szModule);
            std::string exePath = wideToUtf8(me.szExePath);
            std::string nameLow = toLowerCopy(modName);
            std::string pathLow = toLowerCopy(exePath);

            bool isConflict = false;
            for (const char* pat : kConflictPatterns) {
                if (dxvkActive && std::strcmp(pat, "vulkan-1") == 0) {
                    continue;
                }
                if (nameLow.find(pat) != std::string::npos) {
                    isConflict = true;
                    break;
                }
            }
            if (isConflict) {
                conflicts.push_back(modName);
            }

            if (nameLow == "rhooks.dll" || nameLow == "bf2openal.dll" ||
                nameLow == "d3d9.dll" || nameLow == "d3d9_chain.dll" ||
                nameLow == "d3d9_dxvk.dll" ||
                (dxvkActive && nameLow == "vulkan-1.dll") ||
                nameLow == "pr_opti.dll" || nameLow == "pr_qol.dll" ||
                nameLow == "memory.dll") {
                auto fp = inspectModule(me.hModule, false);
                char item[96];
                std::snprintf(item, sizeof(item), "%s(0x%08lX,ts=%08lX)",
                              modName.c_str(),
                              static_cast<unsigned long>(fp.sizeOfImage),
                              static_cast<unsigned long>(fp.timeDateStamp));
                notable.push_back(item);
            } else if (!winDirLow.empty() && pathLow.rfind(winDirLow, 0) != 0 &&
                       !selfDirLow.empty() && pathLow.rfind(selfDirLow, 0) != 0 &&
                       !isConflict && conflicts.size() < 24) {
                // External non-Windows, non-game-dir injected DLL
                conflicts.push_back(modName + "[ext]");
            }
        } while (Module32NextW(snap, &me));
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
    g_startTickMs = GetTickCount64();
    std::snprintf(g_crash.component, sizeof(g_crash.component), "%s",
                  componentName ? componentName : "pr_opti");
    std::snprintf(g_crash.version, sizeof(g_crash.version), "%s",
                  versionStr ? versionStr : "unknown");
    std::snprintf(g_crash.gitSha, sizeof(g_crash.gitSha), "%s",
                  gitShaStr ? gitShaStr : "unknown");
    const char* dirUtf8 = (logDir && logDir[0]) ? logDir : ".";
    std::snprintf(g_crash.logDirUtf8, sizeof(g_crash.logDirUtf8), "%s", dirUtf8);
    std::wstring dirW = utf8ToWide(dirUtf8);
    if (dirW.size() >= sizeof(g_crash.logDirW) / sizeof(g_crash.logDirW[0])) {
        dirW.resize(sizeof(g_crash.logDirW) / sizeof(g_crash.logDirW[0]) - 1);
    }
    std::memcpy(g_crash.logDirW, dirW.c_str(), (dirW.size() + 1) * sizeof(wchar_t));
    rotatePriorCrashArtifactsOnce(g_crash.logDirW);
    g_crash.sink = activeLogSink;
    g_crash.writeMinidump = writeMinidump;
    g_crash.prevFilter = SetUnhandledExceptionFilter(&unhandledExceptionFilter);
    installWinMainExceptCrashHook();
}

} // namespace prdiag
