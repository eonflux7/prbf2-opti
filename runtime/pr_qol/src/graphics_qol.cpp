#include "graphics_qol.h"

#include <windows.h>
#include <d3d9.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "loader_status.h"
#include "pr_offsets.h"
#include "window_hook.h"

namespace prqol {

namespace {

constexpr uint32_t kMaxSamplerStages = 8;

uintptr_t g_rendBase = 0;
void** g_rendererBasePtr = nullptr;
LogFn g_logFn = nullptr;
uint32_t g_requestedAniso = 0;
float g_anisoLodBias = 0.0f;
uint32_t g_lodBiasDword = 0;
bool g_hasLodBias = false;
bool g_msaaAtocRequested = false;

IDirect3DDevice9* g_probedDevice = nullptr;
uint32_t g_effectiveAniso = 0;

// Render-thread shadow state per sampler stage (StateManager only runs on main D3D9 thread)
uint32_t g_wantMin[kMaxSamplerStages]   = {};
uint32_t g_wantMip[kMaxSamplerStages]   = {};
uint32_t g_wantAddrU[kMaxSamplerStages] = {};
uint32_t g_wantAddrV[kMaxSamplerStages] = {};
uint32_t g_hwMaxAniso[kMaxSamplerStages] = {
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu
};
uint32_t g_hwMinFilter[kMaxSamplerStages] = {
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu,
    0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu
};

// Render-thread shadow state for MSAA Alpha-to-Coverage on alpha-tested world cutouts
bool g_rsZWrite = true;
bool g_rsAlphaTest = false;
bool g_rsAlphaBlend = false;
uint32_t g_rsAlphaRef = 0;
uint32_t g_rsColorWrite = 0x0Fu;
bool g_engineAtoc = false;
bool g_injectedAtoc = false;
bool g_loggedAtocActive = false;

using OnResetDeviceFn = void(__thiscall*)(void* self);
using RenderStateIssueFn = void(__thiscall*)(void* rsBlock, uint32_t state, uint32_t value);
using IsNvidiaFn = bool(__thiscall*)(void* gpuInfo);
using IsMsaaActiveFn = bool(__thiscall*)(void* rendBase);

OnResetDeviceFn g_origOnResetDevice = nullptr;
RenderStateIssueFn g_origRenderStateIssue = nullptr;
IsNvidiaFn g_origIsNvidia = nullptr;
IsMsaaActiveFn g_isMsaaActiveFn = nullptr;

uint64_t g_anisoClampsLifted = 0;
uint64_t g_trilinearUpgrades = 0;
uint64_t g_anisoWrites = 0;
uint64_t g_lodBiasWrites = 0;
uint64_t g_deviceResets = 0;
uint64_t g_atocVendorFixes = 0;
std::atomic<uint64_t> g_atocCutoutEnables{0};

// Shadow map scaling & world-space texel-grid stabilization state
using CreateShadowResFn = bool(__thiscall*)(void* self);
using CalcDirShadowMatFn = void(__cdecl*)();

CreateShadowResFn g_origCreateShadowRes = nullptr;
CalcDirShadowMatFn g_origCalcDirMat = nullptr;
int g_requestedShadowSize = 0;
int g_effectiveShadowSize = 0;
int g_loggedShadowRes = 0;
bool g_shadowStabilizeActive = false;
bool g_loggedShadowSnap = false;
std::atomic<uint64_t> g_shadowResCreates{0};
std::atomic<uint64_t> g_shadowSnapFrames{0};
std::atomic<uint64_t> g_shadowSnapFallbacks{0};

// Borderless windowed fullscreen D3D9 CreateDevice / Reset vtable hooks
using D3D9CreateDeviceFn = HRESULT(WINAPI*)(
    IDirect3D9* self,
    UINT adapter,
    D3DDEVTYPE devType,
    HWND hFocusWnd,
    DWORD behaviorFlags,
    D3DPRESENT_PARAMETERS* pPP,
    IDirect3DDevice9** ppDevice);
using D3D9DeviceResetFn = HRESULT(WINAPI*)(
    IDirect3DDevice9* self,
    D3DPRESENT_PARAMETERS* pPP);

std::atomic<bool> g_borderlessEnabled{false};
SRWLOCK g_borderlessVtblLock = SRWLOCK_INIT;
constexpr size_t kMaxBorderlessVtbls = 8;
struct BorderlessVtblEntry {
    void** vtbl;
    void* orig;
};
BorderlessVtblEntry g_d3d9VtblHooks[kMaxBorderlessVtbls] = {};
size_t g_d3d9VtblHookCount = 0;
BorderlessVtblEntry g_devVtblHooks[kMaxBorderlessVtbls] = {};
size_t g_devVtblHookCount = 0;
std::atomic<uint64_t> g_borderlessCreateCalls{0};
std::atomic<uint64_t> g_borderlessForcedWindowed{0};
std::atomic<uint64_t> g_borderlessResetCalls{0};
std::atomic<uint32_t> g_borderlessLostResetLogs{0};
std::atomic<UINT> g_borderlessWindowedW{0};
std::atomic<UINT> g_borderlessWindowedH{0};

void* lookupVtblHookOrig(const BorderlessVtblEntry* table, const size_t& count, const void* obj) {
    void* const* vtbl = obj ? *reinterpret_cast<void* const* const*>(obj) : nullptr;
    void* orig = nullptr;
    AcquireSRWLockShared(&g_borderlessVtblLock);
    for (size_t i = 0; i < count; ++i) {
        if (table[i].vtbl == vtbl) {
            orig = table[i].orig;
            break;
        }
    }
    if (!orig && count > 0) {
        orig = table[0].orig;
    }
    ReleaseSRWLockShared(&g_borderlessVtblLock);
    return orig;
}

bool isTransientDeviceResetError(HRESULT hr) {
    return hr == D3DERR_DEVICELOST ||
           hr == D3DERR_DEVICENOTRESET ||
           hr == D3DERR_DRIVERINTERNALERROR ||
           hr == D3DERR_OUTOFVIDEOMEMORY;
}

bool checkWindowedMsaaSupported(
    IDirect3D9* d3d,
    UINT adapter,
    D3DDEVTYPE devType,
    const D3DPRESENT_PARAMETERS& modPP,
    D3DMULTISAMPLE_TYPE candidate,
    DWORD& outMaxQual)
{
    DWORD colorQual = 0;
    if (FAILED(d3d->CheckDeviceMultiSampleType(
            adapter, devType, modPP.BackBufferFormat, TRUE, candidate, &colorQual)) ||
        colorQual == 0) {
        return false;
    }
    DWORD maxQual = colorQual;
    if (modPP.EnableAutoDepthStencil) {
        DWORD depthQual = 0;
        if (FAILED(d3d->CheckDeviceMultiSampleType(
                adapter, devType, modPP.AutoDepthStencilFormat, TRUE, candidate, &depthQual)) ||
            depthQual == 0) {
            return false;
        }
        if (depthQual < maxQual) maxQual = depthQual;
    }
    outMaxQual = maxQual;
    return true;
}

void sanitizeWindowedMultiSample(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE devType, D3DPRESENT_PARAMETERS& modPP) {
    if (!d3d || modPP.MultiSampleType == D3DMULTISAMPLE_NONE) return;
    DWORD maxQual = 0;
    if (checkWindowedMsaaSupported(d3d, adapter, devType, modPP, modPP.MultiSampleType, maxQual)) {
        if (modPP.MultiSampleQuality >= maxQual) {
            modPP.MultiSampleQuality = maxQual - 1;
        }
        return;
    }

    const D3DMULTISAMPLE_TYPE origType = modPP.MultiSampleType;
    const int startMs = std::min(static_cast<int>(origType) - 1,
                                 static_cast<int>(D3DMULTISAMPLE_16_SAMPLES));
    for (int ms = startMs; ms >= static_cast<int>(D3DMULTISAMPLE_2_SAMPLES); --ms) {
        auto candidate = static_cast<D3DMULTISAMPLE_TYPE>(ms);
        DWORD qual = 0;
        if (checkWindowedMsaaSupported(d3d, adapter, devType, modPP, candidate, qual)) {
            modPP.MultiSampleType = candidate;
            if (modPP.MultiSampleQuality >= qual) {
                modPP.MultiSampleQuality = qual - 1;
            }
            if (g_logFn) {
                g_logFn("borderless: windowed MSAA %d unsupported for fmt=0x%X/ds=0x%X; stepped down to %d (qual=%lu)",
                        static_cast<int>(origType), static_cast<unsigned>(modPP.BackBufferFormat),
                        static_cast<unsigned>(modPP.AutoDepthStencilFormat),
                        ms, static_cast<unsigned long>(modPP.MultiSampleQuality));
            }
            return;
        }
    }

    modPP.MultiSampleType = D3DMULTISAMPLE_NONE;
    modPP.MultiSampleQuality = 0;
    if (g_logFn) {
        g_logFn("borderless: windowed MSAA %d unsupported for fmt=0x%X/ds=0x%X; falling back to NONE",
                static_cast<int>(origType), static_cast<unsigned>(modPP.BackBufferFormat),
                static_cast<unsigned>(modPP.AutoDepthStencilFormat));
    }
}

bool isWindowStyleDecorated(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    const DWORD style = static_cast<DWORD>(GetWindowLongA(hwnd, GWL_STYLE));
    const DWORD exStyle = static_cast<DWORD>(GetWindowLongA(hwnd, GWL_EXSTYLE));
    return ((style & (WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZE)) != 0) ||
           ((exStyle & WS_EX_TOPMOST) != 0);
}

void reportLoaderDisplayMode(const char* mode) {
    if (!mode || !mode[0]) return;
    HMODULE hD3d9 = GetModuleHandleA("d3d9.dll");
    if (!hD3d9) return;
    auto fn = reinterpret_cast<prloader::FnReportDisplayMode>(
        reinterpret_cast<void*>(GetProcAddress(hD3d9, "PrLoader_ReportDisplayMode")));
    if (fn) {
        fn(mode);
    }
}

bool readEngineRequestedModeSize(UINT& outW, UINT& outH) {
    if (!g_rendererBasePtr) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(g_rendererBasePtr, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) {
        return false;
    }
    const auto* rb = static_cast<const uint8_t*>(*g_rendererBasePtr);
    if (!rb) return false;
    if (!VirtualQuery(rb + proffsets::renddx9::kRendBase_ModeWidthOff, &mbi, sizeof(mbi)) ||
        mbi.State != MEM_COMMIT) {
        return false;
    }
    const uint16_t w = *reinterpret_cast<const uint16_t*>(rb + proffsets::renddx9::kRendBase_ModeWidthOff);
    const uint16_t h = *reinterpret_cast<const uint16_t*>(rb + proffsets::renddx9::kRendBase_ModeHeightOff);
    if (w < 320 || h < 200 || w > 16384 || h > 16384) return false;
    outW = static_cast<UINT>(w);
    outH = static_cast<UINT>(h);
    return true;
}

void writeBackResolvedPresentDims(D3DPRESENT_PARAMETERS* pPP, const D3DPRESENT_PARAMETERS& modPP) {
    if (!pPP) return;
    // D3D9 fills in zero BackBufferWidth/Height/Count on successful CreateDevice/Reset;
    // mirror those back into RendDX9Base::pp when we routed through a local modPP copy.
    if (pPP->BackBufferWidth == 0 && modPP.BackBufferWidth > 0) {
        pPP->BackBufferWidth = modPP.BackBufferWidth;
    }
    if (pPP->BackBufferHeight == 0 && modPP.BackBufferHeight > 0) {
        pPP->BackBufferHeight = modPP.BackBufferHeight;
    }
    if (pPP->BackBufferCount == 0 && modPP.BackBufferCount > 0) {
        pPP->BackBufferCount = modPP.BackBufferCount;
    }
}

HRESULT WINAPI hookD3D9DeviceReset(IDirect3DDevice9* self, D3DPRESENT_PARAMETERS* pPP) {
    auto origFn = reinterpret_cast<D3D9DeviceResetFn>(
        lookupVtblHookOrig(g_devVtblHooks, g_devVtblHookCount, self));
    if (!origFn) return D3DERR_INVALIDCALL;
    g_borderlessResetCalls.fetch_add(1, std::memory_order_relaxed);

    const bool borderlessOn = g_borderlessEnabled.load(std::memory_order_acquire);
    HWND targetWnd = (pPP && pPP->hDeviceWindow) ? pPP->hDeviceWindow : nullptr;
    UINT adapter = D3DADAPTER_DEFAULT;
    D3DDEVTYPE devType = D3DDEVTYPE_HAL;
    if (self) {
        D3DDEVICE_CREATION_PARAMETERS cp{};
        if (SUCCEEDED(self->GetCreationParameters(&cp))) {
            adapter = cp.AdapterOrdinal;
            devType = cp.DeviceType;
            if (!targetWnd) targetWnd = cp.hFocusWindow;
        }
    }

    RECT origClient{};
    const bool haveOrigClient =
        (targetWnd && IsWindow(targetWnd) && GetClientRect(targetWnd, &origClient) != FALSE &&
         (origClient.right - origClient.left) > 0 && (origClient.bottom - origClient.top) > 0);
    if (borderlessOn && targetWnd && IsWindow(targetWnd) &&
        IsWindowVisible(targetWnd) && !IsIconic(targetWnd) &&
        isWindowStyleDecorated(targetWnd)) {
        applyBorderlessWindow(targetWnd, true);
    }

    HRESULT hr = D3DERR_INVALIDCALL;
    bool usedWindowed = (pPP == nullptr || pPP->Windowed != FALSE);
    if (borderlessOn && pPP && !pPP->Windowed) {
        D3DPRESENT_PARAMETERS modPP = *pPP;
        modPP.Windowed = TRUE;
        modPP.FullScreen_RefreshRateInHz = 0;

        D3DDISPLAYMODE dm{};
        bool gotMode = false;
        IDirect3D9* d3d = nullptr;
        if (self && SUCCEEDED(self->GetDirect3D(&d3d)) && d3d) {
            if (SUCCEEDED(d3d->GetAdapterDisplayMode(adapter, &dm))) {
                gotMode = true;
            }
        }
        if (!gotMode && self && SUCCEEDED(self->GetDisplayMode(0, &dm))) {
            gotMode = true;
        }
        if (gotMode) {
            modPP.BackBufferFormat = dm.Format;
        }
        if (d3d) {
            sanitizeWindowedMultiSample(d3d, adapter, devType, modPP);
            d3d->Release();
        }

        hr = origFn(self, &modPP);
        if (FAILED(hr)) {
            if (isTransientDeviceResetError(hr)) {
                const uint32_t n = g_borderlessLostResetLogs.fetch_add(1, std::memory_order_relaxed);
                if (g_logFn && (n < 4u || (n % 64u) == 0u)) {
                    g_logFn("borderless: Reset returned transient hr=0x%08lX; keeping borderless (count=%u)",
                            static_cast<unsigned long>(hr), n + 1u);
                }
                return hr;
            }
            if (g_logFn) {
                g_logFn("borderless: Reset windowed rewrite failed (hr=0x%08lX); retrying verbatim",
                        static_cast<unsigned long>(hr));
            }
            hr = origFn(self, pPP);
            usedWindowed = false;
            if (SUCCEEDED(hr)) {
                g_borderlessEnabled.store(false, std::memory_order_release);
                setBorderlessMode(false);
            }
        } else {
            writeBackResolvedPresentDims(pPP, modPP);
            usedWindowed = true;
            g_borderlessForcedWindowed.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (borderlessOn && pPP && pPP->Windowed &&
               pPP->BackBufferWidth == 0 && pPP->BackBufferHeight == 0) {
        // Read BF2's exact requested mode dimensions from RendDX9Base (+0xA4/+0xA6) so
        // non-native windowed resolutions stay sharp/aligned even when WM_WINDOWPOSCHANGING
        // already stretched the window to the monitor rect or after in-game Video Options edits.
        UINT useW = 0;
        UINT useH = 0;
        if (!readEngineRequestedModeSize(useW, useH)) {
            useW = g_borderlessWindowedW.load(std::memory_order_acquire);
            useH = g_borderlessWindowedH.load(std::memory_order_acquire);
            if ((useW == 0 || useH == 0) && haveOrigClient) {
                useW = static_cast<UINT>(origClient.right - origClient.left);
                useH = static_cast<UINT>(origClient.bottom - origClient.top);
            }
        }
        if (useW > 0 && useH > 0) {
            D3DPRESENT_PARAMETERS modPP = *pPP;
            modPP.BackBufferWidth = useW;
            modPP.BackBufferHeight = useH;
            hr = origFn(self, &modPP);
            if (FAILED(hr)) {
                hr = origFn(self, pPP);
            } else {
                writeBackResolvedPresentDims(pPP, modPP);
                g_borderlessWindowedW.store(useW, std::memory_order_release);
                g_borderlessWindowedH.store(useH, std::memory_order_release);
            }
        } else {
            hr = origFn(self, pPP);
        }
    } else {
        hr = origFn(self, pPP);
    }

    if (SUCCEEDED(hr)) {
        if (g_borderlessEnabled.load(std::memory_order_acquire) && usedWindowed && targetWnd && IsWindow(targetWnd)) {
            applyBorderlessWindow(targetWnd, true);
            reportLoaderDisplayMode("Borderless");
        } else {
            reportLoaderDisplayMode(usedWindowed ? "Windowed" : "Fullscreen");
        }
    }
    return hr;
}

void hookDeviceResetVtbl(IDirect3DDevice9* dev) {
    if (!dev) return;
    void** vtbl = *reinterpret_cast<void***>(dev);
    if (!vtbl) return;

    AcquireSRWLockExclusive(&g_borderlessVtblLock);
    bool exists = false;
    for (size_t i = 0; i < g_devVtblHookCount; ++i) {
        if (g_devVtblHooks[i].vtbl == vtbl) {
            exists = true;
            break;
        }
    }
    if (!exists && g_devVtblHookCount < kMaxBorderlessVtbls) {
        void** slot = &vtbl[16];
        void* cur = *slot;
        if (cur != reinterpret_cast<void*>(&hookD3D9DeviceReset)) {
            DWORD oldProt = 0;
            if (VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
                g_devVtblHooks[g_devVtblHookCount++] = {vtbl, cur};
                *slot = reinterpret_cast<void*>(&hookD3D9DeviceReset);
                DWORD dummy = 0;
                VirtualProtect(slot, sizeof(void*), oldProt, &dummy);
                if (g_logFn) {
                    g_logFn("borderless: hooked IDirect3DDevice9::Reset vtbl=%p orig=%p (slot=%zu)",
                            vtbl, cur, g_devVtblHookCount - 1);
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&g_borderlessVtblLock);
}

HRESULT WINAPI hookD3D9CreateDevice(
    IDirect3D9* self,
    UINT adapter,
    D3DDEVTYPE devType,
    HWND hFocusWnd,
    DWORD behaviorFlags,
    D3DPRESENT_PARAMETERS* pPP,
    IDirect3DDevice9** ppDevice)
{
    auto origFn = reinterpret_cast<D3D9CreateDeviceFn>(
        lookupVtblHookOrig(g_d3d9VtblHooks, g_d3d9VtblHookCount, self));
    if (!origFn) return D3DERR_INVALIDCALL;
    g_borderlessCreateCalls.fetch_add(1, std::memory_order_relaxed);

    const bool borderlessOn = g_borderlessEnabled.load(std::memory_order_acquire);
    HWND targetWnd = (pPP && pPP->hDeviceWindow) ? pPP->hDeviceWindow : hFocusWnd;
    RECT origClient{};
    const bool haveOrigClient =
        (targetWnd && IsWindow(targetWnd) && GetClientRect(targetWnd, &origClient) != FALSE &&
         (origClient.right - origClient.left) > 0 && (origClient.bottom - origClient.top) > 0);
    if (borderlessOn && targetWnd && IsWindow(targetWnd)) {
        applyBorderlessWindow(targetWnd, true);
    }

    HRESULT hr = D3DERR_INVALIDCALL;
    bool usedWindowed = (pPP == nullptr || pPP->Windowed != FALSE);
    if (borderlessOn && pPP && !pPP->Windowed) {
        D3DPRESENT_PARAMETERS modPP = *pPP;
        modPP.Windowed = TRUE;
        modPP.FullScreen_RefreshRateInHz = 0;
        D3DDISPLAYMODE dm{};
        if (self && SUCCEEDED(self->GetAdapterDisplayMode(adapter, &dm))) {
            modPP.BackBufferFormat = dm.Format;
        }
        sanitizeWindowedMultiSample(self, adapter, devType, modPP);
        hr = origFn(self, adapter, devType, hFocusWnd, behaviorFlags, &modPP, ppDevice);
        if (FAILED(hr)) {
            if (g_logFn) {
                g_logFn("borderless: CreateDevice windowed rewrite failed (hr=0x%08lX); retrying verbatim",
                        static_cast<unsigned long>(hr));
            }
            hr = origFn(self, adapter, devType, hFocusWnd, behaviorFlags, pPP, ppDevice);
            usedWindowed = false;
            if (SUCCEEDED(hr)) {
                g_borderlessEnabled.store(false, std::memory_order_release);
                setBorderlessMode(false);
            }
        } else {
            writeBackResolvedPresentDims(pPP, modPP);
            usedWindowed = true;
            g_borderlessForcedWindowed.fetch_add(1, std::memory_order_relaxed);
        }
    } else if (borderlessOn && pPP && pPP->Windowed &&
               pPP->BackBufferWidth == 0 && pPP->BackBufferHeight == 0) {
        // Prefer RendDX9Base::modeWidth/modeHeight (+0xA4/+0xA6) over GetClientRect because
        // hookWndProc may have already resized the window to the full monitor before CreateDevice.
        UINT reqW = 0;
        UINT reqH = 0;
        if (!readEngineRequestedModeSize(reqW, reqH) && haveOrigClient) {
            reqW = static_cast<UINT>(origClient.right - origClient.left);
            reqH = static_cast<UINT>(origClient.bottom - origClient.top);
        }
        if (reqW > 0 && reqH > 0) {
            D3DPRESENT_PARAMETERS modPP = *pPP;
            modPP.BackBufferWidth = reqW;
            modPP.BackBufferHeight = reqH;
            hr = origFn(self, adapter, devType, hFocusWnd, behaviorFlags, &modPP, ppDevice);
            if (FAILED(hr)) {
                hr = origFn(self, adapter, devType, hFocusWnd, behaviorFlags, pPP, ppDevice);
            } else {
                writeBackResolvedPresentDims(pPP, modPP);
                g_borderlessWindowedW.store(reqW, std::memory_order_release);
                g_borderlessWindowedH.store(reqH, std::memory_order_release);
            }
        } else {
            hr = origFn(self, adapter, devType, hFocusWnd, behaviorFlags, pPP, ppDevice);
        }
    } else {
        hr = origFn(self, adapter, devType, hFocusWnd, behaviorFlags, pPP, ppDevice);
    }

    if (SUCCEEDED(hr)) {
        const bool stillBorderless = g_borderlessEnabled.load(std::memory_order_acquire);
        if (stillBorderless && usedWindowed && targetWnd && IsWindow(targetWnd)) {
            applyBorderlessWindow(targetWnd, true);
            reportLoaderDisplayMode("Borderless");
        } else {
            reportLoaderDisplayMode(usedWindowed ? "Windowed" : "Fullscreen");
        }
        if (stillBorderless && usedWindowed && ppDevice && *ppDevice) {
            hookDeviceResetVtbl(*ppDevice);
        }
    }
    return hr;
}

void resetShadowState() {
    for (uint32_t i = 0; i < kMaxSamplerStages; ++i) {
        g_wantMin[i]     = D3DTEXF_POINT;
        g_wantMip[i]     = D3DTEXF_NONE;
        g_wantAddrU[i]   = D3DTADDRESS_WRAP;
        g_wantAddrV[i]   = D3DTADDRESS_WRAP;
        g_hwMaxAniso[i]  = 0xFFFFFFFFu;
        g_hwMinFilter[i] = 0xFFFFFFFFu;
    }
    g_rsZWrite = true;
    g_rsAlphaTest = false;
    g_rsAlphaBlend = false;
    g_rsAlphaRef = 0;
    g_rsColorWrite = 0x0Fu;
    g_engineAtoc = false;
    g_injectedAtoc = false;
}

bool shouldPromoteLinearToAniso(uint32_t stage) {
    // Only promote trilinear (MIN=LINEAR && MIP=LINEAR) world samplers that are not
    // CLAMP+CLAMP. Shadow maps (SampleShadowMap / SampleShadowOccluderMap in RaCommon.fxh
    // and BundledMesh.fx), LUTs, hemimaps, and 2D screen overlays use CLAMP+CLAMP + LINEAR;
    // tiled world textures (RaShaderLeaf, RaShaderTrunkOG, SkinnedMesh, BundledMesh diffuse,
    // StaticMesh, Terrain detail, Roads) use WRAP, while RaShaderBM/Terrain/STM/Road on High
    // already pass MINFILTER=ANISOTROPIC explicitly.
    return g_wantMin[stage] == D3DTEXF_LINEAR &&
           g_wantMip[stage] == D3DTEXF_LINEAR &&
           !(g_wantAddrU[stage] == D3DTADDRESS_CLAMP && g_wantAddrV[stage] == D3DTADDRESS_CLAMP);
}

bool isWorldAfStage(uint32_t stage) {
    if (g_wantAddrU[stage] == D3DTADDRESS_CLAMP && g_wantAddrV[stage] == D3DTADDRESS_CLAMP) {
        return false;
    }
    return g_wantMin[stage] == D3DTEXF_ANISOTROPIC ||
           (g_wantMin[stage] == D3DTEXF_LINEAR && g_wantMip[stage] == D3DTEXF_LINEAR);
}

void syncLodBiasForStage(IDirect3DDevice9* dev, uint32_t stage) {
    if (!g_hasLodBias || !dev) return;
    const uint32_t desired = isWorldAfStage(stage) ? g_lodBiasDword : 0u;
    dev->SetSamplerState(stage, D3DSAMP_MIPMAPLODBIAS, desired);
    if (desired != 0u) {
        ++g_lodBiasWrites;
    }
}

inline void setMaxAnisoCached(IDirect3DDevice9* dev, uint32_t stage, uint32_t val) {
    if (stage < kMaxSamplerStages && g_hwMaxAniso[stage] == val) return;
    dev->SetSamplerState(stage, D3DSAMP_MAXANISOTROPY, val);
    if (stage < kMaxSamplerStages) g_hwMaxAniso[stage] = val;
    ++g_anisoWrites;
}

inline void setMinFilterCached(IDirect3DDevice9* dev, uint32_t stage, uint32_t val) {
    if (stage < kMaxSamplerStages && g_hwMinFilter[stage] == val) return;
    dev->SetSamplerState(stage, D3DSAMP_MINFILTER, val);
    if (stage < kMaxSamplerStages) g_hwMinFilter[stage] = val;
}

void __fastcall hookStateMgrOnResetDevice(void* self, void* /*edx*/) {
    resetShadowState();
    ++g_deviceResets;
    if (g_origOnResetDevice) {
        g_origOnResetDevice(self);
    }
}

bool __fastcall hookIsAtocAdaptiveTessY(void* gpuInfo, void* /*edx*/) {
    // Retail RendDX9.dll checks CheckDeviceFormat('ATOC') first (which succeeds on modern
    // AMD, Intel, and DXVK GPUs, setting g_atocRS = D3DRS_ADAPTIVETESS_Y = 0xB5), but then
    // EffectManager (0x10023D29 & 0x10034158) calls isNVIDIA() instead of checking g_atocRS.
    // On AMD/Intel GPUs this emits `#define Alpha2Mask PointSize` with value 'ATOC', breaking
    // shader ATOC. Return true whenever RendDX9 actually selected D3DRS_ADAPTIVETESS_Y.
    if (g_rendBase) {
        const uint32_t atocRs = *reinterpret_cast<const uint32_t*>(
            g_rendBase + proffsets::renddx9::kGlobal_AtocRenderState);
        if (atocRs == D3DRS_ADAPTIVETESS_Y) {
            ++g_atocVendorFixes;
            return true;
        }
    }
    return g_origIsNvidia ? g_origIsNvidia(gpuInfo) : false;
}

void __fastcall hookRenderStateIssue(void* rsBlock, void* /*edx*/, uint32_t state, uint32_t value) {
    if (!g_origRenderStateIssue) return;
    g_origRenderStateIssue(rsBlock, state, value);

    if (!g_msaaAtocRequested || !g_rendBase) return;

    const uint32_t atocRs = *reinterpret_cast<const uint32_t*>(
        g_rendBase + proffsets::renddx9::kGlobal_AtocRenderState);
    if (atocRs == 0) return;

    const uint32_t atocEnable = *reinterpret_cast<const uint32_t*>(
        g_rendBase + proffsets::renddx9::kGlobal_AtocEnableVal);
    const uint32_t atocDisable = *reinterpret_cast<const uint32_t*>(
        g_rendBase + proffsets::renddx9::kGlobal_AtocDisableVal);

    if (state == atocRs) {
        g_engineAtoc = (value == atocEnable && atocEnable != atocDisable);
        g_injectedAtoc = false;
        return;
    }

    switch (state) {
        case D3DRS_ZWRITEENABLE:     g_rsZWrite = (value != 0); break;
        case D3DRS_ALPHATESTENABLE:  g_rsAlphaTest = (value != 0); break;
        case D3DRS_ALPHAREF:         g_rsAlphaRef = value; break;
        case D3DRS_ALPHABLENDENABLE: g_rsAlphaBlend = (value != 0); break;
        case D3DRS_COLORWRITEENABLE: g_rsColorWrite = value; break;
        default: return;
    }

    // Enable hardware Alpha-to-Coverage on opaque alpha-tested world cutouts
    // (StaticMesh / BundledMesh chain-link fences, barbed wire, camo nets, grates)
    // when MSAA is active. Strictly excludes:
    //  - shadow map passes (ColorWriteEnable == 0 or AlphaRef == 0)
    //  - transparent/blended passes (smoke, glass, water, decals, pointlight: AlphaBlendEnable == 1)
    //  - 2D UI/HUD (ZWriteEnable == 0 or AlphaBlendEnable == 1)
    //  - OverGrowth / Undergrowth where the engine already manages ATOC (g_engineAtoc == true)
    const bool wantInject = !g_engineAtoc &&
                            g_rsAlphaTest &&
                            !g_rsAlphaBlend &&
                            g_rsZWrite &&
                            (g_rsColorWrite != 0u) &&
                            (g_rsAlphaRef >= 16u);

    if (wantInject == g_injectedAtoc) return;

    if (wantInject) {
        if (!g_rendererBasePtr || !*g_rendererBasePtr || !g_isMsaaActiveFn) return;
        auto* rendBaseObj = static_cast<uint8_t*>(*g_rendererBasePtr);
        const bool supportsAtoc = (*reinterpret_cast<const uint8_t*>(
            rendBaseObj + proffsets::renddx9::kRendBase_SupportsAtocOff) != 0);
        if (!supportsAtoc || !g_isMsaaActiveFn(rendBaseObj) || atocEnable == atocDisable) {
            return;
        }
        g_injectedAtoc = true;
        g_origRenderStateIssue(rsBlock, atocRs, atocEnable);
        g_atocCutoutEnables.fetch_add(1, std::memory_order_relaxed);
        if (g_logFn && !g_loggedAtocActive) {
            g_loggedAtocActive = true;
            g_logFn("msaa_atoc: active for world cutouts (rs=0x%X enable=0x%X disable=0x%X)",
                    atocRs, atocEnable, atocDisable);
        }
    } else {
        g_injectedAtoc = false;
        g_origRenderStateIssue(rsBlock, atocRs, atocDisable);
    }
}

void ensureDeviceCaps(IDirect3DDevice9* dev) {
    if (dev == g_probedDevice) return;
    g_probedDevice = dev;
    resetShadowState();

    g_effectiveAniso = 0;
    if (!dev || g_requestedAniso < 2) return;

    D3DCAPS9 caps{};
    if (SUCCEEDED(dev->GetDeviceCaps(&caps))) {
        const bool canMinAniso = (caps.TextureFilterCaps & D3DPTFILTERCAPS_MINFANISOTROPIC) != 0;
        if (canMinAniso && caps.MaxAnisotropy >= 2) {
            g_effectiveAniso = std::min<uint32_t>(g_requestedAniso, caps.MaxAnisotropy);
        }
    }
    if (g_logFn) {
        g_logFn("anisotropy: device=%p requested=%ux effective=%ux",
                dev, g_requestedAniso, g_effectiveAniso);
    }
}

// ---------------------------------------------------------------------------
// StateManager::samplerIssue (RendDX9.dll 0x10027B70)
//   Retail EffectManager/ShaderManager hard-cap StaticMesh & Terrain to 2x AF
//   and BundledMesh & Road to 4x AF even on High Texture Filtering.
//   Upgrading here lifts those caps to 16x and promotes trilinear world samplers
//   (MINFILTER=LINEAR && MIPFILTER=LINEAR) to ANISOTROPIC without recompiling
//   shaders or touching 2D HUD / shadow / post-process samplers (MIP=NONE/POINT).
// ---------------------------------------------------------------------------
void __fastcall hookSamplerIssue(void* samplerBlock, void* /*edx*/, uint32_t type, uint32_t value) {
    if (!g_rendererBasePtr || !*g_rendererBasePtr || !samplerBlock) return;
    auto* rendBaseObj = static_cast<uint8_t*>(*g_rendererBasePtr);
    auto* dev = *reinterpret_cast<IDirect3DDevice9**>(rendBaseObj + 0x0C);
    if (!dev) return;

    const uint32_t stage = *reinterpret_cast<const uint32_t*>(
        static_cast<const uint8_t*>(samplerBlock) + 0x128);

    ensureDeviceCaps(dev);
    const uint32_t effAniso = g_effectiveAniso;
    if (effAniso < 2 || stage >= kMaxSamplerStages) {
        dev->SetSamplerState(stage, static_cast<D3DSAMPLERSTATETYPE>(type), value);
        if (stage < kMaxSamplerStages) {
            if (type == D3DSAMP_MAXANISOTROPY) g_hwMaxAniso[stage] = value;
            else if (type == D3DSAMP_MINFILTER) g_hwMinFilter[stage] = value;
        }
        return;
    }

    // Hardware-state shadow cache for MAXANISOTROPY/MINFILTER is invalidated in
    // resetShadowState() on both StateManager::onResetDevice() (which covers
    // IDirect3DDevice9::Reset() on the same device pointer) and dev != g_probedDevice.
    if (type == D3DSAMP_MAXANISOTROPY) {
        if (value < effAniso) {
            ++g_anisoClampsLifted;
        }
        setMaxAnisoCached(dev, stage, effAniso);
        return;
    }

    if (type == D3DSAMP_MIPMAPLODBIAS) {
        if (g_hasLodBias && isWorldAfStage(stage)) {
            dev->SetSamplerState(stage, D3DSAMP_MIPMAPLODBIAS, g_lodBiasDword);
            ++g_lodBiasWrites;
            return;
        }
        dev->SetSamplerState(stage, D3DSAMP_MIPMAPLODBIAS, value);
        return;
    }

    if (type == D3DSAMP_MINFILTER) {
        g_wantMin[stage] = value;
        uint32_t outMin = value;
        if (shouldPromoteLinearToAniso(stage)) {
            outMin = D3DTEXF_ANISOTROPIC;
            ++g_trilinearUpgrades;
        }
        if (outMin == D3DTEXF_ANISOTROPIC) {
            setMaxAnisoCached(dev, stage, effAniso);
        }
        setMinFilterCached(dev, stage, outMin);
        syncLodBiasForStage(dev, stage);
        return;
    }

    if (type == D3DSAMP_MIPFILTER) {
        g_wantMip[stage] = value;
        dev->SetSamplerState(stage, D3DSAMP_MIPFILTER, value);
        if (g_wantMin[stage] == D3DTEXF_LINEAR) {
            const uint32_t desiredMin = shouldPromoteLinearToAniso(stage)
                                            ? D3DTEXF_ANISOTROPIC
                                            : D3DTEXF_LINEAR;
            if (desiredMin == D3DTEXF_ANISOTROPIC) {
                setMaxAnisoCached(dev, stage, effAniso);
                ++g_trilinearUpgrades;
            }
            setMinFilterCached(dev, stage, desiredMin);
        }
        syncLodBiasForStage(dev, stage);
        return;
    }

    if (type == D3DSAMP_ADDRESSU || type == D3DSAMP_ADDRESSV) {
        if (type == D3DSAMP_ADDRESSU) {
            g_wantAddrU[stage] = value;
        } else {
            g_wantAddrV[stage] = value;
        }
        dev->SetSamplerState(stage, static_cast<D3DSAMPLERSTATETYPE>(type), value);
        if (g_wantMin[stage] == D3DTEXF_LINEAR && g_wantMip[stage] == D3DTEXF_LINEAR) {
            const uint32_t desiredMin = shouldPromoteLinearToAniso(stage)
                                            ? D3DTEXF_ANISOTROPIC
                                            : D3DTEXF_LINEAR;
            if (desiredMin == D3DTEXF_ANISOTROPIC) {
                setMaxAnisoCached(dev, stage, effAniso);
            }
            setMinFilterCached(dev, stage, desiredMin);
        }
        syncLodBiasForStage(dev, stage);
        return;
    }

    dev->SetSamplerState(stage, static_cast<D3DSAMPLERSTATETYPE>(type), value);
}

// ---------------------------------------------------------------------------
// LightManager::createShadowResourcesBody (RendDX9.dll 0x100F2AB0)
//   Retail PR defaults to 1024x1024 shadow maps (256px point/spot tiles) and
//   hard-clamps requested sizes to <= 2048 at 0x100F2AE9 / 0x100F2AF2.
//   PR's PCF shadow sampling (RDepth_GetShadowFactor in RealityDepth.fxh) uses
//   fwidth(ShadowCoords.xy), so scaling shadowMapSize to 2048/4096 sharpens
//   all dynamic sun/occluder/point/spot shadows with zero shader edits.
// ---------------------------------------------------------------------------
int selectClampedShadowSize(IDirect3DDevice9* dev, int requested) {
    uint32_t maxTex = 2048;
    if (dev) {
        D3DCAPS9 caps{};
        if (SUCCEEDED(dev->GetDeviceCaps(&caps))) {
            maxTex = std::min<uint32_t>(caps.MaxTextureWidth, caps.MaxTextureHeight);
        }
    }
    int clamped = std::min<int>(requested, static_cast<int>(maxTex));
    if (clamped >= 4096) return 4096;
    if (clamped >= 2048) return 2048;
    return 1024;
}

bool __fastcall hookCreateShadowResources(void* self, void* /*edx*/) {
    if (!g_origCreateShadowRes) return false;
    if (!self || g_requestedShadowSize <= 0) {
        return g_origCreateShadowRes(self);
    }

    auto* lm = static_cast<uint8_t*>(self);
    auto* dev = *reinterpret_cast<IDirect3DDevice9**>(lm + proffsets::renddx9::kLightMgr_DeviceOff);
    int& sizeField = *reinterpret_cast<int*>(lm + proffsets::renddx9::kLightMgr_ShadowMapSizeOff);
    int& tileField = *reinterpret_cast<int*>(lm + proffsets::renddx9::kLightMgr_ShadowTileSizeOff);

    const int target = selectClampedShadowSize(dev, g_requestedShadowSize);
    sizeField = target;
    tileField = target / 4; // preserves stock 4x4 (16-tile) point/spot atlas layout

    bool ok = g_origCreateShadowRes(self);
    if (!ok && target > 1024) {
        if (g_logFn) {
            g_logFn("shadows: allocation at %dx%d failed; falling back to 1024x1024", target, target);
        }
        sizeField = 1024;
        tileField = 256;
        ok = g_origCreateShadowRes(self);
    }

    g_shadowResCreates.fetch_add(1, std::memory_order_relaxed);
    if (ok) {
        g_effectiveShadowSize = sizeField;
        const uint32_t mode = *reinterpret_cast<const uint32_t*>(lm + proffsets::renddx9::kLightMgr_ShadowMapModeOff);
        if (g_logFn && g_loggedShadowRes != sizeField) {
            g_loggedShadowRes = sizeField;
            g_logFn("shadows: resources active size=%dx%d tile=%d mode=%u (requested=%d)",
                    sizeField, sizeField, tileField, mode, g_requestedShadowSize);
        }
    }
    return ok;
}

// ---------------------------------------------------------------------------
// World-space texel-grid snapped orthographic sun shadow projection
//   Replaces the single call to calculateDirectionalShadowMatrix (0x101628A0)
//   at RendDX9.dll 0x10165666 inside renderDirectionalShadowMaps.
//   Retail TSM + moving-caster cropMatrix rotates/warps/rescales the shadow
//   frustum every frame, causing crawling/shimmering edges on movement, turns,
//   and moving casters. Computing a deterministic world-space light basis from
//   sunDir alone + minimal bounding sphere of cameraFrustum (radius quantized
//   to 0.25m) and snapping light-space center to exact 2*R/N texel increments
//   in 64-bit double locks every static shadow texel in world space while
//   preserving retail linear depth (matrices[1]/matrices[4]) and bias.
// ---------------------------------------------------------------------------
void __cdecl hookCalcDirShadowMat() {
    auto fallback = []() {
        g_shadowSnapFallbacks.fetch_add(1, std::memory_order_relaxed);
        if (g_origCalcDirMat) g_origCalcDirMat();
    };

    if (!g_rendBase) {
        fallback();
        return;
    }

    auto** lmPtr = reinterpret_cast<uint8_t**>(g_rendBase + proffsets::renddx9::kGlobal_LightManager);
    uint8_t* lm = lmPtr ? *lmPtr : nullptr;
    if (!lm) {
        fallback();
        return;
    }

    const int shadowSize = *reinterpret_cast<const int*>(lm + proffsets::renddx9::kLightMgr_ShadowMapSizeOff);
    if (shadowSize < 64) {
        fallback();
        return;
    }

    const auto* sunDir = reinterpret_cast<const float*>(g_rendBase + proffsets::renddx9::kGlobal_TsmSunDir);
    double Fx = static_cast<double>(sunDir[0]);
    double Fy = static_cast<double>(sunDir[1]);
    double Fz = static_cast<double>(sunDir[2]);
    const double fLen = std::sqrt(Fx * Fx + Fy * Fy + Fz * Fz);
    if (!std::isfinite(fLen) || fLen < 1e-6) {
        fallback();
        return;
    }
    Fx /= fLen;
    Fy /= fLen;
    Fz /= fLen;

    // LH orthonormal basis matching D3DXMatrixLookAtLH handedness (det = +1)
    double upX = 0.0, upY = 1.0, upZ = 0.0;
    if (std::fabs(Fy) > 0.99) {
        upX = 1.0;
        upY = 0.0;
        upZ = 0.0;
    }
    double Rx = upY * Fz - upZ * Fy;
    double Ry = upZ * Fx - upX * Fz;
    double Rz = upX * Fy - upY * Fx;
    const double rLen = std::sqrt(Rx * Rx + Ry * Ry + Rz * Rz);
    if (!std::isfinite(rLen) || rLen < 1e-6) {
        fallback();
        return;
    }
    Rx /= rLen;
    Ry /= rLen;
    Rz /= rLen;

    const double Ux = Fy * Rz - Fz * Ry;
    const double Uy = Fz * Rx - Fx * Rz;
    const double Uz = Fx * Ry - Fy * Rx;

    // Camera shadow frustum (farDist already clamped to lm->shadowDistance)
    const uint8_t* frustum = lm + proffsets::renddx9::kLightMgr_CameraFrustumOff;
    const auto* camMat = reinterpret_cast<const float*>(frustum + 0x174);
    const float fovY = *reinterpret_cast<const float*>(frustum + 0x1CC);
    const float invAspect = *reinterpret_cast<const float*>(frustum + 0x1D0);
    const float nearDist = *reinterpret_cast<const float*>(frustum + 0x1DC);
    const float farDist = *reinterpret_cast<const float*>(frustum + 0x1E0);

    if (!std::isfinite(fovY) || !std::isfinite(invAspect) ||
        !std::isfinite(nearDist) || !std::isfinite(farDist) ||
        fovY <= 0.01f || fovY >= 3.05f ||
        invAspect <= 0.1f || invAspect >= 4.0f ||
        farDist <= nearDist || farDist < 0.5f || farDist > 20000.0f) {
        fallback();
        return;
    }

    double fwdX = static_cast<double>(camMat[8]);
    double fwdY = static_cast<double>(camMat[9]);
    double fwdZ = static_cast<double>(camMat[10]);
    const double fwdLen = std::sqrt(fwdX * fwdX + fwdY * fwdY + fwdZ * fwdZ);
    if (!std::isfinite(fwdLen) || fwdLen < 1e-6) {
        fallback();
        return;
    }
    fwdX /= fwdLen;
    fwdY /= fwdLen;
    fwdZ /= fwdLen;

    const double camX = static_cast<double>(camMat[12]);
    const double camY = static_cast<double>(camMat[13]);
    const double camZ = static_cast<double>(camMat[14]);
    if (!std::isfinite(camX) || !std::isfinite(camY) || !std::isfinite(camZ)) {
        fallback();
        return;
    }

    // Minimal bounding sphere of the LH perspective frustum (invariant under rotation)
    const double aspect = 1.0 / static_cast<double>(invAspect);
    const double tanY = std::tan(static_cast<double>(fovY) * 0.5);
    const double tanX = tanY * aspect;
    const double k2 = tanX * tanX + tanY * tanY;
    const double nD = static_cast<double>(nearDist);
    const double fD = static_cast<double>(farDist);

    double centerDist = 0.5 * (fD + nD) * (1.0 + k2);
    double radius = 0.0;
    if (centerDist >= fD) {
        centerDist = fD;
        radius = fD * std::sqrt(k2);
    } else {
        const double df = fD - centerDist;
        radius = std::sqrt(df * df + fD * fD * k2);
    }
    // Pad slightly for the 3px inset scissor border, then quantize upward to 0.25m steps
    const double nPix = static_cast<double>(shadowSize);
    if (nPix > 16.0) {
        radius *= nPix / (nPix - 6.0);
    }
    radius = std::ceil(radius * 4.0) * 0.25;
    if (!std::isfinite(radius) || radius < 1.0) {
        fallback();
        return;
    }

    const double cxW = camX + fwdX * centerDist;
    const double cyW = camY + fwdY * centerDist;
    const double czW = camZ + fwdZ * centerDist;

    const double lxRaw = cxW * Rx + cyW * Ry + czW * Rz;
    const double lyRaw = cxW * Ux + cyW * Uy + czW * Uz;
    const double lzRaw = cxW * Fx + cyW * Fy + czW * Fz;

    const double texelWorld = (2.0 * radius) / nPix;
    const double lx = std::floor(lxRaw / texelWorld + 0.5) * texelWorld;
    const double ly = std::floor(lyRaw / texelWorld + 0.5) * texelWorld;

    const double invR = 1.0 / radius;
    const double depthSpan = std::max(radius * 4.0, 500.0);
    const double invZ = 1.0 / depthSpan;

    auto* out = reinterpret_cast<float*>(g_rendBase + proffsets::renddx9::kGlobal_TsmShadowMatrix);
    out[0]  = static_cast<float>(Rx * invR);
    out[1]  = static_cast<float>(Ux * invR);
    out[2]  = static_cast<float>(Fx * invZ);
    out[3]  = 0.0f;

    out[4]  = static_cast<float>(Ry * invR);
    out[5]  = static_cast<float>(Uy * invR);
    out[6]  = static_cast<float>(Fy * invZ);
    out[7]  = 0.0f;

    out[8]  = static_cast<float>(Rz * invR);
    out[9]  = static_cast<float>(Uz * invR);
    out[10] = static_cast<float>(Fz * invZ);
    out[11] = 0.0f;

    out[12] = static_cast<float>(-lx * invR);
    out[13] = static_cast<float>(-ly * invR);
    out[14] = static_cast<float>(-lzRaw * invZ + 0.5);
    out[15] = 1.0f;

    g_shadowSnapFrames.fetch_add(1, std::memory_order_relaxed);
    if (g_logFn && !g_loggedShadowSnap) {
        g_loggedShadowSnap = true;
        g_logFn("shadows: stabilized ortho active size=%dx%d shadowDist=%.1fm fov=%.1fdeg aspect=%.2f radius=%.2fm texel=%.2fcm",
                shadowSize, shadowSize, fD, static_cast<double>(fovY) * (180.0 / 3.14159265358979323846),
                aspect, radius, texelWorld * 100.0);
    }
}

void installShadowQol(uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    if (cfg.shadowMapSize > 0) {
        g_requestedShadowSize = cfg.shadowMapSize;

        // 1) Lift the hardcoded 2048px clamp in createShadowResourcesBody (0x100F2AE9 & 0x100F2AF2) to 4096px
        if (cfg.shadowMapSize > 2048) {
            static const uint8_t kCap1Expected[5] = { 0x3D, 0x00, 0x08, 0x00, 0x00 }; // cmp eax, 0x800
            static const uint8_t kCap2Expected[5] = { 0xBF, 0x00, 0x08, 0x00, 0x00 }; // mov edi, 0x800
            static const uint8_t kCap1Patched[5]  = { 0x3D, 0x00, 0x10, 0x00, 0x00 }; // cmp eax, 0x1000
            static const uint8_t kCap2Patched[5]  = { 0xBF, 0x00, 0x10, 0x00, 0x00 }; // mov edi, 0x1000
            void* cap1 = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kPatch_LightMgr_ShadowCap1);
            void* cap2 = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kPatch_LightMgr_ShadowCap2);
            if (verifyBytes(cap1, kCap1Expected, sizeof(kCap1Expected)) &&
                verifyBytes(cap2, kCap2Expected, sizeof(kCap2Expected))) {
                writeBytes(cap1, kCap1Patched, sizeof(kCap1Patched));
                writeBytes(cap2, kCap2Patched, sizeof(kCap2Patched));
            } else {
                if (logFn) logFn("shadows: 2048px clamp bytes mismatch; capping requested size to 2048");
                g_requestedShadowSize = 2048;
            }
        }

        // 2) Detour LightManager::createShadowResourcesBody (0x100F2AB0)
        //    55 8b ec 83 ec 08 56 8b f1 (9 bytes)
        static const uint8_t kCreatePrologue[9] = {
            0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08, 0x56, 0x8B, 0xF1
        };
        void* createTarget = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_LightMgr_CreateShadowRes);
        void* tramp = installDetour(createTarget,
                                    reinterpret_cast<const void*>(&hookCreateShadowResources),
                                    kCreatePrologue, sizeof(kCreatePrologue),
                                    reinterpret_cast<void**>(&g_origCreateShadowRes));
        if (tramp) {
            if (logFn) {
                logFn("shadows: installed resolution override (%dpx) at %p", g_requestedShadowSize, createTarget);
            }
        } else if (logFn) {
            logFn("shadows: failed to hook createShadowResourcesBody at %p", createTarget);
        }
    }

    if (cfg.shadowStabilize) {
        // Verify call site at 0x10165666: E8 35 D2 FF FF (call 0x101628A0)
        static const uint8_t kCallExpected[5] = { 0xE8, 0x35, 0xD2, 0xFF, 0xFF };
        void* callSite = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kCallSite_LightMgr_CalcDirMat);
        g_origCalcDirMat = reinterpret_cast<CalcDirShadowMatFn>(rendBase + proffsets::renddx9::kFn_LightMgr_CalcDirMat);
        if (!verifyBytes(callSite, kCallExpected, sizeof(kCallExpected))) {
            if (logFn) logFn("shadows: CalcDirMat call site mismatch at %p", callSite);
        } else if (!patchCall(callSite, reinterpret_cast<const void*>(&hookCalcDirShadowMat))) {
            if (logFn) logFn("shadows: failed to patch CalcDirMat call at %p", callSite);
        } else {
            g_shadowStabilizeActive = true;
            if (logFn) logFn("shadows: installed texel-grid sun shadow stabilization at %p", callSite);
        }
    }
}

} // namespace

void installGraphicsQol(uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    g_logFn = logFn;
    g_rendBase = rendBase;
    g_borderlessEnabled.store(cfg.borderless, std::memory_order_release);
    if (!rendBase) return;

    g_rendererBasePtr = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_RendererBase);
    g_isMsaaActiveFn = reinterpret_cast<IsMsaaActiveFn>(rendBase + proffsets::renddx9::kFn_RendBase_IsMultisampleActive);
    resetShadowState();

