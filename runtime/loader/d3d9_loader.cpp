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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifndef PR_OPTI_VERSION_STR
#define PR_OPTI_VERSION_STR "1.2.1"
#endif
#ifndef PR_OPTI_GIT_SHA_STR
#define PR_OPTI_GIT_SHA_STR "unknown"
#endif

namespace {

HMODULE g_selfModule = nullptr;
HMODULE g_realD3D9 = nullptr;
HMODULE g_optDll = nullptr;
HMODULE g_qolDll = nullptr;
INIT_ONCE g_logInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_realInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_optInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_qolInitOnce = INIT_ONCE_STATIC_INIT;
SRWLOCK g_logLock = SRWLOCK_INIT;
std::string g_logPath;
std::atomic<bool> g_gpuLogged{false};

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

FnDirect3DCreate9 pDirect3DCreate9 = nullptr;
FnDirect3DCreate9Ex pDirect3DCreate9Ex = nullptr;
FnD3DPERF_BeginEvent pD3DPERF_BeginEvent = nullptr;
FnD3DPERF_EndEvent pD3DPERF_EndEvent = nullptr;
FnD3DPERF_GetStatus pD3DPERF_GetStatus = nullptr;
FnD3DPERF_QueryRepeatFrame pD3DPERF_QueryRepeatFrame = nullptr;
FnD3DPERF_SetMarker pD3DPERF_SetMarker = nullptr;
FnD3DPERF_SetOptions pD3DPERF_SetOptions = nullptr;
FnD3DPERF_SetRegion pD3DPERF_SetRegion = nullptr;
FnDebugSetMute pDebugSetMute = nullptr;
FnEnableMaxWinShim pEnableMaxWinShim = nullptr;

bool equalsIgnoreCase(const char* a, const char* b) {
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

bool isTargetGameProcess() {
    char exePath[MAX_PATH] = {};
    DWORD n = GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    const char* base = std::strrchr(exePath, '\\');
    base = base ? (base + 1) : exePath;
    return equalsIgnoreCase(base, "PRBF2.exe") || equalsIgnoreCase(base, "BF2.exe");
}

std::string getModuleDir(HMODULE mod) {
    char path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameA(mod, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return ".";
    char* slash = std::strrchr(path, '\\');
    if (slash) *slash = '\0';
    return std::string(path);
}

bool ensureDirRecursive(const std::string& dir) {
    if (dir.empty()) return false;
    DWORD attrs = GetFileAttributesA(dir.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) return true;
    size_t slash = dir.find_last_of("\\/");
    if (slash != std::string::npos && slash > 0) {
        std::string parent = dir.substr(0, slash);
        if (!(parent.size() == 2 && parent[1] == ':')) {
            ensureDirRecursive(parent);
        }
    }
    if (CreateDirectoryA(dir.c_str(), nullptr)) return true;
    return GetLastError() == ERROR_ALREADY_EXISTS;
}

bool tryOpenLogInDir(const std::string& dir, bool rotate, std::string& outPath) {
    if (!ensureDirRecursive(dir)) return false;
    std::string cur = dir + "\\d3d9_loader.log";
    if (rotate) {
        DWORD attrs = GetFileAttributesA(cur.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            std::string prev = dir + "\\d3d9_loader.prev.log";
            MoveFileExA(cur.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    }
    std::FILE* fp = std::fopen(cur.c_str(), rotate ? "wb" : "ab");
    if (!fp) return false;
    std::fclose(fp);
    outPath = cur;
    return true;
}

void loaderLog(const char* fmt, ...) {
    if (g_logPath.empty()) return;
    SYSTEMTIME st{};
    GetLocalTime(&st);

    AcquireSRWLockExclusive(&g_logLock);
    std::FILE* fp = std::fopen(g_logPath.c_str(), "ab");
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
    ReleaseSRWLockExclusive(&g_logLock);
}

BOOL CALLBACK initLogCallback(PINIT_ONCE, PVOID, PVOID*) {
    if (!isTargetGameProcess()) return TRUE;

    const char* benchOut = std::getenv("PRBENCH_OUT_DIR");
    if (benchOut && benchOut[0] != '\0') {
        g_logPath = std::string(benchOut) + "\\d3d9_loader.log";
    } else {
        std::string dir = getModuleDir(g_selfModule);
        if (!tryOpenLogInDir(dir, true, g_logPath)) {
            const char* lad = std::getenv("LOCALAPPDATA");
            if (!(lad && lad[0] && tryOpenLogInDir(std::string(lad) + "\\PROpti\\logs", true, g_logPath))) {
                const char* tmp = std::getenv("TEMP");
                if (tmp && tmp[0]) {
                    tryOpenLogInDir(std::string(tmp) + "\\PROpti\\logs", true, g_logPath);
                }
            }
        }
    }

    char exePath[MAX_PATH] = {};
    GetModuleFileNameA(nullptr, exePath, MAX_PATH);
    const char* base = std::strrchr(exePath, '\\');
    base = base ? (base + 1) : exePath;
    loaderLog("init: version=%s git=%s pid=%lu host=%s",
              PR_OPTI_VERSION_STR, PR_OPTI_GIT_SHA_STR,
              static_cast<unsigned long>(GetCurrentProcessId()), base);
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

BOOL CALLBACK initRealD3D9Callback(PINIT_ONCE, PVOID, PVOID*) {
    ensureLogInit();

    const char* overridePath = std::getenv("PR_OPTI_REAL_D3D9");
    if (overridePath && overridePath[0] != '\0') {
        HMODULE m = LoadLibraryA(overridePath);
        if (m && m != g_selfModule) {
            if (GetProcAddress(m, "Direct3DCreate9") != nullptr) {
                g_realD3D9 = m;
                loaderLog("real d3d9: loaded PR_OPTI_REAL_D3D9=\"%s\" (%p)", overridePath, m);
            } else {
                loaderLog("WARN: PR_OPTI_REAL_D3D9=\"%s\" missing Direct3DCreate9; ignoring", overridePath);
                FreeLibrary(m);
                g_realD3D9 = nullptr;
            }
        } else {
            loaderLog("WARN: failed loading PR_OPTI_REAL_D3D9=\"%s\" (err=%lu)",
                      overridePath, static_cast<unsigned long>(GetLastError()));
        }
    }

    // Optional sibling chain target (e.g. DXVK/ReShade renamed to d3d9_chain.dll by PR Opti Manager).
    if (!g_realD3D9) {
        std::string chainPath = getModuleDir(g_selfModule) + "\\d3d9_chain.dll";
        DWORD attrs = GetFileAttributesA(chainPath.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            HMODULE m = LoadLibraryA(chainPath.c_str());
            if (m && m != g_selfModule) {
                if (GetProcAddress(m, "Direct3DCreate9") != nullptr) {
                    g_realD3D9 = m;
                    loaderLog("real d3d9: chained sibling d3d9_chain.dll (%p)", m);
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

    if (!g_realD3D9) {
        char sysDir[MAX_PATH] = {};
        if (GetSystemDirectoryA(sysDir, MAX_PATH) > 0) {
            std::string fullPath = std::string(sysDir) + "\\d3d9.dll";
            HMODULE m = LoadLibraryA(fullPath.c_str());
            if (m && m != g_selfModule) {
                g_realD3D9 = m;
                loaderLog("real d3d9: loaded system \"%s\" (%p)", fullPath.c_str(), m);
            } else {
                loaderLog("ERROR: failed loading system \"%s\" (err=%lu)",
                          fullPath.c_str(), static_cast<unsigned long>(GetLastError()));
            }
        }
    }

    if (!g_realD3D9) return FALSE;

    pDirect3DCreate9 = reinterpret_cast<FnDirect3DCreate9>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "Direct3DCreate9")));
    pDirect3DCreate9Ex = reinterpret_cast<FnDirect3DCreate9Ex>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "Direct3DCreate9Ex")));
    pD3DPERF_BeginEvent = reinterpret_cast<FnD3DPERF_BeginEvent>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_BeginEvent")));
    pD3DPERF_EndEvent = reinterpret_cast<FnD3DPERF_EndEvent>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_EndEvent")));
    pD3DPERF_GetStatus = reinterpret_cast<FnD3DPERF_GetStatus>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_GetStatus")));
    pD3DPERF_QueryRepeatFrame = reinterpret_cast<FnD3DPERF_QueryRepeatFrame>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_QueryRepeatFrame")));
    pD3DPERF_SetMarker = reinterpret_cast<FnD3DPERF_SetMarker>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_SetMarker")));
    pD3DPERF_SetOptions = reinterpret_cast<FnD3DPERF_SetOptions>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_SetOptions")));
    pD3DPERF_SetRegion = reinterpret_cast<FnD3DPERF_SetRegion>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "D3DPERF_SetRegion")));
    pDebugSetMute = reinterpret_cast<FnDebugSetMute>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "DebugSetMute")));
    pEnableMaxWinShim = reinterpret_cast<FnEnableMaxWinShim>(reinterpret_cast<void*>(GetProcAddress(g_realD3D9, "Direct3D9EnableMaximizedWindowedModeShim")));
    return pDirect3DCreate9 != nullptr ? TRUE : FALSE;
}

