// Standalone zero-overhead d3d9.dll loader shim for pr_opti.dll & pr_qol.dll.
//
// Forwards all D3D9 exports directly to the real system d3d9.dll (no proxy
// wrapper objects, zero per-frame overhead). When hosted inside PRBF2.exe or
// BF2.exe, loads sibling pr_opti.dll and pr_qol.dll on Direct3DCreate9()
// (after RendDX9.dll is loaded), records load diagnostics + GPU adapter info
// to d3d9_loader.log, and invokes PrOpti_Init() / PrQol_Init(). Non-game
// processes (e.g. PRLauncher.exe) receive a pure silent passthrough.

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d9.h>

#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <cwctype>

#include "loader_status.h"

#ifndef PR_OPTI_VERSION_STR
#define PR_OPTI_VERSION_STR "1.7.0-beta.1"
#endif
#ifndef PR_OPTI_GIT_SHA_STR
#define PR_OPTI_GIT_SHA_STR "unknown"
#endif

namespace {

constexpr size_t kPathCap = MAX_PATH * 2;

HMODULE g_selfModule = nullptr;
HMODULE g_realD3D9 = nullptr;
std::atomic<bool> g_realD3D9IsDxvk{false};
std::atomic<bool> g_dxvkFallbackSucceeded{false};
std::atomic<bool> g_fsoDisabledLogged{false};
HMODULE g_chainAddonDll = nullptr;
HMODULE g_optDll = nullptr;
HMODULE g_qolDll = nullptr;
INIT_ONCE g_logInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_realInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_optInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_qolInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_statusInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_updateInitOnce = INIT_ONCE_STATIC_INIT;
SRWLOCK g_logLock = SRWLOCK_INIT;
SRWLOCK g_statusLock = SRWLOCK_INIT;
SRWLOCK g_dxvkFallbackLock = SRWLOCK_INIT;
wchar_t g_logPathW[kPathCap] = {};
std::atomic<bool> g_gpuLogged{false};
prloader::LoaderStatus g_status{};

using FnDirect3DCreate9 = IDirect3D9*(WINAPI*)(UINT);
using FnDirect3DCreate9Ex = HRESULT(WINAPI*)(UINT, IDirect3D9Ex**);
using FnD3DPERF_BeginEvent = int(WINAPI*)(D3DCOLOR, LPCWSTR);
using FnD3DPERF_EndEvent = int(WINAPI*)();
using FnD3DPERF_GetStatus = DWORD(WINAPI*)();
using FnD3DPERF_QueryRepeatFrame = BOOL(WINAPI*)();
using FnD3DPERF_SetMarker = void(WINAPI*)(D3DCOLOR, LPCWSTR);
using FnD3DPERF_SetOptions = void(WINAPI*)(DWORD);
using FnD3DPERF_SetRegion = void(WINAPI*)(D3DCOLOR, LPCWSTR);
using FnDebugSetMute = void(WINAPI*)();
using FnEnableMaxWinShim = int(WINAPI*)(UINT);
using FnPrOptiInit = int(WINAPI*)();
using FnPrOptiShutdown = void(WINAPI*)();
using FnPrQolOnDirect3DCreate9 = void(WINAPI*)(IDirect3D9*);

std::atomic<FnDirect3DCreate9> pDirect3DCreate9{nullptr};
std::atomic<FnDirect3DCreate9Ex> pDirect3DCreate9Ex{nullptr};
std::atomic<FnD3DPERF_BeginEvent> pD3DPERF_BeginEvent{nullptr};
std::atomic<FnD3DPERF_EndEvent> pD3DPERF_EndEvent{nullptr};
std::atomic<FnD3DPERF_GetStatus> pD3DPERF_GetStatus{nullptr};
std::atomic<FnD3DPERF_QueryRepeatFrame> pD3DPERF_QueryRepeatFrame{nullptr};
std::atomic<FnD3DPERF_SetMarker> pD3DPERF_SetMarker{nullptr};
std::atomic<FnD3DPERF_SetOptions> pD3DPERF_SetOptions{nullptr};
std::atomic<FnD3DPERF_SetRegion> pD3DPERF_SetRegion{nullptr};
std::atomic<FnDebugSetMute> pDebugSetMute{nullptr};
std::atomic<FnEnableMaxWinShim> pEnableMaxWinShim{nullptr};
FnPrQolOnDirect3DCreate9 pPrQolOnDirect3DCreate9 = nullptr;

bool equalsIgnoreCaseW(const wchar_t* a, const wchar_t* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (std::towlower(*a) != std::towlower(*b)) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == L'\0' && *b == L'\0';
}

void wideToUtf8Buf(const wchar_t* wide, char* out, size_t outCap) {
    if (!out || outCap == 0) return;
    out[0] = '\0';
    if (!wide || !wide[0]) return;
    int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, out, static_cast<int>(outCap), nullptr, nullptr);
    if (n <= 0) out[0] = '\0';
}

bool getEnvW(const wchar_t* name, wchar_t* out, size_t outCap) {
    if (!name || !out || outCap == 0) return false;
    DWORD n = GetEnvironmentVariableW(name, out, static_cast<DWORD>(outCap));
    if (n == 0 || n >= outCap) {
        out[0] = L'\0';
        return false;
    }
    return true;
}

bool isTargetGameProcess() {
    wchar_t exePath[kPathCap] = {};
    DWORD n = GetModuleFileNameW(nullptr, exePath, static_cast<DWORD>(kPathCap));
    if (n == 0 || n >= kPathCap) return false;
    const wchar_t* base = std::wcsrchr(exePath, L'\\');
    base = base ? (base + 1) : exePath;
    return equalsIgnoreCaseW(base, L"PRBF2.exe") || equalsIgnoreCaseW(base, L"BF2.exe");
}

bool getModuleDirW(HMODULE mod, wchar_t* out, size_t outCap) {
    if (!out || outCap == 0) return false;
    DWORD n = GetModuleFileNameW(mod, out, static_cast<DWORD>(outCap));
    if (n == 0 || n >= outCap) {
        if (outCap >= 2) {
            out[0] = L'.';
            out[1] = L'\0';
            return true;
        }
        out[0] = L'\0';
        return false;
    }
    wchar_t* slash = std::wcsrchr(out, L'\\');
    if (slash) *slash = L'\0';
    return true;
}

bool joinPathW(wchar_t* out, size_t outCap, const wchar_t* dir, const wchar_t* name) {
    if (!out || outCap == 0 || !dir || !name) return false;
    int n = std::swprintf(out, outCap, L"%ls\\%ls", dir, name);
    return n > 0 && static_cast<size_t>(n) < outCap;
}