    const bool needStateResetHook = (cfg.anisotropy >= 2) || cfg.msaaAtoc;
    if (needStateResetHook) {
        // StateManager::onResetDevice (0x10026C20): 55 8b ec 83 ec 08 53 56 8b f1 (10 bytes)
        static const uint8_t kResetPrologue[10] = {
            0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08, 0x53, 0x56, 0x8B, 0xF1
        };
        void* resetTarget = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_StateMgr_OnResetDevice);
        void* tramp = installDetour(resetTarget,
                                    reinterpret_cast<const void*>(&hookStateMgrOnResetDevice),
                                    kResetPrologue, sizeof(kResetPrologue),
                                    reinterpret_cast<void**>(&g_origOnResetDevice));
        if (!tramp && logFn) {
            logFn("graphics: StateManager::onResetDevice prologue mismatch at %p", resetTarget);
        }
    }

    if (cfg.anisotropy >= 2) {
        g_requestedAniso = static_cast<uint32_t>(std::clamp(cfg.anisotropy, 2, 16));
        g_anisoLodBias = std::clamp(cfg.anisoLodBias, -1.0f, 0.0f);
        g_hasLodBias = (g_anisoLodBias < -0.001f);
        std::memcpy(&g_lodBiasDword, &g_anisoLodBias, sizeof(g_lodBiasDword));

        // Verify 10027b70: 55 8b ec a1 <rendBase+0x23b970> 8b 89 28 01 00 00
        const uint32_t expectedBaseGlobal = static_cast<uint32_t>(rendBase + proffsets::renddx9::kGlobal_RendererBase);
        uint8_t kExpected[14] = {
            0x55, 0x8B, 0xEC, 0xA1, 0, 0, 0, 0, 0x8B, 0x89, 0x28, 0x01, 0x00, 0x00
        };
        std::memcpy(kExpected + 4, &expectedBaseGlobal, 4);

        void* target = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_StateMgr_SamplerIssue);
        if (!verifyBytes(target, kExpected, sizeof(kExpected))) {
            if (logFn) logFn("anisotropy: prologue mismatch at %p", target);
        } else if (!patchJump(target, reinterpret_cast<const void*>(&hookSamplerIssue), 8)) {
            if (logFn) logFn("anisotropy: failed to patch %p", target);
        } else if (logFn) {
            logFn("anisotropy: installed %ux sampler override at %p (lod_bias=%.2f reset_hook=%d)",
                  g_requestedAniso, target, g_anisoLodBias, g_origOnResetDevice ? 1 : 0);
        }
    }

    if (cfg.msaaAtoc) {
        g_msaaAtocRequested = true;
        g_origIsNvidia = reinterpret_cast<IsNvidiaFn>(rendBase + proffsets::renddx9::kFn_GpuInfo_IsNvidia);

        // 1) Fix AMD/Intel ATOC shader-macro vendor mismatch at 0x10023D29 & 0x10034158
        static const uint8_t kVendorCall1[5] = { 0xE8, 0x92, 0xD4, 0xFD, 0xFF };
        static const uint8_t kVendorCall2[5] = { 0xE8, 0x63, 0xD0, 0xFC, 0xFF };
        void* vc1 = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kCallSite_AtocVendorCheck1);
        void* vc2 = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kCallSite_AtocVendorCheck2);
        bool vc1Ok = verifyBytes(vc1, kVendorCall1, sizeof(kVendorCall1)) &&
                     patchCall(vc1, reinterpret_cast<const void*>(&hookIsAtocAdaptiveTessY));
        bool vc2Ok = verifyBytes(vc2, kVendorCall2, sizeof(kVendorCall2)) &&
                     patchCall(vc2, reinterpret_cast<const void*>(&hookIsAtocAdaptiveTessY));

        // 2) Detour StateManager::renderStateIssue (0x10027A40): 55 8b ec 53 57 8b 7d 08 (8 bytes)
        static const uint8_t kRsPrologue[8] = {
            0x55, 0x8B, 0xEC, 0x53, 0x57, 0x8B, 0x7D, 0x08
        };
        void* rsTarget = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_StateMgr_RenderStateIssue);
        void* rsTramp = installDetour(rsTarget,
                                      reinterpret_cast<const void*>(&hookRenderStateIssue),
                                      kRsPrologue, sizeof(kRsPrologue),
                                      reinterpret_cast<void**>(&g_origRenderStateIssue));
        if (logFn) {
            logFn("msaa_atoc: installed (vendor_fix=%d/%d cutout_hook=%d)",
                  vc1Ok ? 1 : 0, vc2Ok ? 1 : 0, rsTramp ? 1 : 0);
        }
    }

    installShadowQol(rendBase, cfg, logFn);
}