bool ensureRealD3D9() {
    InitOnceExecuteOnce(&g_realInitOnce, initRealD3D9Callback, nullptr, nullptr);
    return pDirect3DCreate9 != nullptr;
}

BOOL CALLBACK initOptDllCallback(PINIT_ONCE, PVOID, PVOID*) {
    if (!isTargetGameProcess()) return TRUE;
    ensureLogInit();

    const char* disabled = std::getenv("PR_OPTI_DISABLE");
    if (disabled && disabled[0] == '1' && disabled[1] == '\0') {
        loaderLog("pr_opti.dll: skipped (PR_OPTI_DISABLE=1)");
        return TRUE;
    }

    std::string optPath;
    const char* customPath = std::getenv("PR_OPTI_DLL");
    if (customPath && customPath[0] != '\0') {
        optPath = customPath;
    } else {
        optPath = getModuleDir(g_selfModule) + "\\pr_opti.dll";
    }

    DWORD attrs = GetFileAttributesA(optPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        loaderLog("pr_opti.dll: not present at \"%s\"", optPath.c_str());
        return TRUE;
    }

    HMODULE m = LoadLibraryA(optPath.c_str());
    if (!m) {
        loaderLog("ERROR: LoadLibraryA(\"%s\") failed (err=%lu — check antivirus quarantine or 32-bit DLL integrity)",
                  optPath.c_str(), static_cast<unsigned long>(GetLastError()));
        return TRUE;
    }
    if (m == g_selfModule) {
        g_optDll = nullptr;
        return TRUE;
    }
    g_optDll = m;
    auto pInit = reinterpret_cast<FnPrOptiInit>(reinterpret_cast<void*>(GetProcAddress(g_optDll, "PrOpti_Init")));
    if (pInit) {
        int rc = pInit();
        loaderLog("pr_opti.dll: loaded at %p, PrOpti_Init() -> %d", g_optDll, rc);
    } else {
        loaderLog("ERROR: pr_opti.dll loaded at %p but missing PrOpti_Init export", g_optDll);
    }
    return TRUE;
}

