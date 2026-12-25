// Standalone zero-overhead d3d9.dll loader shim for pr_opti.dll.
//
// Forwards all D3D9 exports directly to the real system d3d9.dll (no proxy
// wrapper objects, zero per-frame overhead). When hosted inside PRBF2.exe or
// BF2.exe, loads sibling pr_opti.dll on Direct3DCreate9() (after RendDX9.dll
// is loaded) and invokes PrOpti_Init(). Non-game processes (e.g. PRLauncher.exe)
// receive a pure passthrough.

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

#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

HMODULE g_selfModule = nullptr;
HMODULE g_realD3D9 = nullptr;
HMODULE g_optDll = nullptr;
HMODULE g_qolDll = nullptr;
INIT_ONCE g_realInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_optInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_qolInitOnce = INIT_ONCE_STATIC_INIT;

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

BOOL CALLBACK initRealD3D9Callback(PINIT_ONCE, PVOID, PVOID*) {
    const char* overridePath = std::getenv("PR_OPTI_REAL_D3D9");
    if (overridePath && overridePath[0] != '\0') {
        HMODULE m = LoadLibraryA(overridePath);
        if (m && m != g_selfModule) {
            if (GetProcAddress(m, "Direct3DCreate9") != nullptr) {
                g_realD3D9 = m;
            } else {
                FreeLibrary(m);
                g_realD3D9 = nullptr;
            }
        }
    }

    // Optional sibling chain target (e.g. DXVK/ReShade renamed to d3d9_chain.dll by PR Opti Manager).
    if (!g_realD3D9) {
        std::string chainPath = getModuleDir(g_selfModule) + "\\d3d9_chain.dll";
        DWORD attrs = GetFileAttributesA(chainPath.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
            HMODULE m = LoadLibraryA(chainPath.c_str());
            if (m && m != g_selfModule) {
                g_realD3D9 = m;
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
            }
        }
    }

    if (!g_realD3D9) return FALSE;

    pDirect3DCreate9 = reinterpret_cast<FnDirect3DCreate9>(GetProcAddress(g_realD3D9, "Direct3DCreate9"));
    pDirect3DCreate9Ex = reinterpret_cast<FnDirect3DCreate9Ex>(GetProcAddress(g_realD3D9, "Direct3DCreate9Ex"));
    pD3DPERF_BeginEvent = reinterpret_cast<FnD3DPERF_BeginEvent>(GetProcAddress(g_realD3D9, "D3DPERF_BeginEvent"));
    pD3DPERF_EndEvent = reinterpret_cast<FnD3DPERF_EndEvent>(GetProcAddress(g_realD3D9, "D3DPERF_EndEvent"));
    pD3DPERF_GetStatus = reinterpret_cast<FnD3DPERF_GetStatus>(GetProcAddress(g_realD3D9, "D3DPERF_GetStatus"));
    pD3DPERF_QueryRepeatFrame = reinterpret_cast<FnD3DPERF_QueryRepeatFrame>(GetProcAddress(g_realD3D9, "D3DPERF_QueryRepeatFrame"));
    pD3DPERF_SetMarker = reinterpret_cast<FnD3DPERF_SetMarker>(GetProcAddress(g_realD3D9, "D3DPERF_SetMarker"));
    pD3DPERF_SetOptions = reinterpret_cast<FnD3DPERF_SetOptions>(GetProcAddress(g_realD3D9, "D3DPERF_SetOptions"));
    pD3DPERF_SetRegion = reinterpret_cast<FnD3DPERF_SetRegion>(GetProcAddress(g_realD3D9, "D3DPERF_SetRegion"));
    pDebugSetMute = reinterpret_cast<FnDebugSetMute>(GetProcAddress(g_realD3D9, "DebugSetMute"));
    pEnableMaxWinShim = reinterpret_cast<FnEnableMaxWinShim>(GetProcAddress(g_realD3D9, "Direct3D9EnableMaximizedWindowedModeShim"));
    return pDirect3DCreate9 != nullptr ? TRUE : FALSE;
}

bool ensureRealD3D9() {
    InitOnceExecuteOnce(&g_realInitOnce, initRealD3D9Callback, nullptr, nullptr);
    return pDirect3DCreate9 != nullptr;
}

BOOL CALLBACK initOptDllCallback(PINIT_ONCE, PVOID, PVOID*) {
    if (!isTargetGameProcess()) return TRUE;

    const char* disabled = std::getenv("PR_OPTI_DISABLE");
    if (disabled && disabled[0] == '1' && disabled[1] == '\0') return TRUE;

    std::string optPath;
    const char* customPath = std::getenv("PR_OPTI_DLL");
    if (customPath && customPath[0] != '\0') {
        optPath = customPath;
    } else {
        optPath = getModuleDir(g_selfModule) + "\\pr_opti.dll";
    }

    DWORD attrs = GetFileAttributesA(optPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return TRUE;
    }

    HMODULE m = LoadLibraryA(optPath.c_str());
    if (m == g_selfModule) {
        g_optDll = nullptr;
        return TRUE;
    }
    g_optDll = m;
    if (g_optDll) {
        auto pInit = reinterpret_cast<FnPrOptiInit>(GetProcAddress(g_optDll, "PrOpti_Init"));
        if (pInit) pInit();
    }
    return TRUE;
}

void ensureOptDllLoaded() {
    InitOnceExecuteOnce(&g_optInitOnce, initOptDllCallback, nullptr, nullptr);
}

BOOL CALLBACK initQolDllCallback(PINIT_ONCE, PVOID, PVOID*) {
    if (!isTargetGameProcess()) return TRUE;

    const char* disabled = std::getenv("PR_QOL_DISABLE");
    if (disabled && disabled[0] == '1' && disabled[1] == '\0') return TRUE;

    std::string qolPath;
    const char* customPath = std::getenv("PR_QOL_DLL");
    if (customPath && customPath[0] != '\0') {
        qolPath = customPath;
    } else {
        qolPath = getModuleDir(g_selfModule) + "\\pr_qol.dll";
    }

    DWORD attrs = GetFileAttributesA(qolPath.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return TRUE;
    }

    HMODULE m = LoadLibraryA(qolPath.c_str());
    if (m == g_selfModule) {
        g_qolDll = nullptr;
        return TRUE;
    }
    g_qolDll = m;
    if (g_qolDll) {
        auto pInit = reinterpret_cast<FnPrOptiInit>(GetProcAddress(g_qolDll, "PrQol_Init"));
        if (pInit) pInit();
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
                auto pShutdown = reinterpret_cast<FnPrOptiShutdown>(GetProcAddress(g_qolDll, "PrQol_Shutdown"));
                if (pShutdown) pShutdown();
                g_qolDll = nullptr;
            }
            if (g_optDll) {
                auto pShutdown = reinterpret_cast<FnPrOptiShutdown>(GetProcAddress(g_optDll, "PrOpti_Shutdown"));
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
    return pDirect3DCreate9(SDKVersion);
}

HRESULT WINAPI Direct3DCreate9Ex(UINT SDKVersion, IDirect3D9Ex** ppD3D) {
    if (!ensureRealD3D9() || !pDirect3DCreate9Ex) return D3DERR_NOTAVAILABLE;
    ensureOptDllLoaded();
    ensureQolDllLoaded();
    return pDirect3DCreate9Ex(SDKVersion, ppD3D);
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
