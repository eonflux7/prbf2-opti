#include <windows.h>
#include <d3d9.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "proxy_d3d9.h"
#include "load_profiler.h"
#include "deviation_showcase.h"
#include "infantry_showcase.h"
#include "mouse_showcase.h"
#include "recoil_showcase.h"
#include "win_sandbox.h"

namespace {

HMODULE g_selfModule = nullptr;
HMODULE g_realD3D9 = nullptr;
HMODULE g_optDll = nullptr;
HMODULE g_qolDll = nullptr;
bool g_optDllAttempted = false;
HANDLE g_assertThread = nullptr;
std::atomic<bool> g_stopAssertThread{false};

DWORD WINAPI assertDialogWatcher(LPVOID) {
    const char* outEnv = std::getenv("PRBENCH_OUT_DIR");
    std::string logPath = (outEnv && outEnv[0]) ? (std::string(outEnv) + "\\prbench.log") : "prbench.log";
    DWORD myPid = GetCurrentProcessId();

    while (!g_stopAssertThread.load()) {
        HWND dlg = FindWindowA("#32770", "BF2 Error");
        if (dlg) {
            DWORD dlgPid = 0;
            GetWindowThreadProcessId(dlg, &dlgPid);
            if (dlgPid == myPid) {
                char text[1024] = {};
                HWND staticCtrl = FindWindowExA(dlg, nullptr, "Static", nullptr);
                while (staticCtrl) {
                    char buf[512] = {};
                    GetWindowTextA(staticCtrl, buf, sizeof(buf) - 1);
                    if (buf[0] != '\0') {
                        std::strncat(text, buf, sizeof(text) - std::strlen(text) - 2);
                        std::strncat(text, " ", sizeof(text) - std::strlen(text) - 2);
                    }
                    staticCtrl = FindWindowExA(dlg, staticCtrl, "Static", nullptr);
                }
                prbench::incrementAssertCount();
                if (std::FILE* fp = std::fopen(logPath.c_str(), "ab")) {
                    std::fprintf(fp, "[prbench] auto-continued BF2 Error dialog: %s\n", text);
                    std::fclose(fp);
                }
                // Click Continue (IDCONTINUE=11) or Ignore (IDIGNORE=5) or OK (IDOK=1)
                if (GetDlgItem(dlg, IDCONTINUE)) {
                    PostMessageA(dlg, WM_COMMAND, MAKEWPARAM(IDCONTINUE, BN_CLICKED),
                                 reinterpret_cast<LPARAM>(GetDlgItem(dlg, IDCONTINUE)));
                } else if (GetDlgItem(dlg, IDIGNORE)) {
                    PostMessageA(dlg, WM_COMMAND, MAKEWPARAM(IDIGNORE, BN_CLICKED),
                                 reinterpret_cast<LPARAM>(GetDlgItem(dlg, IDIGNORE)));
                }
            }
        }
        Sleep(100);
    }
    return 0;
}

using FnDirect3DCreate9 = IDirect3D9*(WINAPI*)(UINT);
using FnD3DPERF_BeginEvent = int(WINAPI*)(D3DCOLOR, LPCWSTR);
using FnD3DPERF_EndEvent = int(WINAPI*)();
using FnD3DPERF_GetStatus = DWORD(WINAPI*)();
using FnD3DPERF_QueryRepeatFrame = BOOL(WINAPI*)();
using FnD3DPERF_SetMarker = void(WINAPI*)(D3DCOLOR, LPCWSTR);
using FnD3DPERF_SetOptions = void(WINAPI*)(DWORD);
using FnD3DPERF_SetRegion = void(WINAPI*)(D3DCOLOR, LPCWSTR);

FnDirect3DCreate9 pDirect3DCreate9 = nullptr;
FnD3DPERF_BeginEvent pD3DPERF_BeginEvent = nullptr;
FnD3DPERF_EndEvent pD3DPERF_EndEvent = nullptr;
FnD3DPERF_GetStatus pD3DPERF_GetStatus = nullptr;
FnD3DPERF_QueryRepeatFrame pD3DPERF_QueryRepeatFrame = nullptr;
FnD3DPERF_SetMarker pD3DPERF_SetMarker = nullptr;
FnD3DPERF_SetOptions pD3DPERF_SetOptions = nullptr;
FnD3DPERF_SetRegion pD3DPERF_SetRegion = nullptr;

bool loadRealD3D9() {
    if (g_realD3D9) return true;

    const char* overridePath = std::getenv("PRBENCH_REAL_D3D9");
    if (overridePath && overridePath[0] != '\0') {
        HMODULE m = LoadLibraryA(overridePath);
        if (m && m != g_selfModule) {
            g_realD3D9 = m;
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

    if (!g_realD3D9) return false;

    pDirect3DCreate9 = reinterpret_cast<FnDirect3DCreate9>(GetProcAddress(g_realD3D9, "Direct3DCreate9"));
    pD3DPERF_BeginEvent = reinterpret_cast<FnD3DPERF_BeginEvent>(GetProcAddress(g_realD3D9, "D3DPERF_BeginEvent"));
    pD3DPERF_EndEvent = reinterpret_cast<FnD3DPERF_EndEvent>(GetProcAddress(g_realD3D9, "D3DPERF_EndEvent"));
    pD3DPERF_GetStatus = reinterpret_cast<FnD3DPERF_GetStatus>(GetProcAddress(g_realD3D9, "D3DPERF_GetStatus"));
    pD3DPERF_QueryRepeatFrame = reinterpret_cast<FnD3DPERF_QueryRepeatFrame>(GetProcAddress(g_realD3D9, "D3DPERF_QueryRepeatFrame"));
    pD3DPERF_SetMarker = reinterpret_cast<FnD3DPERF_SetMarker>(GetProcAddress(g_realD3D9, "D3DPERF_SetMarker"));
    pD3DPERF_SetOptions = reinterpret_cast<FnD3DPERF_SetOptions>(GetProcAddress(g_realD3D9, "D3DPERF_SetOptions"));
    pD3DPERF_SetRegion = reinterpret_cast<FnD3DPERF_SetRegion>(GetProcAddress(g_realD3D9, "D3DPERF_SetRegion"));
    return pDirect3DCreate9 != nullptr;
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_selfModule = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
        prbench::applyDpiAwarenessFromEnv();
        prbench::installDocsRedirectFromEnv();
        const char* autoCont = std::getenv("PRBENCH_AUTO_CONTINUE_ASSERTS");
        if (!autoCont || std::atoi(autoCont) != 0) {
            g_stopAssertThread.store(false);
            g_assertThread = CreateThread(nullptr, 0, assertDialogWatcher, nullptr, 0, nullptr);
        }
    } else if (fdwReason == DLL_PROCESS_DETACH) {
        g_stopAssertThread.store(true);
        if (g_assertThread) {
            CloseHandle(g_assertThread);
            g_assertThread = nullptr;
        }
        prbench::flushActiveMetricsOnExit();
        prbench::shutdownRecoilShowcase();
        prbench::shutdownInfantryShowcase();
        prbench::shutdownDeviationShowcase();
        prbench::shutdownMouseShowcase();
        HMODULE qolMod = g_qolDll ? g_qolDll : g_optDll;
        if (qolMod) {
            using FnVoid = void(WINAPI*)();
            const char* fnName = (lpvReserved == nullptr) ? "PrQol_Shutdown" : "PrQol_FlushStats";
            auto pQolFn = reinterpret_cast<FnVoid>(
                reinterpret_cast<void*>(GetProcAddress(qolMod, fnName)));
            if (pQolFn) pQolFn();
        }
    }
    return TRUE;
}

extern "C" {

void loadOptDllOnce() {
    if (g_optDllAttempted) return;
    g_optDllAttempted = true;
    using FnInit = int(WINAPI*)();
    const char* optPath = std::getenv("PRBENCH_OPT_DLL");
    if (optPath && optPath[0] != '\0') {
        g_optDll = LoadLibraryA(optPath);
        if (g_optDll) {
            auto pInit = reinterpret_cast<FnInit>(
                reinterpret_cast<void*>(GetProcAddress(g_optDll, "PrOpti_Init")));
            if (!pInit) {
                pInit = reinterpret_cast<FnInit>(
                    reinterpret_cast<void*>(GetProcAddress(g_optDll, "PrQol_Init")));
            }
            if (pInit) pInit();
        }
    }
    const char* qolPath = std::getenv("PRBENCH_QOL_DLL");
    if (qolPath && qolPath[0] != '\0') {
        g_qolDll = LoadLibraryA(qolPath);
        if (g_qolDll) {
            auto pQolInit = reinterpret_cast<FnInit>(
                reinterpret_cast<void*>(GetProcAddress(g_qolDll, "PrQol_Init")));
            if (pQolInit) pQolInit();
        }
    }
}

IDirect3D9* WINAPI Direct3DCreate9(UINT SDKVersion) {
    prbench::applyDpiAwarenessFromEnv();
    prbench::installDocsRedirectFromEnv();
    prbench::LoadProfiler::initAtDirect3DCreate9();
    prbench::initRecoilShowcaseAtDirect3DCreate9();
    prbench::initInfantryShowcaseAtDirect3DCreate9();
    prbench::initDeviationShowcaseAtDirect3DCreate9();
    prbench::initMouseShowcaseAtDirect3DCreate9();
    loadOptDllOnce();
    if (!loadRealD3D9()) return nullptr;
    IDirect3D9* realD3D = pDirect3DCreate9(SDKVersion);
    if (!realD3D) return nullptr;
    IDirect3D9* proxyD3D = new prbench::ProxyDirect3D9(realD3D);
    if (g_qolDll) {
        using FnOnD3D9 = void(WINAPI*)(void*);
        auto pOnD3D9 = reinterpret_cast<FnOnD3D9>(
            reinterpret_cast<void*>(GetProcAddress(g_qolDll, "PrQol_OnDirect3DCreate9")));
        if (pOnD3D9) pOnD3D9(proxyD3D);
    }
    return proxyD3D;
}

int WINAPI D3DPERF_BeginEvent(D3DCOLOR col, LPCWSTR wszName) {
    if (loadRealD3D9() && pD3DPERF_BeginEvent) return pD3DPERF_BeginEvent(col, wszName);
    return 0;
}

int WINAPI D3DPERF_EndEvent() {
    if (loadRealD3D9() && pD3DPERF_EndEvent) return pD3DPERF_EndEvent();
    return 0;
}

DWORD WINAPI D3DPERF_GetStatus() {
    if (loadRealD3D9() && pD3DPERF_GetStatus) return pD3DPERF_GetStatus();
    return 0;
}

BOOL WINAPI D3DPERF_QueryRepeatFrame() {
    if (loadRealD3D9() && pD3DPERF_QueryRepeatFrame) return pD3DPERF_QueryRepeatFrame();
    return FALSE;
}

void WINAPI D3DPERF_SetMarker(D3DCOLOR col, LPCWSTR wszName) {
    if (loadRealD3D9() && pD3DPERF_SetMarker) pD3DPERF_SetMarker(col, wszName);
}

void WINAPI D3DPERF_SetOptions(DWORD dwOptions) {
    if (loadRealD3D9() && pD3DPERF_SetOptions) pD3DPERF_SetOptions(dwOptions);
}

void WINAPI D3DPERF_SetRegion(D3DCOLOR col, LPCWSTR wszName) {
    if (loadRealD3D9() && pD3DPERF_SetRegion) pD3DPERF_SetRegion(col, wszName);
}

} // extern "C"