void ensureOptDllLoaded() {
    InitOnceExecuteOnce(&g_optInitOnce, initOptDllCallback, nullptr, nullptr);
}

BOOL CALLBACK initQolDllCallback(PINIT_ONCE, PVOID, PVOID*) {
    if (!isTargetGameProcess()) return TRUE;
    ensureLogInit();

    const char* disabled = std::getenv("PR_QOL_DISABLE");
    if (disabled && disabled[0] == '1' && disabled[1] == '\0') {
        loaderLog("pr_qol.dll: skipped (PR_QOL_DISABLE=1)");
        return TRUE;
    }

    std::string qolPath;
    const char* customPath = std::getenv("PR_QOL_DLL");
    if (customPath && customPath[0] != '\0') {
        qolPath = customPath;
    } else {
        qolPath = getModuleDir(g_selfModule) + "\\pr_qol.dll";
    }

    DWORD attrs = GetFileAttributesA(qolPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        loaderLog("pr_qol.dll: not present at \"%s\"", qolPath.c_str());
        return TRUE;
    }

    HMODULE m = LoadLibraryA(qolPath.c_str());
    if (!m) {
        loaderLog("ERROR: LoadLibraryA(\"%s\") failed (err=%lu — check antivirus quarantine or 32-bit DLL integrity)",
                  qolPath.c_str(), static_cast<unsigned long>(GetLastError()));
        return TRUE;
    }
    if (m == g_selfModule) {
        g_qolDll = nullptr;
        return TRUE;
    }
    g_qolDll = m;
    auto pInit = reinterpret_cast<FnPrOptiInit>(reinterpret_cast<void*>(GetProcAddress(g_qolDll, "PrQol_Init")));
    if (pInit) {
        int rc = pInit();
        loaderLog("pr_qol.dll: loaded at %p, PrQol_Init() -> %d", g_qolDll, rc);
    } else {
        loaderLog("ERROR: pr_qol.dll loaded at %p but missing PrQol_Init export", g_qolDll);
    }
    return TRUE;
}