bool ensureDirRecursiveW(const wchar_t* dir) {
    if (!dir || dir[0] == L'\0') return false;
    DWORD attrs = GetFileAttributesW(dir);
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return true;

    wchar_t buf[kPathCap] = {};
    int len = std::swprintf(buf, kPathCap, L"%ls", dir);
    if (len <= 0 || static_cast<size_t>(len) >= kPathCap) return false;

    for (wchar_t* p = buf; *p; ++p) {
        if ((*p == L'\\' || *p == L'/') && p > buf) {
            if (p - buf == 2 && buf[1] == L':') continue;
            const wchar_t saved = *p;
            *p = L'\0';
            DWORD a = GetFileAttributesW(buf);
            if (a == INVALID_FILE_ATTRIBUTES) {
                CreateDirectoryW(buf, nullptr);
            }
            *p = saved;
        }
    }
    if (CreateDirectoryW(buf, nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

bool tryOpenLogInDirW(const wchar_t* dir, bool rotate, wchar_t* outPath, size_t outCap) {
    if (!ensureDirRecursiveW(dir)) return false;
    wchar_t cur[kPathCap] = {};
    if (!joinPathW(cur, kPathCap, dir, L"d3d9_loader.log")) return false;
    if (rotate) {
        DWORD attrs = GetFileAttributesW(cur);
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            wchar_t prev[kPathCap] = {};
            if (joinPathW(prev, kPathCap, dir, L"d3d9_loader.prev.log")) {
                MoveFileExW(cur, prev, MOVEFILE_REPLACE_EXISTING);
            }
        }
    }
    std::FILE* fp = _wfopen(cur, rotate ? L"wb" : L"ab");
    if (!fp) return false;
    std::fclose(fp);
    int n = std::swprintf(outPath, outCap, L"%ls", cur);
    return n > 0 && static_cast<size_t>(n) < outCap;
}

void loaderLog(const char* fmt, ...) {
    SYSTEMTIME st{};
    GetLocalTime(&st);

    AcquireSRWLockExclusive(&g_logLock);
    if (g_logPathW[0] != L'\0') {
        std::FILE* fp = _wfopen(g_logPathW, L"ab");
        if (fp) {
            std::fprintf(fp, "%04u-%02u-%02u %02u:%02u:%02u.%03u [d3d9_loader] ",
                         st.wYear, st.wMonth, st.wDay,
                         st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
            va_list ap;
            va_start(ap, fmt);
            std::vfprintf(fp, fmt, ap);
            va_end(ap);
            std::fprintf(fp, "\n");
            std::fclose(fp);
        }
    }
    ReleaseSRWLockExclusive(&g_logLock);
}

BOOL CALLBACK initLogCallback(PINIT_ONCE, PVOID, PVOID*) {
    if (!isTargetGameProcess()) return TRUE;

    bool fallbackUsed = false;
    wchar_t benchOut[kPathCap] = {};
    if (getEnvW(L"PRBENCH_OUT_DIR", benchOut, kPathCap)) {
        AcquireSRWLockExclusive(&g_logLock);
        if (!joinPathW(g_logPathW, kPathCap, benchOut, L"d3d9_loader.log")) {
            g_logPathW[0] = L'\0';
        }
        ReleaseSRWLockExclusive(&g_logLock);
    } else {
        wchar_t modDir[kPathCap] = {};
        wchar_t chosen[kPathCap] = {};
        bool ok = false;
        if (getModuleDirW(g_selfModule, modDir, kPathCap)) {
            ok = tryOpenLogInDirW(modDir, true, chosen, kPathCap);
        }
        if (!ok) {
            wchar_t lad[kPathCap] = {};
            wchar_t fallbackDir[kPathCap] = {};
            if (getEnvW(L"LOCALAPPDATA", lad, kPathCap) &&
                joinPathW(fallbackDir, kPathCap, lad, L"PROpti\\logs")) {
                ok = tryOpenLogInDirW(fallbackDir, true, chosen, kPathCap);
                if (ok) fallbackUsed = true;
            }
        }
        if (!ok) {
            wchar_t tmp[kPathCap] = {};
            wchar_t fallbackDir[kPathCap] = {};
            if (getEnvW(L"TEMP", tmp, kPathCap) &&
                joinPathW(fallbackDir, kPathCap, tmp, L"PROpti\\logs")) {
                ok = tryOpenLogInDirW(fallbackDir, true, chosen, kPathCap);
                if (ok) fallbackUsed = true;
            }
        }
        if (ok) {
            AcquireSRWLockExclusive(&g_logLock);
            std::swprintf(g_logPathW, kPathCap, L"%ls", chosen);
            ReleaseSRWLockExclusive(&g_logLock);
        }
    }

    wchar_t exePathW[kPathCap] = {};
    GetModuleFileNameW(nullptr, exePathW, static_cast<DWORD>(kPathCap));
    const wchar_t* baseW = std::wcsrchr(exePathW, L'\\');
    baseW = baseW ? (baseW + 1) : exePathW;
    char baseUtf8[260] = {};
    wideToUtf8Buf(baseW, baseUtf8, sizeof(baseUtf8));
    loaderLog("init: version=%s git=%s pid=%lu host=%s",
              PR_OPTI_VERSION_STR, PR_OPTI_GIT_SHA_STR,
              static_cast<unsigned long>(GetCurrentProcessId()), baseUtf8);
    if (fallbackUsed) {
        char pathUtf8[kPathCap * 2] = {};
        wideToUtf8Buf(g_logPathW, pathUtf8, sizeof(pathUtf8));
        loaderLog("WARN: game folder not writable; writing loader log to fallback %s", pathUtf8);
    }
    return TRUE;
}

void ensureLogInit() {
    InitOnceExecuteOnce(&g_logInitOnce, initLogCallback, nullptr, nullptr);
}

void logGpuAdapterOnce(IDirect3D9* d3d) {
    if (!d3d || !isTargetGameProcess()) return;
    if (g_gpuLogged.exchange(true, std::memory_order_acq_rel)) return;
    D3DADAPTER_IDENTIFIER9 ident{};
    HRESULT hr = d3d->GetAdapterIdentifier(D3DADAPTER_DEFAULT, 0, &ident);
    if (SUCCEEDED(hr)) {
        const DWORD hi = static_cast<DWORD>(ident.DriverVersion.HighPart);
        const DWORD lo = static_cast<DWORD>(ident.DriverVersion.LowPart);
        loaderLog("gpu: desc=\"%s\" driver=\"%s\" ver=%u.%u.%u.%u vendor=0x%04lX device=0x%04lX",
                  ident.Description,
                  ident.Driver,
                  static_cast<unsigned>((hi >> 16) & 0xFFFFu),
                  static_cast<unsigned>(hi & 0xFFFFu),
                  static_cast<unsigned>((lo >> 16) & 0xFFFFu),
                  static_cast<unsigned>(lo & 0xFFFFu),
                  static_cast<unsigned long>(ident.VendorId),
                  static_cast<unsigned long>(ident.DeviceId));
    } else {
        loaderLog("gpu: GetAdapterIdentifier failed (hr=0x%08lX)", static_cast<unsigned long>(hr));
    }
}

struct ChainDllInfo {
    bool validPe = false;
    bool hasDirect3DCreate9 = false;
    bool isReShade = false;
    bool isMultiApiHookDll = false;
    bool isDxvk = false;
};

bool equalsIgnoreCaseA(const char* a, const char* b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (std::tolower(static_cast<unsigned char>(*a)) !=
            std::tolower(static_cast<unsigned char>(*b))) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

bool bytesContainAscii(const uint8_t* haystack, size_t haystackLen, const char* needle) {
    if (!haystack || !needle) return false;
    const size_t needleLen = std::strlen(needle);
    if (needleLen == 0 || haystackLen < needleLen) return false;
    const uint8_t first = static_cast<uint8_t>(needle[0]);
    const uint8_t* p = haystack;
    size_t remaining = haystackLen - needleLen + 1;
    while (remaining > 0) {
        const auto* hit = static_cast<const uint8_t*>(std::memchr(p, first, remaining));
        if (!hit) return false;
        if (std::memcmp(hit, needle, needleLen) == 0) return true;
        const size_t adv = static_cast<size_t>(hit - p) + 1;
        p += adv;
        remaining -= adv;
    }
    return false;
}

size_t peRvaToOffset(uint32_t rva,
                     const IMAGE_NT_HEADERS32* nt,
                     const IMAGE_SECTION_HEADER* sections,
                     uint16_t numSections,
                     size_t fileSize) {
    if (rva < nt->OptionalHeader.SizeOfHeaders && rva < fileSize) {
        return rva;
    }
    for (uint16_t i = 0; i < numSections; ++i) {
        const IMAGE_SECTION_HEADER& s = sections[i];
        const uint32_t span = (s.Misc.VirtualSize > s.SizeOfRawData)
                                  ? s.Misc.VirtualSize
                                  : s.SizeOfRawData;
        if (rva >= s.VirtualAddress && (rva - s.VirtualAddress) < span) {
            const uint32_t rel = rva - s.VirtualAddress;
            if (rel < s.SizeOfRawData && rel <= fileSize && s.PointerToRawData <= fileSize - rel) {
                return static_cast<size_t>(s.PointerToRawData) + static_cast<size_t>(rel);
            }
            return static_cast<size_t>(-1);
        }
    }
    return static_cast<size_t>(-1);
}

// Inspect a sibling 32-bit PE DLL's export table before LoadLibraryW() so we can
// identify ReShade (or similar multi-API hook DLLs) without running its DllMain.
ChainDllInfo inspectChainDllExports(const wchar_t* path) {
    ChainDllInfo info{};
    HANDLE file = CreateFileW(path, GENERIC_READ,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return info;

    LARGE_INTEGER liSize{};
    if (!GetFileSizeEx(file, &liSize) ||
        liSize.QuadPart < static_cast<LONGLONG>(sizeof(IMAGE_DOS_HEADER)) ||
        liSize.QuadPart > static_cast<LONGLONG>(256u * 1024u * 1024u)) {
        CloseHandle(file);
        return info;
    }
    const size_t fileSize = static_cast<size_t>(liSize.QuadPart);

    HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping) {
        CloseHandle(file);
        return info;
    }
    const uint8_t* base = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
    if (!base) {
        CloseHandle(mapping);
        CloseHandle(file);
        return info;
    }

    bool hasD3D11 = false;
    bool hasDxgi = false;
    bool hasOpengl = false;
    bool hasVulkanImport = false;

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic == IMAGE_DOS_SIGNATURE &&
        dos->e_lfanew >= static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) &&
        static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS32) <= fileSize) {
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
        if (nt->Signature == IMAGE_NT_SIGNATURE &&
            nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
            const uint16_t numSections = nt->FileHeader.NumberOfSections;
            const size_t secOff = static_cast<size_t>(dos->e_lfanew) +
                                  offsetof(IMAGE_NT_HEADERS32, OptionalHeader) +
                                  nt->FileHeader.SizeOfOptionalHeader;
            const size_t secBytes = static_cast<size_t>(numSections) * sizeof(IMAGE_SECTION_HEADER);
            if (secOff <= fileSize && secBytes <= fileSize - secOff) {
                info.validPe = true;
                const auto* sections = reinterpret_cast<const IMAGE_SECTION_HEADER*>(base + secOff);
                if (nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_EXPORT) {
                    const IMAGE_DATA_DIRECTORY& expDirRef =
                        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
                    if (expDirRef.VirtualAddress != 0 && expDirRef.Size != 0) {
                        const size_t expOff = peRvaToOffset(expDirRef.VirtualAddress, nt, sections,
                                                            numSections, fileSize);
                        if (expOff != static_cast<size_t>(-1) &&
                            sizeof(IMAGE_EXPORT_DIRECTORY) <= fileSize - expOff) {
                            const auto* expDir =
                                reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + expOff);
                            const uint32_t numNames = expDir->NumberOfNames < 65536u
                                                          ? expDir->NumberOfNames
                                                          : 65536u;
                            const size_t namesOff = peRvaToOffset(expDir->AddressOfNames, nt,
                                                                  sections, numSections, fileSize);
                            if (namesOff != static_cast<size_t>(-1) &&
                                static_cast<size_t>(numNames) * sizeof(uint32_t) <= fileSize - namesOff) {
                                const auto* nameRvas =
                                    reinterpret_cast<const uint32_t*>(base + namesOff);
                                for (uint32_t i = 0; i < numNames; ++i) {
                                    const size_t sOff = peRvaToOffset(nameRvas[i], nt, sections,
                                                                      numSections, fileSize);
                                    if (sOff == static_cast<size_t>(-1) || sOff >= fileSize) continue;
                                    const char* name = reinterpret_cast<const char*>(base + sOff);
                                    const size_t maxLen = (fileSize - sOff) < 256u ? (fileSize - sOff) : 256u;
                                    if (std::memchr(name, '\0', maxLen) == nullptr) continue;

                                    if (std::strcmp(name, "Direct3DCreate9") == 0) {
                                        info.hasDirect3DCreate9 = true;
                                    } else if (std::strcmp(name, "ReShadeVersion") == 0 ||
                                               std::strcmp(name, "ReShadeRegisterAddon") == 0 ||
                                               std::strcmp(name, "ReShadeLogMessage") == 0) {
                                        info.isReShade = true;
                                    } else if (std::strcmp(name, "D3D11CreateDevice") == 0) {
                                        hasD3D11 = true;
                                    } else if (std::strcmp(name, "CreateDXGIFactory") == 0) {
                                        hasDxgi = true;
                                    } else if (std::strcmp(name, "wglCreateContext") == 0) {
                                        hasOpengl = true;
                                    }
                                }
                            }
                        }
                    }
                }
                if (nt->OptionalHeader.NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_IMPORT) {
                    const IMAGE_DATA_DIRECTORY& impDirRef =
                        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
                    if (impDirRef.VirtualAddress != 0 && impDirRef.Size >= sizeof(IMAGE_IMPORT_DESCRIPTOR)) {
                        const size_t impOff = peRvaToOffset(impDirRef.VirtualAddress, nt, sections,
                                                            numSections, fileSize);
                        if (impOff != static_cast<size_t>(-1) && impOff < fileSize &&
                            sizeof(IMAGE_IMPORT_DESCRIPTOR) <= fileSize - impOff) {
                            const size_t maxDescs = (fileSize - impOff) / sizeof(IMAGE_IMPORT_DESCRIPTOR);
                            const size_t cap = maxDescs < 512u ? maxDescs : 512u;
                            const auto* descs =
                                reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + impOff);
                            for (size_t i = 0; i < cap; ++i) {
                                if (descs[i].Name == 0 && descs[i].FirstThunk == 0 &&
                                    descs[i].OriginalFirstThunk == 0) {
                                    break;
                                }
                                if (descs[i].Name == 0) continue;
                                const size_t nameOff = peRvaToOffset(descs[i].Name, nt, sections,
                                                                     numSections, fileSize);
                                if (nameOff == static_cast<size_t>(-1) || nameOff >= fileSize) continue;
                                const char* dllName = reinterpret_cast<const char*>(base + nameOff);
                                const size_t maxLen = (fileSize - nameOff) < 128u ? (fileSize - nameOff) : 128u;
                                if (std::memchr(dllName, '\0', maxLen) == nullptr) continue;
                                if (equalsIgnoreCaseA(dllName, "vulkan-1.dll")) {
                                    hasVulkanImport = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    info.isMultiApiHookDll = info.hasDirect3DCreate9 && hasD3D11 && hasDxgi && hasOpengl;
    if (info.validPe && !info.isReShade && !info.isMultiApiHookDll && info.hasDirect3DCreate9) {
        info.isDxvk = hasVulkanImport ||
                      (fileSize <= 64u * 1024u * 1024u &&
                       bytesContainAscii(base, fileSize, "d3d9.maxFrameLatency"));
    }

    UnmapViewOfFile(base);
    CloseHandle(mapping);
    CloseHandle(file);
    return info;
}

bool trimQuotesAndSpaceW(wchar_t* buf) {
    if (!buf || !buf[0]) return false;
    wchar_t* start = buf;
    while (*start == L' ' || *start == L'\t' || *start == L'"') ++start;
    size_t len = std::wcslen(start);
    while (len > 0 && (start[len - 1] == L' ' || start[len - 1] == L'\t' || start[len - 1] == L'"')) {
        --len;
    }
    if (len == 0) {
        buf[0] = L'\0';
        return false;
    }
    if (start != buf) {
        std::wmemmove(buf, start, len);
    }
    buf[len] = L'\0';
    return true;
}

bool iniHasReShadeExplicitProxy(const wchar_t* iniPath) {
    DWORD attrs = GetFileAttributesW(iniPath);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    if (GetPrivateProfileIntW(L"PROXY", L"EnableProxyLibrary", 0, iniPath) == 0) {
        return false;
    }
    wchar_t proxyLib[kPathCap] = {};
    DWORD n = GetPrivateProfileStringW(L"PROXY", L"ProxyLibrary", L"", proxyLib,
                                       static_cast<DWORD>(kPathCap), iniPath);
    return n > 0 && trimQuotesAndSpaceW(proxyLib);
}

bool hasReShadeExplicitProxy(const wchar_t* modDir) {
    wchar_t iniPath[kPathCap] = {};
    if (!joinPathW(iniPath, kPathCap, modDir, L"ReShade.ini")) return false;
    if (iniHasReShadeExplicitProxy(iniPath)) return true;

    // Respect ReShade's [INSTALL] BasePath or RESHADE_BASE_PATH_OVERRIDE if configured.
    wchar_t baseOverride[kPathCap] = {};
    DWORD n = GetPrivateProfileStringW(L"INSTALL", L"BasePath", L"", baseOverride,
                                       static_cast<DWORD>(kPathCap), iniPath);
    if (n == 0 || !trimQuotesAndSpaceW(baseOverride)) {
        if (!getEnvW(L"RESHADE_BASE_PATH_OVERRIDE", baseOverride, kPathCap) ||
            !trimQuotesAndSpaceW(baseOverride)) {
            return false;
        }
    }
    wchar_t altBase[kPathCap] = {};
    const bool isAbs = (baseOverride[0] == L'\\' || baseOverride[0] == L'/') ||
                       (baseOverride[0] != L'\0' && baseOverride[1] == L':');
    if (isAbs) {
        int written = std::swprintf(altBase, kPathCap, L"%ls", baseOverride);
        if (written <= 0 || static_cast<size_t>(written) >= kPathCap) return false;
    } else if (!joinPathW(altBase, kPathCap, modDir, baseOverride)) {
        return false;
    }
    wchar_t altIni[kPathCap] = {};
    if (!joinPathW(altIni, kPathCap, altBase, L"ReShade.ini")) return false;
    return iniHasReShadeExplicitProxy(altIni);
}

HMODULE loadSystemD3D9(char* outPathUtf8, size_t outPathCap) {
    if (outPathUtf8 && outPathCap > 0) outPathUtf8[0] = '\0';
    wchar_t sysDir[kPathCap] = {};
    wchar_t fullPath[kPathCap] = {};
    if (GetSystemDirectoryW(sysDir, static_cast<DWORD>(kPathCap)) == 0 ||
        !joinPathW(fullPath, kPathCap, sysDir, L"d3d9.dll")) {
        return nullptr;
    }
    if (outPathUtf8 && outPathCap > 0) {
        wideToUtf8Buf(fullPath, outPathUtf8, outPathCap);
    }
    HMODULE m = LoadLibraryW(fullPath);
    if (m && m == g_selfModule) {
        return nullptr;
    }
    return m;
}

bool isLoadedReShadeModule(HMODULE m) {
    if (!m) return false;
    return GetProcAddress(m, "ReShadeVersion") != nullptr ||
           GetProcAddress(m, "ReShadeRegisterAddon") != nullptr ||
           GetProcAddress(m, "ReShadeLogMessage") != nullptr;
}

void resolveRealD3D9Exports(HMODULE mod) {
    pDirect3DCreate9.store(reinterpret_cast<FnDirect3DCreate9>(reinterpret_cast<void*>(GetProcAddress(mod, "Direct3DCreate9"))), std::memory_order_release);
    pDirect3DCreate9Ex.store(reinterpret_cast<FnDirect3DCreate9Ex>(reinterpret_cast<void*>(GetProcAddress(mod, "Direct3DCreate9Ex"))), std::memory_order_release);
    pD3DPERF_BeginEvent.store(reinterpret_cast<FnD3DPERF_BeginEvent>(reinterpret_cast<void*>(GetProcAddress(mod, "D3DPERF_BeginEvent"))), std::memory_order_release);
    pD3DPERF_EndEvent.store(reinterpret_cast<FnD3DPERF_EndEvent>(reinterpret_cast<void*>(GetProcAddress(mod, "D3DPERF_EndEvent"))), std::memory_order_release);
    pD3DPERF_GetStatus.store(reinterpret_cast<FnD3DPERF_GetStatus>(reinterpret_cast<void*>(GetProcAddress(mod, "D3DPERF_GetStatus"))), std::memory_order_release);
    pD3DPERF_QueryRepeatFrame.store(reinterpret_cast<FnD3DPERF_QueryRepeatFrame>(reinterpret_cast<void*>(GetProcAddress(mod, "D3DPERF_QueryRepeatFrame"))), std::memory_order_release);
    pD3DPERF_SetMarker.store(reinterpret_cast<FnD3DPERF_SetMarker>(reinterpret_cast<void*>(GetProcAddress(mod, "D3DPERF_SetMarker"))), std::memory_order_release);
    pD3DPERF_SetOptions.store(reinterpret_cast<FnD3DPERF_SetOptions>(reinterpret_cast<void*>(GetProcAddress(mod, "D3DPERF_SetOptions"))), std::memory_order_release);
    pD3DPERF_SetRegion.store(reinterpret_cast<FnD3DPERF_SetRegion>(reinterpret_cast<void*>(GetProcAddress(mod, "D3DPERF_SetRegion"))), std::memory_order_release);
    pDebugSetMute.store(reinterpret_cast<FnDebugSetMute>(reinterpret_cast<void*>(GetProcAddress(mod, "DebugSetMute"))), std::memory_order_release);
    pEnableMaxWinShim.store(reinterpret_cast<FnEnableMaxWinShim>(reinterpret_cast<void*>(GetProcAddress(mod, "Direct3D9EnableMaximizedWindowedModeShim"))), std::memory_order_release);
}

void reportBackendInternal(const char* backend);
void reportDisplayModeInternal(const char* mode);

bool isWineHost() {
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    return ntdll && GetProcAddress(ntdll, "wine_get_version") != nullptr;
}

void ensureDxvkConfigFileEnv(const wchar_t* modDir) {
    if (!modDir || !modDir[0]) return;
    wchar_t existing[kPathCap] = {};
    if (GetEnvironmentVariableW(L"DXVK_CONFIG_FILE", existing, static_cast<DWORD>(kPathCap)) > 0) {
        return;
    }
    wchar_t confPath[kPathCap] = {};
    if (!joinPathW(confPath, kPathCap, modDir, L"dxvk.conf")) return;
    DWORD attrs = GetFileAttributesW(confPath);
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        if (SetEnvironmentVariableW(L"DXVK_CONFIG_FILE", confPath)) {
            char confUtf8[kPathCap * 2] = {};
            wideToUtf8Buf(confPath, confUtf8, sizeof(confUtf8));
            loaderLog("dxvk: set DXVK_CONFIG_FILE=\"%s\"", confUtf8);
        }
    }
}

void updateWineDxvkBackendTag() {
    if (isWineHost() && !g_realD3D9IsDxvk.load(std::memory_order_acquire) &&
        GetModuleHandleA("winevulkan.dll") != nullptr) {
        reportBackendInternal("DXVK (Wine)");
    }
}

bool shouldSuppressWindowsFsoShim() {
    if (!isTargetGameProcess() || isWineHost() || g_realD3D9IsDxvk.load(std::memory_order_acquire)) {
        return false;
    }
    wchar_t keepEnv[16] = {};
    if (getEnvW(L"PR_OPTI_KEEP_FSO", keepEnv, 16) && keepEnv[0] == L'1' && keepEnv[1] == L'\0') {
        return false;
    }
    return true;
}

// Windows 10/11 Fullscreen Optimizations (Maximized Windowed Mode shim) intercepts native
// D3D9 exclusive fullscreen swapchains into DXGI Flip-Model, breaking BF2/PR's hardware MSAA
// backbuffer resolve and StretchRect probe. Calling Direct3D9EnableMaximizedWindowedModeShim(0)
// on System32\d3d9.dll restores true D3D9 exclusive fullscreen when borderless=0, while having
// zero effect on borderless/windowed mode (Windowed=TRUE).
void disableWindowsD3D9FsoShimOnce() {
    if (!shouldSuppressWindowsFsoShim()) return;
    auto fn = pEnableMaxWinShim.load(std::memory_order_acquire);
    if (!fn) return;
    if (g_fsoDisabledLogged.exchange(true, std::memory_order_acq_rel)) return;
    const int rc = fn(0);
    loaderLog("d3d9: disabled Windows MaximizedWindowedMode shim (FSO) for native D3D9 MSAA (rc=%d)", rc);
}

bool fallbackFromDxvkToSystemD3D9(const char* reason) {
    AcquireSRWLockExclusive(&g_dxvkFallbackLock);
    if (!g_realD3D9IsDxvk.load(std::memory_order_acquire)) {
        const bool alreadyOk = g_dxvkFallbackSucceeded.load(std::memory_order_acquire);
        ReleaseSRWLockExclusive(&g_dxvkFallbackLock);
        return alreadyOk;
    }

    const char* why = (reason && reason[0]) ? reason : "Direct3DCreate9 failed";
    char sysPathUtf8[kPathCap * 2] = {};
    HMODULE sysMod = loadSystemD3D9(sysPathUtf8, sizeof(sysPathUtf8));
    if (!sysMod || GetProcAddress(sysMod, "Direct3DCreate9") == nullptr) {
        const DWORD err = GetLastError();
        loaderLog("ERROR: DXVK backend failed (%s) and fallback to system \"%s\" failed (err=%lu)",
                  why,
                  sysPathUtf8[0] ? sysPathUtf8 : "d3d9.dll",
                  static_cast<unsigned long>(err));
        if (sysMod) {
            FreeLibrary(sysMod);
        }
        g_realD3D9IsDxvk.store(false, std::memory_order_release);
        ReleaseSRWLockExclusive(&g_dxvkFallbackLock);
        return false;
    }

    resolveRealD3D9Exports(sysMod);
    g_realD3D9 = sysMod;
    g_dxvkFallbackSucceeded.store(true, std::memory_order_release);
    g_realD3D9IsDxvk.store(false, std::memory_order_release);
    reportBackendInternal("D3D9 (fallback)");
    loaderLog("WARN: DXVK backend failed (%s; unsupported GPU/Vulkan driver?); falling back to system \"%s\" (%p)",
              why, sysPathUtf8, sysMod);
    ReleaseSRWLockExclusive(&g_dxvkFallbackLock);
    return true;
}

BOOL CALLBACK initRealD3D9Callback(PINIT_ONCE, PVOID, PVOID*) {
    ensureLogInit();

    wchar_t overridePathW[kPathCap] = {};
    if (getEnvW(L"PR_OPTI_REAL_D3D9", overridePathW, kPathCap)) {
        char overrideUtf8[kPathCap * 2] = {};
        wideToUtf8Buf(overridePathW, overrideUtf8, sizeof(overrideUtf8));
        HMODULE m = LoadLibraryW(overridePathW);
        if (m && m != g_selfModule) {
            if (GetProcAddress(m, "Direct3DCreate9") != nullptr) {
                g_realD3D9 = m;
                reportBackendInternal("Custom D3D9");
                loaderLog("real d3d9: loaded PR_OPTI_REAL_D3D9=\"%s\" (%p)", overrideUtf8, m);
            } else {
                loaderLog("WARN: PR_OPTI_REAL_D3D9=\"%s\" missing Direct3DCreate9; ignoring", overrideUtf8);
                FreeLibrary(m);
                g_realD3D9 = nullptr;
            }
        } else {
            loaderLog("WARN: failed loading PR_OPTI_REAL_D3D9=\"%s\" (err=%lu)",
                      overrideUtf8, static_cast<unsigned long>(GetLastError()));
        }
    }

    // Optional managed DXVK backend (d3d9_dxvk.dll) for target game processes, unless opted out via PR_OPTI_NO_DXVK=1.
    if (!g_realD3D9 && isTargetGameProcess()) {
        wchar_t modDir[kPathCap] = {};
        wchar_t dxvkPath[kPathCap] = {};
        if (getModuleDirW(g_selfModule, modDir, kPathCap) &&
            joinPathW(dxvkPath, kPathCap, modDir, L"d3d9_dxvk.dll")) {
            DWORD attrs = GetFileAttributesW(dxvkPath);
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                wchar_t noDxvkEnv[16] = {};
                const bool noDxvk = getEnvW(L"PR_OPTI_NO_DXVK", noDxvkEnv, 16) &&
                                    noDxvkEnv[0] == L'1' && noDxvkEnv[1] == L'\0';
                wchar_t forceDxvkEnv[16] = {};
                const bool forceDxvk = getEnvW(L"PR_OPTI_FORCE_DXVK", forceDxvkEnv, 16) &&
                                       forceDxvkEnv[0] == L'1' && forceDxvkEnv[1] == L'\0';
                if (noDxvk) {
                    loaderLog("real d3d9: skipped d3d9_dxvk.dll (PR_OPTI_NO_DXVK=1)");
                } else if (isWineHost() && !forceDxvk) {
                    loaderLog("real d3d9: skipped Windows d3d9_dxvk.dll under Wine/Proton (using prefix D3D9/DXVK; set PR_OPTI_FORCE_DXVK=1 to override)");
                } else {
                    bool skippedD3D9ReShade = false;
                    wchar_t chainPath[kPathCap] = {};
                    if (joinPathW(chainPath, kPathCap, modDir, L"d3d9_chain.dll")) {
                        DWORD chainAttrs = GetFileAttributesW(chainPath);
                        if (chainAttrs != INVALID_FILE_ATTRIBUTES && (chainAttrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                            const ChainDllInfo chainInfo = inspectChainDllExports(chainPath);
                            if ((chainInfo.isReShade || chainInfo.isMultiApiHookDll) &&
                                !hasReShadeExplicitProxy(modDir)) {
                                skippedD3D9ReShade = true;
                            }
                        }
                    }

                    ensureDxvkConfigFileEnv(modDir);
                    HMODULE m = LoadLibraryW(dxvkPath);
                    if (m && m != g_selfModule) {
                        if (GetProcAddress(m, "Direct3DCreate9") != nullptr) {
                            g_realD3D9 = m;
                            g_realD3D9IsDxvk.store(true, std::memory_order_release);
                            reportBackendInternal("DXVK");
                            if (skippedD3D9ReShade) {
                                loaderLog("real d3d9: loaded d3d9_dxvk.dll (%p); skipped D3D9 ReShade in d3d9_chain.dll (install ReShade for Vulkan to use ReShade with DXVK)", m);
                            } else {
                                loaderLog("real d3d9: loaded managed DXVK d3d9_dxvk.dll (%p)", m);
                            }
                        } else {
                            loaderLog("WARN: d3d9_dxvk.dll missing Direct3DCreate9 export; falling back");
                            FreeLibrary(m);
                        }
                    } else {
                        loaderLog("WARN: failed loading d3d9_dxvk.dll (err=%lu); falling back",
                                  static_cast<unsigned long>(GetLastError()));
                    }
                }
            }
        }
    }

    // Optional sibling chain target (e.g. DXVK/ReShade renamed to d3d9_chain.dll by PR Opti Manager).
    if (!g_realD3D9) {
        wchar_t modDir[kPathCap] = {};
        wchar_t chainPath[kPathCap] = {};
        if (getModuleDirW(g_selfModule, modDir, kPathCap) &&
            joinPathW(chainPath, kPathCap, modDir, L"d3d9_chain.dll")) {
            DWORD attrs = GetFileAttributesW(chainPath);
            if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
                const ChainDllInfo chainInfo = inspectChainDllExports(chainPath);
                const bool needsSystemPreload =
                    (chainInfo.isReShade || chainInfo.isMultiApiHookDll) &&
                    !hasReShadeExplicitProxy(modDir);

                if (needsSystemPreload) {
                    // ReShade only activates export-proxy mode (auto-loading System32\d3d9.dll)
                    // when its own DLL filename is literally "d3d9.dll". When renamed to
                    // "d3d9_chain.dll", ReShade switches to function-hook mode and expects
                    // System32\d3d9.dll to be loaded into the process. Calling ReShade's
                    // Direct3DCreate9 export without System32\d3d9.dll loaded leaves ReShade's
                    // trampoline NULL and crashes on launch. Preloading System32\d3d9.dll first
                    // lets ReShade install its inline hooks synchronously inside DllMain, and
                    // forwarding through System32\d3d9.dll enters ReShade cleanly while keeping
                    // unhooked exports (D3DPERF_*, Direct3D9EnableMaximizedWindowedModeShim) intact.
                    if (isWineHost()) {
                        ensureDxvkConfigFileEnv(modDir);
                    }
                    char sysPathUtf8[kPathCap * 2] = {};
                    HMODULE sysD3D9 = loadSystemD3D9(sysPathUtf8, sizeof(sysPathUtf8));
                    if (sysD3D9) {
                        void* fnCreate9 = reinterpret_cast<void*>(GetProcAddress(sysD3D9, "Direct3DCreate9"));
                        uint8_t prologueBefore[8] = {};
                        if (fnCreate9) {
                            std::memcpy(prologueBefore, fnCreate9, sizeof(prologueBefore));
                        }

                        HMODULE rs = LoadLibraryW(chainPath);
                        if (rs && rs != g_selfModule) {
                            g_chainAddonDll = rs;
                            bool hooked = false;
                            if (fnCreate9) {
                                uint8_t prologueAfter[8] = {};
                                std::memcpy(prologueAfter, fnCreate9, sizeof(prologueAfter));
                                hooked = (std::memcmp(prologueBefore, prologueAfter, sizeof(prologueBefore)) != 0);
                            }
                            g_realD3D9 = sysD3D9;
                            reportBackendInternal("D3D9 + ReShade");
                            loaderLog("real d3d9: ReShade/hook chain mode — preloaded system \"%s\" (%p) then d3d9_chain.dll (%p, reshade_sym=%d, d3d9_hooked=%d)",
                                      sysPathUtf8, sysD3D9, rs,
                                      (chainInfo.isReShade || isLoadedReShadeModule(rs)) ? 1 : 0,
                                      hooked ? 1 : 0);
                        } else {
                            loaderLog("WARN: failed loading ReShade d3d9_chain.dll (err=%lu); continuing with system \"%s\" (%p)",
                                      static_cast<unsigned long>(GetLastError()), sysPathUtf8, sysD3D9);
                            g_realD3D9 = sysD3D9;
                        }
                    } else {
                        loaderLog("WARN: failed preloading system d3d9.dll before ReShade d3d9_chain.dll (err=%lu)",
                                  static_cast<unsigned long>(GetLastError()));
                    }
                } else {
                    if (chainInfo.isDxvk || isWineHost()) {
                        ensureDxvkConfigFileEnv(modDir);
                    }
                    HMODULE m = LoadLibraryW(chainPath);
                    if (m && m != g_selfModule) {
                        if (isLoadedReShadeModule(m) && !hasReShadeExplicitProxy(modDir)) {
                            // Safety net for packed/obfuscated ReShade binaries whose on-disk export
                            // table wasn't readable before LoadLibraryW: load System32\d3d9.dll now
                            // so ReShade's delayed DLL notification/LoadLibrary hook attaches to it.
                            g_chainAddonDll = m;
                            char sysPathUtf8[kPathCap * 2] = {};
                            HMODULE sysD3D9 = loadSystemD3D9(sysPathUtf8, sizeof(sysPathUtf8));
                            if (sysD3D9) {
                                g_realD3D9 = sysD3D9;
                                reportBackendInternal("D3D9 + ReShade");
                                loaderLog("real d3d9: late-detected ReShade in d3d9_chain.dll (%p); loaded system \"%s\" (%p)",
                                          m, sysPathUtf8, sysD3D9);
                            } else {
                                loaderLog("WARN: late-detected ReShade in d3d9_chain.dll (%p) but failed loading system d3d9.dll (err=%lu)",
                                          m, static_cast<unsigned long>(GetLastError()));
                            }
                        } else if (GetProcAddress(m, "Direct3DCreate9") != nullptr) {
                            g_realD3D9 = m;
                            if (chainInfo.isDxvk) {
                                g_realD3D9IsDxvk.store(true, std::memory_order_release);
                                reportBackendInternal("DXVK (chained)");
                                loaderLog("real d3d9: chained DXVK d3d9_chain.dll (%p)", m);
                            } else {
                                reportBackendInternal("Chained D3D9");
                                loaderLog("real d3d9: chained sibling d3d9_chain.dll (%p)", m);
                            }
                        } else {
                            loaderLog("WARN: d3d9_chain.dll missing Direct3DCreate9 export; falling back to system d3d9.dll");
                            FreeLibrary(m);
                        }
                    } else {
                        loaderLog("WARN: failed loading d3d9_chain.dll (err=%lu); falling back to system d3d9.dll",
                                  static_cast<unsigned long>(GetLastError()));
                    }
                }
            }
        }
    }

    if (!g_realD3D9) {
        if (isWineHost()) {
            wchar_t modDir[kPathCap] = {};
            if (getModuleDirW(g_selfModule, modDir, kPathCap)) {
                ensureDxvkConfigFileEnv(modDir);
            }
        }
        char fullUtf8[kPathCap * 2] = {};
        HMODULE m = loadSystemD3D9(fullUtf8, sizeof(fullUtf8));
        if (m) {
            g_realD3D9 = m;
            if (isWineHost()) {
                reportBackendInternal(GetModuleHandleA("winevulkan.dll") ? "DXVK (Wine)" : "Wine D3D9");
            } else {
                reportBackendInternal("D3D9");
            }
            loaderLog("real d3d9: loaded system \"%s\" (%p)", fullUtf8, m);
        } else {
            loaderLog("ERROR: failed loading system \"%s\" (err=%lu)",
                      fullUtf8[0] ? fullUtf8 : "d3d9.dll", static_cast<unsigned long>(GetLastError()));
        }
    }

    if (!g_realD3D9) return FALSE;

    resolveRealD3D9Exports(g_realD3D9);
    return pDirect3DCreate9.load(std::memory_order_acquire) != nullptr ? TRUE : FALSE;
}

bool ensureRealD3D9() {
    InitOnceExecuteOnce(&g_realInitOnce, initRealD3D9Callback, nullptr, nullptr);
    return pDirect3DCreate9.load(std::memory_order_acquire) != nullptr;
}

void copyStrTrunc(char* dst, size_t dstCap, const char* src) {
    if (!dst || dstCap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (i + 1 < dstCap && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

const char* resolveInitialChannel() {
    wchar_t envChannel[32] = {};
    if (getEnvW(L"PR_OPTI_CHANNEL", envChannel, 32)) {
        if (equalsIgnoreCaseW(envChannel, L"beta")) return "beta";
        if (equalsIgnoreCaseW(envChannel, L"stable")) return "stable";
    }
    return (std::strchr(PR_OPTI_VERSION_STR, '-') != nullptr) ? "beta" : "stable";
}

BOOL CALLBACK initStatusCallback(PINIT_ONCE, PVOID, PVOID*) {
    std::memset(&g_status, 0, sizeof(g_status));
    g_status.structSize = static_cast<uint32_t>(sizeof(g_status));
    g_status.abiVersion = prloader::kLoaderStatusAbiVersion;
    copyStrTrunc(g_status.loaderVersion, sizeof(g_status.loaderVersion), PR_OPTI_VERSION_STR);
    copyStrTrunc(g_status.releaseChannel, sizeof(g_status.releaseChannel), resolveInitialChannel());
    g_status.overlayMode = prloader::kOverlayMenu;
    g_status.checkUpdates = 1;

    // Optional env-var overrides (useful for headless/CI/testing)
    wchar_t ovEnv[32] = {};
    if (getEnvW(L"PR_OPTI_STATUS_OVERLAY", ovEnv, 32)) {
        if (equalsIgnoreCaseW(ovEnv, L"0") || equalsIgnoreCaseW(ovEnv, L"off") ||
            equalsIgnoreCaseW(ovEnv, L"false") || equalsIgnoreCaseW(ovEnv, L"none")) {
            g_status.overlayOffRequested = 1;
            g_status.overlayMode = prloader::kOverlayOff;
        } else if (equalsIgnoreCaseW(ovEnv, L"2") || equalsIgnoreCaseW(ovEnv, L"always")) {
            g_status.overlayAlwaysRequested = 1;
            g_status.overlayMode = prloader::kOverlayAlways;
        }
    }
    wchar_t updEnv[16] = {};
    if (getEnvW(L"PR_OPTI_CHECK_UPDATES", updEnv, 16) &&
        (equalsIgnoreCaseW(updEnv, L"0") || equalsIgnoreCaseW(updEnv, L"false") || equalsIgnoreCaseW(updEnv, L"off"))) {
        g_status.checkUpdates = 0;
    }
    return TRUE;
}

void ensureStatusInit() {
    InitOnceExecuteOnce(&g_statusInitOnce, initStatusCallback, nullptr, nullptr);
}

void reportModuleStatusInternal(int32_t moduleId, int32_t state, const char* version, const char* detail) {
    ensureStatusInit();
    AcquireSRWLockExclusive(&g_statusLock);
    prloader::ModuleStatus* slot = (moduleId == prloader::kModOpti) ? &g_status.opti
                                 : (moduleId == prloader::kModQol)  ? &g_status.qol
                                 : nullptr;
    if (slot) {
        if (version) {
            copyStrTrunc(slot->version, sizeof(slot->version), version);
        }
        if (detail) {
            copyStrTrunc(slot->detail, sizeof(slot->detail), detail);
        }
        InterlockedExchange(&slot->state, static_cast<LONG>(state));
        InterlockedIncrement(&g_status.statusSeq);
    }
    ReleaseSRWLockExclusive(&g_statusLock);
}

void reportOverlayPrefsInternal(int32_t overlayMode, int32_t checkUpdates) {
    ensureStatusInit();
    AcquireSRWLockExclusive(&g_statusLock);
    if (overlayMode == prloader::kOverlayOff) {
        g_status.overlayOffRequested = 1;
    } else if (overlayMode == prloader::kOverlayAlways) {
        g_status.overlayAlwaysRequested = 1;
    }
    const LONG mergedMode = g_status.overlayOffRequested ? prloader::kOverlayOff
                          : (g_status.overlayAlwaysRequested ? prloader::kOverlayAlways
                                                             : prloader::kOverlayMenu);
    InterlockedExchange(&g_status.overlayMode, mergedMode);
    if (checkUpdates == 0) {
        InterlockedExchange(&g_status.checkUpdates, 0);
    }
    InterlockedIncrement(&g_status.statusSeq);
    ReleaseSRWLockExclusive(&g_statusLock);
}

void reportBackendInternal(const char* backend) {
    if (!backend || !backend[0]) return;
    ensureStatusInit();
    AcquireSRWLockExclusive(&g_statusLock);
    if (std::strcmp(g_status.d3dBackend, backend) != 0) {
        copyStrTrunc(g_status.d3dBackend, sizeof(g_status.d3dBackend), backend);
        InterlockedIncrement(&g_status.statusSeq);
    }
    ReleaseSRWLockExclusive(&g_statusLock);
}

void reportChannelInternal(const char* channel) {
    if (!channel || !channel[0]) return;
    ensureStatusInit();
    AcquireSRWLockExclusive(&g_statusLock);
    if (std::strcmp(g_status.releaseChannel, channel) != 0) {
        copyStrTrunc(g_status.releaseChannel, sizeof(g_status.releaseChannel), channel);
        InterlockedIncrement(&g_status.statusSeq);
    }
    ReleaseSRWLockExclusive(&g_statusLock);
}

void reportDisplayModeInternal(const char* mode) {
    if (!mode || !mode[0]) return;
    ensureStatusInit();
    AcquireSRWLockExclusive(&g_statusLock);
    if (std::strcmp(g_status.displayMode, mode) != 0) {
        copyStrTrunc(g_status.displayMode, sizeof(g_status.displayMode), mode);
        InterlockedIncrement(&g_status.statusSeq);
    }
    ReleaseSRWLockExclusive(&g_statusLock);
}

// ---------------------------------------------------------------------------
// Cached 24h async WinHTTP update check (dynamically loads winhttp.dll only
// on the background thread so d3d9.dll stays minimal with zero startup cost)
// ---------------------------------------------------------------------------
int64_t currentUnixSeconds() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    const uint64_t ticks = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) |
                           static_cast<uint64_t>(ft.dwLowDateTime);
    constexpr uint64_t kEpochDiff = 116444736000000000ULL;
    if (ticks < kEpochDiff) return 0;
    return static_cast<int64_t>((ticks - kEpochDiff) / 10000000ULL);
}

// Semantic version comparator matching manager/src/manifest.rs::compare_versions
// Returns <0 if a<b, 0 if a==b, >0 if a>b.
int compareVersionStrings(const char* a, const char* b) {
    if (!a) a = "";
    if (!b) b = "";
    while (*a == ' ' || *a == '\t') ++a;
    while (*b == ' ' || *b == '\t') ++b;
    if (*a == 'v' || *a == 'V') ++a;
    if (*b == 'v' || *b == 'V') ++b;

    struct ParsedVer {
        uint64_t nums[8];
        int count;
        char pre[64];
    };
    auto parse = [](const char* s) -> ParsedVer {
        ParsedVer p{};
        size_t preLen = 0;
        const char* dash = std::strchr(s, '-');
        const char* cur = s;
        const char* coreEnd = dash ? dash : (s + std::strlen(s));
        while (cur < coreEnd && p.count < 8) {
            const char* dot = cur;
            while (dot < coreEnd && *dot != '.') ++dot;
            uint64_t val = 0;
            const char* q = cur;
            while (q < dot && *q >= '0' && *q <= '9') {
                val = val * 10u + static_cast<uint64_t>(*q - '0');
                ++q;
            }
            p.nums[p.count++] = val;
            while (q < dot && preLen + 1 < sizeof(p.pre)) {
                p.pre[preLen++] = *q++;
            }
            cur = (dot < coreEnd) ? (dot + 1) : coreEnd;
        }
        if (dash && dash[1] != '\0') {
            if (preLen > 0 && preLen + 1 < sizeof(p.pre)) {
                p.pre[preLen++] = '-';
            }
            const char* q = dash + 1;
            while (*q && *q != ' ' && *q != '\t' && *q != '\r' && *q != '\n' &&
                   preLen + 1 < sizeof(p.pre)) {
                p.pre[preLen++] = *q++;
            }
        }
        p.pre[preLen] = '\0';
        return p;
    };

    const ParsedVer pa = parse(a);
    const ParsedVer pb = parse(b);
    const int n = (pa.count > pb.count) ? pa.count : pb.count;
    for (int i = 0; i < n; ++i) {
        const uint64_t av = (i < pa.count) ? pa.nums[i] : 0u;
        const uint64_t bv = (i < pb.count) ? pb.nums[i] : 0u;
        if (av < bv) return -1;
        if (av > bv) return 1;
    }
    const bool aStable = (pa.pre[0] == '\0');
    const bool bStable = (pb.pre[0] == '\0');
    if (aStable != bStable) return aStable ? 1 : -1;
    const int c = std::strcmp(pa.pre, pb.pre);
    return (c < 0) ? -1 : (c > 0 ? 1 : 0);
}

// Extract a top-level (brace depth == 1) string or integer field from a JSON object.
bool jsonExtractTopString(const char* json, size_t len, const char* key, char* out, size_t outCap) {
    if (!json || !key || !out || outCap == 0) return false;
    out[0] = '\0';
    const size_t keyLen = std::strlen(key);
    int depth = 0;
    size_t i = 0;
    while (i < len) {
        const char c = json[i];
        if (c == '{') {
            ++depth;
            ++i;
            continue;
        }
        if (c == '}') {
            if (depth > 0) --depth;
            ++i;
            continue;
        }
        if (c == '"') {
            const size_t start = i + 1;
            ++i;
            while (i < len) {
                if (json[i] == '\\' && i + 1 < len) {
                    i += 2;
                    continue;
                }
                if (json[i] == '"') break;
                ++i;
            }
            const size_t end = i;
            if (i < len) ++i; // consume closing quote
            if (depth == 1 && (end - start) == keyLen && std::memcmp(json + start, key, keyLen) == 0) {
                size_t j = i;
                while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) ++j;
                if (j < len && json[j] == ':') {
                    ++j;
                    while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) ++j;
                    if (j < len && json[j] == '"') {
                        ++j;
                        size_t o = 0;
                        while (j < len && json[j] != '"') {
                            if (json[j] == '\\' && j + 1 < len) ++j;
                            if (o + 1 < outCap) out[o++] = json[j];
                            ++j;
                        }
                        out[o] = '\0';
                        return true;
                    }
                }
            }
            continue;
        }
        ++i;
    }
    return false;
}

bool jsonExtractTopInt64(const char* json, size_t len, const char* key, int64_t& outVal) {
    if (!json || !key) return false;
    const size_t keyLen = std::strlen(key);
    int depth = 0;
    size_t i = 0;
    while (i < len) {
        const char c = json[i];
        if (c == '{') { ++depth; ++i; continue; }
        if (c == '}') { if (depth > 0) --depth; ++i; continue; }
        if (c == '"') {
            const size_t start = i + 1;
            ++i;
            while (i < len) {
                if (json[i] == '\\' && i + 1 < len) { i += 2; continue; }
                if (json[i] == '"') break;
                ++i;
            }
            const size_t end = i;
            if (i < len) ++i;
            if (depth == 1 && (end - start) == keyLen && std::memcmp(json + start, key, keyLen) == 0) {
                size_t j = i;
                while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) ++j;
                if (j < len && json[j] == ':') {
                    ++j;
                    while (j < len && (json[j] == ' ' || json[j] == '\t' || json[j] == '\r' || json[j] == '\n')) ++j;
                    if (j < len && (json[j] == '-' || (json[j] >= '0' && json[j] <= '9'))) {
                        char numBuf[32] = {};
                        size_t k = 0;
                        while (j < len && k + 1 < sizeof(numBuf) &&
                               (json[j] == '-' || (json[j] >= '0' && json[j] <= '9'))) {
                            numBuf[k++] = json[j++];
                        }
                        numBuf[k] = '\0';
                        char* endPtr = nullptr;
                        long long v = std::strtoll(numBuf, &endPtr, 10);
                        if (endPtr && endPtr != numBuf) {
                            outVal = static_cast<int64_t>(v);
                            return true;
                        }
                    }
                }
            }
            continue;
        }
        ++i;
    }
    return false;
}

struct UpdateCacheData {
    bool valid = false;
    int64_t checkedAt = 0;
    char channel[16] = {};
    char version[32] = {};
    char qolVersion[32] = {};
};

UpdateCacheData readUpdateCacheFile(const wchar_t* path) {
    UpdateCacheData out{};
    if (!path || !path[0]) return out;
    std::FILE* fp = _wfopen(path, L"rb");
    if (!fp) return out;
    char buf[4096] = {};
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, fp);
    std::fclose(fp);
    if (n == 0) return out;
    buf[n] = '\0';

    int64_t ts = 0;
    if (!jsonExtractTopInt64(buf, n, "checked_at", ts) || ts <= 0) return out;
    char ch[16] = {};
    char ver[32] = {};
    char qolVer[32] = {};
    jsonExtractTopString(buf, n, "channel", ch, sizeof(ch));
    jsonExtractTopString(buf, n, "version", ver, sizeof(ver));
    jsonExtractTopString(buf, n, "qol_version", qolVer, sizeof(qolVer));
    if (ver[0] == '\0' && qolVer[0] == '\0') return out;

    out.valid = true;
    out.checkedAt = ts;
    copyStrTrunc(out.channel, sizeof(out.channel), ch);
    copyStrTrunc(out.version, sizeof(out.version), ver);
    copyStrTrunc(out.qolVersion, sizeof(out.qolVersion), qolVer);
    return out;
}

bool writeUpdateCacheFile(const wchar_t* path, int64_t checkedAt, const char* channel,
                          const char* ver, const char* qolVer) {
    if (!path || !path[0]) return false;
    std::FILE* fp = _wfopen(path, L"wb");
    if (!fp) return false;
    const char* ch = (channel && channel[0]) ? channel : "stable";
    std::fprintf(fp,
                 "{\n  \"checked_at\": %lld,\n  \"channel\": \"%s\",\n  \"version\": \"%s\",\n  \"qol_version\": \"%s\"\n}\n",
                 static_cast<long long>(checkedAt),
                 ch,
                 ver ? ver : "",
                 qolVer ? qolVer : "");
    std::fclose(fp);
    return true;
}

// Minimal WinHTTP definitions for dynamic loading without linking winhttp.lib
using HINTERNET_DYN = void*;
constexpr DWORD kWinHttpAccessAutoProxy    = 4;
constexpr DWORD kWinHttpAccessDefaultProxy = 0;
constexpr DWORD kWinHttpFlagSecure         = 0x00800000u;
constexpr DWORD kWinHttpQueryStatusCode    = 19u;
constexpr DWORD kWinHttpQueryFlagNumber    = 0x20000000u;

struct WinHttpUrlComponents {
    DWORD   dwStructSize;
    LPWSTR  lpszScheme;
    DWORD   dwSchemeLength;
    int     nScheme;
    LPWSTR  lpszHostName;
    DWORD   dwHostNameLength;
    WORD    nPort;
    LPWSTR  lpszUserName;
    DWORD   dwUserNameLength;
    LPWSTR  lpszPassword;
    DWORD   dwPasswordLength;
    LPWSTR  lpszUrlPath;
    DWORD   dwUrlPathLength;
    LPWSTR  lpszExtraInfo;
    DWORD   dwExtraInfoLength;
};

using FnWinHttpOpen = HINTERNET_DYN (WINAPI*)(LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD);
using FnWinHttpSetTimeouts = BOOL (WINAPI*)(HINTERNET_DYN, int, int, int, int);
using FnWinHttpCrackUrl = BOOL (WINAPI*)(LPCWSTR, DWORD, DWORD, WinHttpUrlComponents*);
using FnWinHttpConnect = HINTERNET_DYN (WINAPI*)(HINTERNET_DYN, LPCWSTR, WORD, DWORD);
using FnWinHttpOpenRequest = HINTERNET_DYN (WINAPI*)(HINTERNET_DYN, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR*, DWORD);
using FnWinHttpSendRequest = BOOL (WINAPI*)(HINTERNET_DYN, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR);
using FnWinHttpReceiveResponse = BOOL (WINAPI*)(HINTERNET_DYN, LPVOID);
using FnWinHttpQueryHeaders = BOOL (WINAPI*)(HINTERNET_DYN, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD);
using FnWinHttpReadData = BOOL (WINAPI*)(HINTERNET_DYN, LPVOID, DWORD, LPDWORD);
using FnWinHttpCloseHandle = BOOL (WINAPI*)(HINTERNET_DYN);

bool fetchManifestHttps(const wchar_t* urlW, char* outBuf, size_t outCap, size_t& outLen) {
    outLen = 0;
    if (!urlW || !urlW[0] || !outBuf || outCap < 16) return false;

    HMODULE hWinHttp = LoadLibraryW(L"winhttp.dll");
    if (!hWinHttp) return false;

    auto pOpen = reinterpret_cast<FnWinHttpOpen>(reinterpret_cast<void*>(GetProcAddress(hWinHttp, "WinHttpOpen")));
    auto pSetTimeouts = reinterpret_cast<FnWinHttpSetTimeouts>(reinterpret_cast<void*>(GetProcAddress(hWinHttp, "WinHttpSetTimeouts")));
    auto pCrackUrl = reinterpret_cast<FnWinHttpCrackUrl>(reinterpret_cast<void*>(GetProcAddress(hWinHttp, "WinHttpCrackUrl")));
    auto pConnect = reinterpret_cast<FnWinHttpConnect>(reinterpret_cast<void*>(GetProcAddress(hWinHttp, "WinHttpConnect")));
    auto pOpenReq = reinterpret_cast<FnWinHttpOpenRequest>(reinterpret_cast<void*>(GetProcAddress(hWinHttp, "WinHttpOpenRequest")));
    auto pSendReq = reinterpret_cast<FnWinHttpSendRequest>(reinterpret_cast<void*>(GetProcAddress(hWinHttp, "WinHttpSendRequest")));
    auto pRecvResp = reinterpret_cast<FnWinHttpReceiveResponse>(reinterpret_cast<void*>(GetProcAddress(hWinHttp, "WinHttpReceiveResponse")));
    auto pQueryHdrs = reinterpret_cast<FnWinHttpQueryHeaders>(reinterpret_cast<void*>(GetProcAddress(hWinHttp, "WinHttpQueryHeaders")));
    auto pReadData = reinterpret_cast<FnWinHttpReadData>(reinterpret_cast<void*>(GetProcAddress(hWinHttp, "WinHttpReadData")));
    auto pClose = reinterpret_cast<FnWinHttpCloseHandle>(reinterpret_cast<void*>(GetProcAddress(hWinHttp, "WinHttpCloseHandle")));

    if (!pOpen || !pCrackUrl || !pConnect || !pOpenReq || !pSendReq ||
        !pRecvResp || !pQueryHdrs || !pReadData || !pClose) {
        FreeLibrary(hWinHttp);
        return false;
    }

    wchar_t scheme[16] = {};
    wchar_t host[256] = {};
    wchar_t path[512] = {};
    wchar_t extra[256] = {};
    WinHttpUrlComponents uc{};
    uc.dwStructSize = sizeof(uc);
    uc.lpszScheme = scheme;
    uc.dwSchemeLength = 16;
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 512;
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = 256;

    if (!pCrackUrl(urlW, 0, 0, &uc) || !equalsIgnoreCaseW(scheme, L"https") || host[0] == L'\0') {
        FreeLibrary(hWinHttp);
        return false;
    }

    wchar_t fullPath[768] = {};
    if (extra[0] != L'\0') {
        std::swprintf(fullPath, 768, L"%ls%ls", path[0] ? path : L"/", extra);
    } else {
        std::swprintf(fullPath, 768, L"%ls", path[0] ? path : L"/");
    }

    wchar_t ua[96] = {};
    std::swprintf(ua, 96, L"PR-Opti-Loader/%hs", PR_OPTI_VERSION_STR);
    HINTERNET_DYN hSession = pOpen(ua, kWinHttpAccessAutoProxy, nullptr, nullptr, 0);
    if (!hSession) {
        hSession = pOpen(ua, kWinHttpAccessDefaultProxy, nullptr, nullptr, 0);
    }
    if (!hSession) {
        FreeLibrary(hWinHttp);
        return false;
    }
    if (pSetTimeouts) {
        pSetTimeouts(hSession, 3000, 3000, 3000, 3000);
    }

    bool ok = false;
    HINTERNET_DYN hConnect = pConnect(hSession, host, uc.nPort ? uc.nPort : 443, 0);
    HINTERNET_DYN hReq = hConnect
        ? pOpenReq(hConnect, L"GET", fullPath, nullptr, nullptr, nullptr, kWinHttpFlagSecure)
        : nullptr;
    if (hReq && pSendReq(hReq, nullptr, 0, nullptr, 0, 0, 0) && pRecvResp(hReq, nullptr)) {
        DWORD statusCode = 0;
        DWORD statusSize = sizeof(statusCode);
        if (pQueryHdrs(hReq, kWinHttpQueryStatusCode | kWinHttpQueryFlagNumber,
                       nullptr, &statusCode, &statusSize, nullptr) && statusCode == 200u) {
            while (outLen + 1 < outCap) {
                DWORD avail = static_cast<DWORD>(outCap - 1 - outLen);
                if (avail > 8192u) avail = 8192u;
                DWORD got = 0;
                if (!pReadData(hReq, outBuf + outLen, avail, &got)) {
                    outLen = 0;
                    break;
                }
                if (got == 0) {
                    ok = (outLen > 0);
                    break;
                }
                outLen += got;
            }
            outBuf[outLen] = '\0';
        }
    }

    if (hReq) pClose(hReq);
    if (hConnect) pClose(hConnect);
    pClose(hSession);
    FreeLibrary(hWinHttp);
    return ok;
}

bool isValidRepoSlugW(const wchar_t* s) {
    if (!s || !s[0]) return false;
    int slashes = 0;
    size_t len = 0;
    for (const wchar_t* p = s; *p; ++p) {
        ++len;
        if (len > 120) return false;
        const wchar_t c = *p;
        if (c == L'/') {
            ++slashes;
        } else if (!((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                     (c >= L'0' && c <= L'9') || c == L'-' || c == L'_' || c == L'.')) {
            return false;
        }
    }
    return slashes == 1 && s[0] != L'/' && s[len - 1] != L'/';
}

DWORD WINAPI updateCheckThreadProc(LPVOID) {
    InterlockedExchange(&g_status.updateState, prloader::kUpdateChecking);

    const int64_t nowSec = currentUnixSeconds();
    int64_t ttlSecs = 86400; // 24 hours
    wchar_t ttlEnv[32] = {};
    if (getEnvW(L"PR_OPTI_UPDATE_TTL_SECS", ttlEnv, 32)) {
        long v = std::wcstol(ttlEnv, nullptr, 10);
        if (v >= 0 && v <= 86400 * 30) ttlSecs = v;
    }

    wchar_t modDir[kPathCap] = {};
    wchar_t gameCachePath[kPathCap] = {};
    wchar_t ladCacheDir[kPathCap] = {};
    wchar_t ladCachePath[kPathCap] = {};
    const bool haveModDir = getModuleDirW(g_selfModule, modDir, kPathCap);
    if (haveModDir) {
        joinPathW(gameCachePath, kPathCap, modDir, L".pr_opti_update_cache.json");
    }
    wchar_t lad[kPathCap] = {};
    if (getEnvW(L"LOCALAPPDATA", lad, kPathCap) &&
        joinPathW(ladCacheDir, kPathCap, lad, L"PROpti")) {
        joinPathW(ladCachePath, kPathCap, ladCacheDir, L"update_cache.json");
    }

    UpdateCacheData c1 = readUpdateCacheFile(gameCachePath);
    UpdateCacheData c2 = readUpdateCacheFile(ladCachePath);
    UpdateCacheData best{};
    if (c1.valid && (!c2.valid || c1.checkedAt >= c2.checkedAt)) {
        best = c1;
    } else if (c2.valid) {
        best = c2;
    }

    char remoteOptiVer[32] = {};
    char remoteQolVer[32] = {};
    bool fromCache = false;
    bool haveRemote = false;

    // Resolve active channel: PR_OPTI_CHANNEL env -> cached channel from Manager -> prerelease heuristic.
    bool useBetaChannel = (std::strchr(PR_OPTI_VERSION_STR, '-') != nullptr);
    if (best.valid && best.channel[0] != '\0') {
        useBetaChannel = (_stricmp(best.channel, "beta") == 0);
    }
    wchar_t envChannel[32] = {};
    bool envChannelOverride = false;
    if (getEnvW(L"PR_OPTI_CHANNEL", envChannel, 32)) {
        if (equalsIgnoreCaseW(envChannel, L"beta")) {
            useBetaChannel = true;
            envChannelOverride = true;
        } else if (equalsIgnoreCaseW(envChannel, L"stable")) {
            useBetaChannel = false;
            envChannelOverride = true;
        }
    }
    const char* activeChannel = useBetaChannel ? "beta" : "stable";
    reportChannelInternal(activeChannel);
    const bool cacheChannelMatches = !envChannelOverride ||
                                     (best.channel[0] != '\0' && _stricmp(best.channel, activeChannel) == 0);

    if (best.valid && cacheChannelMatches && nowSec > 0 &&
        best.checkedAt <= nowSec + 3600 &&
        (nowSec - best.checkedAt) < ttlSecs) {
        copyStrTrunc(remoteOptiVer, sizeof(remoteOptiVer), best.version);
        copyStrTrunc(remoteQolVer, sizeof(remoteQolVer), best.qolVersion);
        fromCache = true;
        haveRemote = true;
    } else {
        wchar_t urlW[512] = {};
        wchar_t fallbackUrlW[512] = {};
        wchar_t envUrl[512] = {};
        wchar_t envRepo[160] = {};
        if (getEnvW(L"PR_OPTI_MANIFEST_URL", envUrl, 512)) {
            std::swprintf(urlW, 512, L"%ls", envUrl);
        } else {
            const wchar_t* repoW = L"eonflux7/prbf2-opti";
            if (getEnvW(L"PR_OPTI_REPO", envRepo, 160) && isValidRepoSlugW(envRepo)) {
                repoW = envRepo;
            }
            if (useBetaChannel) {
                std::swprintf(urlW, 512, L"https://github.com/%ls/releases/download/beta-channel/manifest.json", repoW);
                std::swprintf(fallbackUrlW, 512, L"https://github.com/%ls/releases/latest/download/manifest.json", repoW);
            } else {
                std::swprintf(urlW, 512, L"https://github.com/%ls/releases/latest/download/manifest.json", repoW);
            }
        }

        // Stack-safe heap allocation via HeapAlloc (d3d9.dll avoids libstdc++)
        constexpr size_t kBufCap = 262144u;
        char* body = static_cast<char*>(HeapAlloc(GetProcessHeap(), 0, kBufCap));
        if (body) {
            size_t bodyLen = 0;
            bool fetched = fetchManifestHttps(urlW, body, kBufCap, bodyLen) && bodyLen > 0;
            if (!fetched && fallbackUrlW[0] != L'\0') {
                bodyLen = 0;
                fetched = fetchManifestHttps(fallbackUrlW, body, kBufCap, bodyLen) && bodyLen > 0;
            }
            if (fetched) {
                jsonExtractTopString(body, bodyLen, "version", remoteOptiVer, sizeof(remoteOptiVer));
                jsonExtractTopString(body, bodyLen, "qol_version", remoteQolVer, sizeof(remoteQolVer));
                if (remoteOptiVer[0] != '\0' || remoteQolVer[0] != '\0') {
                    haveRemote = true;
                    if (nowSec > 0) {
                        bool saved = false;
                        if (gameCachePath[0] != L'\0') {
                            saved = writeUpdateCacheFile(gameCachePath, nowSec, activeChannel, remoteOptiVer, remoteQolVer);
                        }
                        if (!saved && ladCacheDir[0] != L'\0' && ladCachePath[0] != L'\0' &&
                            ensureDirRecursiveW(ladCacheDir)) {
                            writeUpdateCacheFile(ladCachePath, nowSec, activeChannel, remoteOptiVer, remoteQolVer);
                        }
                    }
                }
            }
            HeapFree(GetProcessHeap(), 0, body);
        }
    }

    if (!haveRemote) {
        InterlockedExchange(&g_status.updateState, prloader::kUpdateFailed);
        loaderLog("update check: failed/offline (skipped cleanly)");
        return 0;
    }

    // Snapshot installed versions under lock
    LONG optiState = prloader::kModNotPresent;
    LONG qolState = prloader::kModNotPresent;
    char instOptiVer[32] = {};
    char instQolVer[32] = {};
    AcquireSRWLockShared(&g_statusLock);
    optiState = g_status.opti.state;
    qolState = g_status.qol.state;
    copyStrTrunc(instOptiVer, sizeof(instOptiVer),
                 g_status.opti.version[0] ? g_status.opti.version : g_status.loaderVersion);
    copyStrTrunc(instQolVer, sizeof(instQolVer), g_status.qol.version);
    ReleaseSRWLockShared(&g_statusLock);

    const bool optiPresent = (optiState != prloader::kModNotPresent);
    const bool qolPresent = (qolState != prloader::kModNotPresent);

    const bool optiOutdated = optiPresent && remoteOptiVer[0] != '\0' && instOptiVer[0] != '\0' &&
                              compareVersionStrings(remoteOptiVer, instOptiVer) > 0;
    const bool qolOutdated = qolPresent && remoteQolVer[0] != '\0' && instQolVer[0] != '\0' &&
                             compareVersionStrings(remoteQolVer, instQolVer) > 0;

    if (optiOutdated || qolOutdated) {
        AcquireSRWLockExclusive(&g_statusLock);
        copyStrTrunc(g_status.latestOptiVersion, sizeof(g_status.latestOptiVersion),
                     optiOutdated ? remoteOptiVer : "");
        copyStrTrunc(g_status.latestQolVersion, sizeof(g_status.latestQolVersion),
                     qolOutdated ? remoteQolVer : "");
        InterlockedIncrement(&g_status.updateSeq);
        InterlockedExchange(&g_status.updateState, prloader::kUpdateAvailable);
        ReleaseSRWLockExclusive(&g_statusLock);
        loaderLog("update check (%s): UPDATE AVAILABLE (opti %s->%s, qol %s->%s)",
                  fromCache ? "cache" : "remote",
                  optiPresent ? instOptiVer : "none", optiOutdated ? remoteOptiVer : "ok",
                  qolPresent ? instQolVer : "none", qolOutdated ? remoteQolVer : "ok");
    } else {
        InterlockedExchange(&g_status.updateState, prloader::kUpdateUpToDate);
        loaderLog("update check (%s): up to date (opti=%s/%s, qol=%s/%s)",
                  fromCache ? "cache" : "remote",
                  optiPresent ? instOptiVer : "none", remoteOptiVer[0] ? remoteOptiVer : "-",
                  qolPresent ? instQolVer : "none", remoteQolVer[0] ? remoteQolVer : "-");
    }
    return 0;
}

BOOL CALLBACK startUpdateCheckCallback(PINIT_ONCE, PVOID, PVOID*) {
    if (!isTargetGameProcess()) return TRUE;
    ensureStatusInit();

    wchar_t benchOut[16] = {};
    if (getEnvW(L"PRBENCH_OUT_DIR", benchOut, 16)) {
        return TRUE;
    }
    if (InterlockedCompareExchange(&g_status.checkUpdates, 0, 0) == 0) {
        // Still reflect the Manager's saved stable/beta channel in the overlay even when
        // background network update checks are disabled.
        wchar_t modDir[kPathCap] = {};
        wchar_t gameCachePath[kPathCap] = {};
        wchar_t lad[kPathCap] = {};
        wchar_t ladCacheDir[kPathCap] = {};
        wchar_t ladCachePath[kPathCap] = {};
        if (getModuleDirW(g_selfModule, modDir, kPathCap)) {
            joinPathW(gameCachePath, kPathCap, modDir, L".pr_opti_update_cache.json");
        }
        if (getEnvW(L"LOCALAPPDATA", lad, kPathCap) &&
            joinPathW(ladCacheDir, kPathCap, lad, L"PROpti")) {
            joinPathW(ladCachePath, kPathCap, ladCacheDir, L"update_cache.json");
        }
        UpdateCacheData c1 = readUpdateCacheFile(gameCachePath);
        UpdateCacheData c2 = readUpdateCacheFile(ladCachePath);
        const UpdateCacheData& best = (c1.valid && (!c2.valid || c1.checkedAt >= c2.checkedAt)) ? c1 : c2;
        bool useBeta = (std::strchr(PR_OPTI_VERSION_STR, '-') != nullptr);
        if (best.valid && best.channel[0] != '\0') {
            useBeta = (_stricmp(best.channel, "beta") == 0);
        }
        wchar_t envCh[32] = {};
        if (getEnvW(L"PR_OPTI_CHANNEL", envCh, 32)) {
            if (equalsIgnoreCaseW(envCh, L"beta")) useBeta = true;
            else if (equalsIgnoreCaseW(envCh, L"stable")) useBeta = false;
        }
        reportChannelInternal(useBeta ? "beta" : "stable");
        loaderLog("update check: disabled by config (channel=%s)", useBeta ? "beta" : "stable");
        return TRUE;
    }
    const LONG optiState = InterlockedCompareExchange(&g_status.opti.state, 0, 0);
    const LONG qolState = InterlockedCompareExchange(&g_status.qol.state, 0, 0);
    if (optiState == prloader::kModNotPresent && qolState == prloader::kModNotPresent) {
        return TRUE;
    }

    // Pin d3d9.dll in memory before launching the background WinHTTP thread so
    // FreeLibrary can never unmap code while the update check is in flight.
    HMODULE pinnedMod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(&updateCheckThreadProc),
                            &pinnedMod)) {
        loaderLog("update check: failed to pin d3d9.dll (err=%lu); skipping background check",
                  static_cast<unsigned long>(GetLastError()));
        return TRUE;
    }

    HANDLE hThread = CreateThread(nullptr, 0, updateCheckThreadProc, nullptr, 0, nullptr);
    if (hThread) {
        SetThreadPriority(hThread, THREAD_PRIORITY_BELOW_NORMAL);
        CloseHandle(hThread);
    }
    return TRUE;
}

void ensureUpdateCheckStarted() {
    InitOnceExecuteOnce(&g_updateInitOnce, startUpdateCheckCallback, nullptr, nullptr);
}

void loadSiblingDll(int32_t moduleId, const char* dllName, const wchar_t* dllNameW,
                    const char* disableEnv, const wchar_t* disableEnvW,
                    const wchar_t* pathEnvW, const char* initExport, HMODULE& outHandle) {
    if (!isTargetGameProcess()) return;
    ensureLogInit();
    ensureStatusInit();

    wchar_t disabled[16] = {};
    if (getEnvW(disableEnvW, disabled, 16) && disabled[0] == L'1' && disabled[1] == L'\0') {
        loaderLog("%s: skipped (%s=1)", dllName, disableEnv);
        reportModuleStatusInternal(moduleId, prloader::kModDisabled, "", "disabled by env");
        return;
    }

    wchar_t dllPathW[kPathCap] = {};
    if (!getEnvW(pathEnvW, dllPathW, kPathCap)) {
        wchar_t modDir[kPathCap] = {};
        if (!getModuleDirW(g_selfModule, modDir, kPathCap) ||
            !joinPathW(dllPathW, kPathCap, modDir, dllNameW)) {
            loaderLog("ERROR: failed resolving sibling path for %s", dllName);
            return;
        }
    }

    char dllPathUtf8[kPathCap * 2] = {};
    wideToUtf8Buf(dllPathW, dllPathUtf8, sizeof(dllPathUtf8));

    DWORD attrs = GetFileAttributesW(dllPathW);
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        loaderLog("%s: not present at \"%s\"", dllName, dllPathUtf8);
        return;
    }

    HMODULE m = LoadLibraryW(dllPathW);
    if (!m) {
        const DWORD err = GetLastError();
        loaderLog("ERROR: LoadLibraryW(\"%s\") failed (err=%lu — check antivirus quarantine or 32-bit DLL integrity)",
                  dllPathUtf8, static_cast<unsigned long>(err));
        char detail[128] = {};
        std::snprintf(detail, sizeof(detail), "load failed err=%lu (see d3d9_loader.log)",
                      static_cast<unsigned long>(err));
        reportModuleStatusInternal(moduleId, prloader::kModError, "", detail);
        return;
    }
    if (m == g_selfModule) {
        outHandle = nullptr;
        return;
    }
    outHandle = m;
    auto pInit = reinterpret_cast<FnPrOptiInit>(reinterpret_cast<void*>(GetProcAddress(outHandle, initExport)));
    if (pInit) {
        int rc = pInit();
        loaderLog("%s: loaded at %p, %s() -> %d", dllName, outHandle, initExport, rc);
        // Backfill status for older DLLs that don't call PrLoader_ReportModuleStatus directly
        const prloader::ModuleStatus* slot = (moduleId == prloader::kModOpti) ? &g_status.opti : &g_status.qol;
        if (InterlockedCompareExchange(const_cast<volatile LONG*>(&slot->state), 0, 0) == prloader::kModNotPresent) {
            reportModuleStatusInternal(moduleId, rc ? prloader::kModOk : prloader::kModDisabled, "", "");
        }
    } else {
        loaderLog("ERROR: %s loaded at %p but missing %s export", dllName, outHandle, initExport);
        reportModuleStatusInternal(moduleId, prloader::kModError, "", "missing init export");
    }
}