void onDirect3DCreate9(void* d3d9Ptr) {
    if (!g_borderlessEnabled.load(std::memory_order_acquire) || !d3d9Ptr) return;
    void** vtbl = *reinterpret_cast<void***>(d3d9Ptr);
    if (!vtbl) return;

    AcquireSRWLockExclusive(&g_borderlessVtblLock);
    bool exists = false;
    for (size_t i = 0; i < g_d3d9VtblHookCount; ++i) {
        if (g_d3d9VtblHooks[i].vtbl == vtbl) {
            exists = true;
            break;
        }
    }
    if (!exists && g_d3d9VtblHookCount < kMaxBorderlessVtbls) {
        void** slot = &vtbl[16];
        void* cur = *slot;
        if (cur != reinterpret_cast<void*>(&hookD3D9CreateDevice)) {
            DWORD oldProt = 0;
            if (VirtualProtect(slot, sizeof(void*), PAGE_EXECUTE_READWRITE, &oldProt)) {
                g_d3d9VtblHooks[g_d3d9VtblHookCount++] = {vtbl, cur};
                *slot = reinterpret_cast<void*>(&hookD3D9CreateDevice);
                DWORD dummy = 0;
                VirtualProtect(slot, sizeof(void*), oldProt, &dummy);
                if (g_logFn) {
                    g_logFn("borderless: hooked IDirect3D9::CreateDevice vtbl=%p orig=%p (slot=%zu)",
                            vtbl, cur, g_d3d9VtblHookCount - 1);
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&g_borderlessVtblLock);
}

void logGraphicsQolStats(LogFn logFn) {
    if (!logFn) return;
    if (g_borderlessEnabled.load(std::memory_order_acquire) ||
        g_borderlessCreateCalls.load(std::memory_order_relaxed) > 0) {
        logFn("borderless(on=%d create=%llu forcedWin=%llu resets=%llu)",
              g_borderlessEnabled.load(std::memory_order_acquire) ? 1 : 0,
              static_cast<unsigned long long>(g_borderlessCreateCalls.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_borderlessForcedWindowed.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_borderlessResetCalls.load(std::memory_order_relaxed)));
    }
    if (g_requestedAniso >= 2 || g_msaaAtocRequested) {
        logFn("graphics_stats: aniso_effective=%ux aniso_writes=%llu aniso_clamps_lifted=%llu trilinear_upgrades=%llu lod_bias_writes=%llu device_resets=%llu atoc_vendor_fixes=%llu atoc_cutout_enables=%llu",
              g_effectiveAniso,
              static_cast<unsigned long long>(g_anisoWrites),
              static_cast<unsigned long long>(g_anisoClampsLifted),
              static_cast<unsigned long long>(g_trilinearUpgrades),
              static_cast<unsigned long long>(g_lodBiasWrites),
              static_cast<unsigned long long>(g_deviceResets),
              static_cast<unsigned long long>(g_atocVendorFixes),
              static_cast<unsigned long long>(g_atocCutoutEnables.load(std::memory_order_relaxed)));
    }
    if (g_requestedShadowSize > 0 || g_shadowStabilizeActive) {
        logFn("shadow_stats: effective_size=%d res_creates=%llu stabilized_frames=%llu fallbacks=%llu",
              g_effectiveShadowSize,
              static_cast<unsigned long long>(g_shadowResCreates.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_shadowSnapFrames.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_shadowSnapFallbacks.load(std::memory_order_relaxed)));
    }
}

} // namespace prqol