void ensureQolDllLoaded() {
    InitOnceExecuteOnce(&g_qolInitOnce, initQolDllCallback, nullptr, nullptr);
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_selfModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        if (lpvReserved == nullptr) {
            if (g_qolDll) {
                auto pShutdown = reinterpret_cast<FnPrOptiShutdown>(reinterpret_cast<void*>(GetProcAddress(g_qolDll, "PrQol_Shutdown")));
                if (pShutdown) pShutdown();
                g_qolDll = nullptr;
            }
            if (g_optDll) {
                auto pShutdown = reinterpret_cast<FnPrOptiShutdown>(reinterpret_cast<void*>(GetProcAddress(g_optDll, "PrOpti_Shutdown")));
                if (pShutdown) pShutdown();
                g_optDll = nullptr;
            }
        }
    }
    return TRUE;
}

extern "C" {

IDirect3D9* WINAPI Direct3DCreate9(UINT SDKVersion) {
    if (!ensureRealD3D9()) return nullptr;
    ensureOptDllLoaded();
    ensureQolDllLoaded();
    IDirect3D9* d3d = pDirect3DCreate9(SDKVersion);
    logGpuAdapterOnce(d3d);
    return d3d;
}

HRESULT WINAPI Direct3DCreate9Ex(UINT SDKVersion, IDirect3D9Ex** ppD3D) {
    if (!ensureRealD3D9() || !pDirect3DCreate9Ex) return D3DERR_NOTAVAILABLE;
    ensureOptDllLoaded();
    ensureQolDllLoaded();
    HRESULT hr = pDirect3DCreate9Ex(SDKVersion, ppD3D);
    if (SUCCEEDED(hr) && ppD3D && *ppD3D) {
        logGpuAdapterOnce(*ppD3D);
    }
    return hr;
}

int WINAPI D3DPERF_BeginEvent(D3DCOLOR col, LPCWSTR wszName) {
    if (ensureRealD3D9() && pD3DPERF_BeginEvent) return pD3DPERF_BeginEvent(col, wszName);
    return 0;
}

int WINAPI D3DPERF_EndEvent() {
    if (ensureRealD3D9() && pD3DPERF_EndEvent) return pD3DPERF_EndEvent();
    return 0;
}

DWORD WINAPI D3DPERF_GetStatus() {
    if (ensureRealD3D9() && pD3DPERF_GetStatus) return pD3DPERF_GetStatus();
    return 0;
}

BOOL WINAPI D3DPERF_QueryRepeatFrame() {
    if (ensureRealD3D9() && pD3DPERF_QueryRepeatFrame) return pD3DPERF_QueryRepeatFrame();
    return FALSE;
}

void WINAPI D3DPERF_SetMarker(D3DCOLOR col, LPCWSTR wszName) {
    if (ensureRealD3D9() && pD3DPERF_SetMarker) pD3DPERF_SetMarker(col, wszName);
}

void WINAPI D3DPERF_SetOptions(DWORD dwOptions) {
    if (ensureRealD3D9() && pD3DPERF_SetOptions) pD3DPERF_SetOptions(dwOptions);
}

void WINAPI D3DPERF_SetRegion(D3DCOLOR col, LPCWSTR wszName) {
    if (ensureRealD3D9() && pD3DPERF_SetRegion) pD3DPERF_SetRegion(col, wszName);
}

void WINAPI DebugSetMute() {
    if (ensureRealD3D9() && pDebugSetMute) pDebugSetMute();
}

int WINAPI Direct3D9EnableMaximizedWindowedModeShim(UINT a) {
    if (ensureRealD3D9() && pEnableMaxWinShim) return pEnableMaxWinShim(a);
    return 0;
}

} // extern "C"