BOOL CALLBACK initOptDllCallback(PINIT_ONCE, PVOID, PVOID*) {
    loadSiblingDll(prloader::kModOpti, "pr_opti.dll", L"pr_opti.dll", "PR_OPTI_DISABLE", L"PR_OPTI_DISABLE",
                   L"PR_OPTI_DLL", "PrOpti_Init", g_optDll);
    return TRUE;
}

void ensureOptDllLoaded() {
    InitOnceExecuteOnce(&g_optInitOnce, initOptDllCallback, nullptr, nullptr);
}

BOOL CALLBACK initQolDllCallback(PINIT_ONCE, PVOID, PVOID*) {
    loadSiblingDll(prloader::kModQol, "pr_qol.dll", L"pr_qol.dll", "PR_QOL_DISABLE", L"PR_QOL_DISABLE",
                   L"PR_QOL_DLL", "PrQol_Init", g_qolDll);
    if (g_qolDll) {
        pPrQolOnDirect3DCreate9 = reinterpret_cast<FnPrQolOnDirect3DCreate9>(
            reinterpret_cast<void*>(GetProcAddress(g_qolDll, "PrQol_OnDirect3DCreate9")));
    }
    return TRUE;
}

void ensureQolDllLoaded() {
    InitOnceExecuteOnce(&g_qolInitOnce, initQolDllCallback, nullptr, nullptr);
}

void notifyQolDirect3DCreate9(IDirect3D9* d3d) {
    if (!d3d || !g_qolDll) return;
    if (pPrQolOnDirect3DCreate9) {
        pPrQolOnDirect3DCreate9(d3d);
    }
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_selfModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        if (lpvReserved == nullptr) {
            // Do not call PrQol_Shutdown / PrOpti_Shutdown under the OS loader lock
            // (they may wait on worker threads or release COM objects). Each sibling DLL
            // handles its own safe non-blocking detach stats flush in DllMain.
            pPrQolOnDirect3DCreate9 = nullptr;
            g_qolDll = nullptr;
            g_optDll = nullptr;
        }
    }
    return TRUE;
}

#pragma GCC visibility push(default)
extern "C" {

IDirect3D9* WINAPI Direct3DCreate9(UINT SDKVersion) {
    if (!ensureRealD3D9()) return nullptr;
    ensureOptDllLoaded();
    ensureQolDllLoaded();
    ensureUpdateCheckStarted();
    disableWindowsD3D9FsoShimOnce();
    auto fn = pDirect3DCreate9.load(std::memory_order_acquire);
    if (!fn) return nullptr;
    IDirect3D9* d3d = fn(SDKVersion);
    if (g_realD3D9IsDxvk.load(std::memory_order_acquire)) {
        const UINT adapters = d3d ? d3d->GetAdapterCount() : 0u;
        if (!d3d || adapters == 0u) {
            const char* reason = d3d ? "Direct3DCreate9 returned 0 Vulkan adapters"
                                     : "Direct3DCreate9 returned NULL";
            if (d3d) {
                d3d->Release();
                d3d = nullptr;
            }
            if (fallbackFromDxvkToSystemD3D9(reason)) {
                disableWindowsD3D9FsoShimOnce();
                if (auto fallbackFn = pDirect3DCreate9.load(std::memory_order_acquire)) {
                    d3d = fallbackFn(SDKVersion);
                }
            }
        }
    }
    if (d3d) {
        updateWineDxvkBackendTag();
        logGpuAdapterOnce(d3d);
        notifyQolDirect3DCreate9(d3d);
    } else if (isTargetGameProcess()) {
        loaderLog("ERROR: Direct3DCreate9(0x%08X) returned NULL", SDKVersion);
    }
    return d3d;
}

HRESULT WINAPI Direct3DCreate9Ex(UINT SDKVersion, IDirect3D9Ex** ppD3D) {
    if (!ensureRealD3D9()) return D3DERR_NOTAVAILABLE;
    auto fnEx = pDirect3DCreate9Ex.load(std::memory_order_acquire);
    if (!fnEx) return D3DERR_NOTAVAILABLE;
    ensureOptDllLoaded();
    ensureQolDllLoaded();
    ensureUpdateCheckStarted();
    disableWindowsD3D9FsoShimOnce();
    HRESULT hr = fnEx(SDKVersion, ppD3D);
    if (ppD3D && g_realD3D9IsDxvk.load(std::memory_order_acquire)) {
        const bool created = (SUCCEEDED(hr) && *ppD3D);
        const UINT adapters = created ? (*ppD3D)->GetAdapterCount() : 0u;
        if (!created || adapters == 0u) {
            const char* reason = created ? "Direct3DCreate9Ex returned 0 Vulkan adapters"
                                         : "Direct3DCreate9Ex failed";
            if (created) {
                (*ppD3D)->Release();
                *ppD3D = nullptr;
                hr = D3DERR_NOTAVAILABLE;
            }
            if (fallbackFromDxvkToSystemD3D9(reason)) {
                disableWindowsD3D9FsoShimOnce();
                if (auto fallbackFnEx = pDirect3DCreate9Ex.load(std::memory_order_acquire)) {
                    hr = fallbackFnEx(SDKVersion, ppD3D);
                } else {
                    hr = D3DERR_NOTAVAILABLE;
                }
            }
        }
    }
    if (SUCCEEDED(hr) && ppD3D && *ppD3D) {
        updateWineDxvkBackendTag();
        logGpuAdapterOnce(*ppD3D);
        notifyQolDirect3DCreate9(*ppD3D);
    } else if (isTargetGameProcess()) {
        loaderLog("ERROR: Direct3DCreate9Ex(0x%08X) failed (hr=0x%08lX)",
                  SDKVersion, static_cast<unsigned long>(hr));
    }
    return hr;
}

int WINAPI D3DPERF_BeginEvent(D3DCOLOR col, LPCWSTR wszName) {
    if (ensureRealD3D9()) {
        if (auto fn = pD3DPERF_BeginEvent.load(std::memory_order_acquire)) return fn(col, wszName);
    }
    return 0;
}

int WINAPI D3DPERF_EndEvent() {
    if (ensureRealD3D9()) {
        if (auto fn = pD3DPERF_EndEvent.load(std::memory_order_acquire)) return fn();
    }
    return 0;
}

DWORD WINAPI D3DPERF_GetStatus() {
    if (ensureRealD3D9()) {
        if (auto fn = pD3DPERF_GetStatus.load(std::memory_order_acquire)) return fn();
    }
    return 0;
}

BOOL WINAPI D3DPERF_QueryRepeatFrame() {
    if (ensureRealD3D9()) {
        if (auto fn = pD3DPERF_QueryRepeatFrame.load(std::memory_order_acquire)) return fn();
    }
    return FALSE;
}

void WINAPI D3DPERF_SetMarker(D3DCOLOR col, LPCWSTR wszName) {
    if (ensureRealD3D9()) {
        if (auto fn = pD3DPERF_SetMarker.load(std::memory_order_acquire)) fn(col, wszName);
    }
}

void WINAPI D3DPERF_SetOptions(DWORD dwOptions) {
    if (ensureRealD3D9()) {
        if (auto fn = pD3DPERF_SetOptions.load(std::memory_order_acquire)) fn(dwOptions);
    }
}

void WINAPI D3DPERF_SetRegion(D3DCOLOR col, LPCWSTR wszName) {
    if (ensureRealD3D9()) {
        if (auto fn = pD3DPERF_SetRegion.load(std::memory_order_acquire)) fn(col, wszName);
    }
}

void WINAPI DebugSetMute() {
    if (ensureRealD3D9()) {
        if (auto fn = pDebugSetMute.load(std::memory_order_acquire)) fn();
    }
}

int WINAPI Direct3D9EnableMaximizedWindowedModeShim(UINT a) {
    if (ensureRealD3D9()) {
        if (a != 0 && shouldSuppressWindowsFsoShim()) {
            a = 0;
        }
        if (auto fn = pEnableMaxWinShim.load(std::memory_order_acquire)) return fn(a);
    }
    return 0;
}

prloader::LoaderStatus* WINAPI PrLoader_GetStatus() {
    ensureStatusInit();
    return &g_status;
}

void WINAPI PrLoader_ReportModuleStatus(int32_t moduleId, int32_t state, const char* version, const char* detail) {
    reportModuleStatusInternal(moduleId, state, version, detail);
}

void WINAPI PrLoader_ReportOverlayPrefs(int32_t overlayMode, int32_t checkUpdates) {
    reportOverlayPrefsInternal(overlayMode, checkUpdates);
}

void WINAPI PrLoader_ReportDisplayMode(const char* mode) {
    reportDisplayModeInternal(mode);
}

} // extern "C"
#pragma GCC visibility pop
