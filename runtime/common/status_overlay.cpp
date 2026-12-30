#include "status_overlay.h"

#include <d3d9.h>
#include <d3dx9core.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"

namespace prstatus {

namespace {

using FnDebugTextMgrDraw = void (__attribute__((thiscall)) *)(void* mgr);
using FnStateMgrDeviceEvent = void (__attribute__((thiscall)) *)(void* self);
using FnFontDrawColoured = void (__attribute__((thiscall)) *)(
    void* font, float x, float y, const propti::VC71String* text, uint32_t argb);
using FnFontGetHeight = int (__attribute__((thiscall)) *)(void* font);
using FnFontGetTextWidth = int (__attribute__((thiscall)) *)(void* font, const propti::VC71String* text);
using FnGetRenderViewDup = void* (__attribute__((thiscall)) *)(void* rendBaseObj);
using FnGetViewport = const float* (__attribute__((thiscall)) *)(void* renderView);
using FnGetConsoleActive = bool (__attribute__((thiscall)) *)(void* consoleObj);
using FnVc71StrCtorCStr = propti::VC71String* (__attribute__((thiscall)) *)(propti::VC71String* s, const char* cstr);
using FnVc71StrDtor = void (__attribute__((thiscall)) *)(propti::VC71String* s);

using FnD3DXCreateFontW = HRESULT (WINAPI *)(
    LPDIRECT3DDEVICE9 pDevice,
    INT Height,
    UINT Width,
    UINT Weight,
    UINT MipLevels,
    BOOL Italic,
    DWORD CharSet,
    DWORD OutputPrecision,
    DWORD Quality,
    DWORD PitchAndFamily,
    LPCWSTR pFaceName,
    LPD3DXFONT* ppFont);
using FnD3DXCreateSprite = HRESULT (WINAPI *)(LPDIRECT3DDEVICE9 pDevice, LPD3DXSPRITE* ppSprite);

// Colors (ARGB)
constexpr uint32_t kColShadow = 0xDC000000u;
constexpr uint32_t kColLabel  = 0xFFE6EDF5u; // crisp off-white
constexpr uint32_t kColOk     = 0xFF4ADE80u; // clean emerald green
constexpr uint32_t kColUpDate = 0xFF6EE7B7u; // soft mint green ("Up to date")
constexpr uint32_t kColMuted  = 0xFF94A3B8u; // subtle slate gray
constexpr uint32_t kColWarn   = 0xFFFFCA4Fu; // warm amber (warnings & updates)
constexpr uint32_t kColError  = 0xFFFF6B6Bu; // soft red (hard errors)

struct BannerLine {
    std::string prefix;
    uint32_t prefixColor = kColLabel;
    std::string badge;
    uint32_t badgeColor = kColOk;
    std::string suffix;
    uint32_t suffixColor = kColLabel;
    std::string full;
    int wPre = 0;
    int wBdg = 0;
    int wSuf = 0;
    int measuredFontPx = 0;
};

constexpr size_t kMaxBannerLines = 6;

uintptr_t g_exeBase = 0;
uintptr_t g_rendBase = 0;
bool g_exeVerified = false;
bool g_hookInstalled = false;
uintptr_t* g_vtableSlot = nullptr;
FnDebugTextMgrDraw g_origDraw = nullptr;
FnVc71StrCtorCStr g_strCtor = nullptr;
FnVc71StrDtor g_strDtor = nullptr;
prdiag::LogFn g_logFn = nullptr;
bool g_firstDrawLogged = false;

// Chained StateManager device lifecycle vtable hooks (for ID3DXFont/ID3DXSprite OnLostDevice/OnResetDevice)
bool g_manageDeviceHooks = true;
uintptr_t* g_lostSlot = nullptr;
uintptr_t* g_resetSlot = nullptr;
FnStateMgrDeviceEvent g_origOnLost = nullptr;
FnStateMgrDeviceEvent g_origOnReset = nullptr;

// D3DX9 TrueType font + sprite batcher (dynamically resolved from already-loaded d3dx9_43.dll)
bool g_d3dxProbed = false;
FnD3DXCreateFontW g_fnCreateFontW = nullptr;
FnD3DXCreateSprite g_fnCreateSprite = nullptr;
IDirect3DDevice9* g_d3dxDev = nullptr;
ID3DXFont* g_d3dxFont = nullptr;
ID3DXSprite* g_d3dxSprite = nullptr;
int g_d3dxFontPx = 0;
bool g_d3dxDeviceLost = false;
bool g_d3dxUnavailable = false;
DWORD g_d3dxNextRetryTick = 0;

prloader::LoaderStatus* g_loaderStatus = nullptr;
prloader::LoaderStatus g_fallbackStatus{};
HANDLE g_fallbackOwnerEvent = nullptr;

// Cached rendered lines (rebuilt only when statusSeq or updateSeq/updateState changes)
LONG g_cachedStatusSeq = -1;
LONG g_cachedUpdateSeq = -1;
LONG g_cachedUpdateState = -1;
IDirect3DDevice9* g_probedDisplayDev = nullptr;
char g_probedDisplayMode[32] = {};
BannerLine g_lines[kMaxBannerLines];
size_t g_lineCount = 0;

prloader::LoaderStatus* queryLoaderStatus() {
    HMODULE hD3d9 = GetModuleHandleA("d3d9.dll");
    if (!hD3d9) return nullptr;
    auto fnGet = reinterpret_cast<prloader::FnGetLoaderStatus>(
        reinterpret_cast<void*>(GetProcAddress(hD3d9, "PrLoader_GetStatus")));
    if (!fnGet) return nullptr;
    prloader::LoaderStatus* st = fnGet();
    if (!st || st->structSize < sizeof(prloader::LoaderStatus) ||
        st->abiVersion != prloader::kLoaderStatusAbiVersion) {
        return nullptr;
    }
    return st;
}

void copyTrunc(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (i + 1 < cap && src[i] != '\0') {
        dst[i] = src[i];
        ++i;
    }
    dst[i] = '\0';
}

void pushLine(std::string prefix, uint32_t prefixColor,
              std::string badge = {}, uint32_t badgeColor = kColOk,
              std::string suffix = {}, uint32_t suffixColor = kColLabel) {
    if (g_lineCount >= kMaxBannerLines) return;
    if (prefix.empty() && badge.empty() && suffix.empty()) return;
    BannerLine& dst = g_lines[g_lineCount++];
    dst.prefix = std::move(prefix);
    dst.prefixColor = prefixColor;
    dst.badge = std::move(badge);
    dst.badgeColor = badgeColor;
    dst.suffix = std::move(suffix);
    dst.suffixColor = suffixColor;
    dst.full.clear();
    dst.full.reserve(dst.prefix.size() + dst.badge.size() + dst.suffix.size());
    dst.full.append(dst.prefix);
    dst.full.append(dst.badge);
    dst.full.append(dst.suffix);
    dst.wPre = 0;
    dst.wBdg = 0;
    dst.wSuf = 0;
    dst.measuredFontPx = 0;
}

void appendModuleLine(const char* label, const prloader::ModuleStatus& mod) {
    const LONG st = InterlockedCompareExchange(const_cast<volatile LONG*>(&mod.state), 0, 0);
    if (st == prloader::kModNotPresent) return;

    std::string prefix(label);
    if (mod.version[0] != '\0') {
        prefix += " v";
        prefix += mod.version;
    }
    prefix += " ";

    switch (st) {
        case prloader::kModOk:
            pushLine(std::move(prefix), kColLabel, "OK", kColOk);
            break;
        case prloader::kModDisabled:
            pushLine(std::move(prefix), kColMuted, "(disabled)", kColMuted);
            break;
        case prloader::kModWarn: {
            std::string suf;
            if (mod.detail[0] != '\0') {
                suf = ": ";
                suf += mod.detail;
            }
            pushLine(std::move(prefix), kColLabel, "WARN", kColWarn, std::move(suf), kColWarn);
            break;
        }
        case prloader::kModError: {
            std::string suf;
            if (mod.detail[0] != '\0') {
                suf = ": ";
                suf += mod.detail;
            }
            pushLine(std::move(prefix), kColLabel, "ERROR", kColError, std::move(suf), kColError);
            break;
        }
        default:
            break;
    }
}

void refreshCachedLines(prloader::LoaderStatus* st) {
    if (!st) return;
    const LONG sSeq = InterlockedCompareExchange(&st->statusSeq, 0, 0);
    const LONG uSeq = InterlockedCompareExchange(&st->updateSeq, 0, 0);
    const LONG uState = InterlockedCompareExchange(&st->updateState, 0, 0);
    if (sSeq == g_cachedStatusSeq && uSeq == g_cachedUpdateSeq && uState == g_cachedUpdateState) {
        return;
    }

    g_cachedStatusSeq = sSeq;
    g_cachedUpdateSeq = uSeq;
    g_cachedUpdateState = uState;
    g_lineCount = 0;

    appendModuleLine("PR Opti", st->opti);
    appendModuleLine("PR QoL", st->qol);

    const char* backendStr = (st->d3dBackend[0] != '\0') ? st->d3dBackend : "";
    const char* displayStr = (st->displayMode[0] != '\0') ? st->displayMode : g_probedDisplayMode;
    if (backendStr[0] != '\0' || displayStr[0] != '\0') {
        std::string info;
        if (backendStr[0] != '\0') {
            info += backendStr;
        }
        if (displayStr[0] != '\0') {
            if (!info.empty()) info += " | ";
            info += displayStr;
        }
        pushLine(std::move(info), kColMuted);
    }

    const LONG checkEnabled = InterlockedCompareExchange(&st->checkUpdates, 0, 0);
    if (checkEnabled != 0) {
        switch (uState) {
            case prloader::kUpdateChecking:
                pushLine("Checking for updates...", kColMuted);
                break;
            case prloader::kUpdateUpToDate:
                pushLine("Up to date", kColUpDate);
                break;
            case prloader::kUpdateAvailable: {
                const bool hasOpti = (st->latestOptiVersion[0] != '\0');
                const bool hasQol = (st->latestQolVersion[0] != '\0');
                if (hasOpti && hasQol) {
                    std::string u = "v";
                    u += st->latestOptiVersion;
                    u += " / QoL v";
                    u += st->latestQolVersion;
                    pushLine("Update: ", kColWarn, std::move(u), kColWarn);
                    pushLine("Run PR Opti Manager", kColMuted);
                } else if (hasOpti) {
                    std::string u = "PR Opti v";
                    u += st->latestOptiVersion;
                    pushLine("Update: ", kColWarn, std::move(u), kColWarn);
                    pushLine("Run PR Opti Manager", kColMuted);
                } else if (hasQol) {
                    std::string u = "PR QoL v";
                    u += st->latestQolVersion;
                    pushLine("Update: ", kColWarn, std::move(u), kColWarn);
                    pushLine("Run PR Opti Manager", kColMuted);
                }
                break;
            }
            case prloader::kUpdateFailed:
                pushLine("Update check offline", kColMuted);
                break;
            default:
                break;
        }
    }
}

bool isConsoleOpen() {
    if (!g_rendBase) return false;
    void* con = *reinterpret_cast<void* volatile*>(g_rendBase + proffsets::renddx9::kGlobal_MainConsole);
    if (!con) return false;
    auto** vt = *reinterpret_cast<void***>(con);
    if (!vt) return false;
    auto fn = reinterpret_cast<FnGetConsoleActive>(vt[proffsets::renddx9::kSlot_Console_GetActive]);
    return fn ? fn(con) : false;
}

bool isInGame() {
    if (!g_exeVerified || !g_exeBase) return false;
    void* gc = *reinterpret_cast<void* volatile*>(g_exeBase + proffsets::exe::kGlobal_GameClient);
    return gc != nullptr;
}

IDirect3DDevice9* getRendererDevice() {
    if (!g_rendBase) return nullptr;
    void* rb = *reinterpret_cast<void* volatile*>(g_rendBase + proffsets::renddx9::kGlobal_RendererBase);
    if (!rb) return nullptr;
    return *reinterpret_cast<IDirect3DDevice9* const*>(reinterpret_cast<const uint8_t*>(rb) + 0x0C);
}

void probeLiveDisplayMode(prloader::LoaderStatus* st) {
    IDirect3DDevice9* dev = getRendererDevice();
    if (!dev || dev == g_probedDisplayDev) return;
    g_probedDisplayDev = dev;

    const char* detected = nullptr;
    IDirect3DSwapChain9* sc = nullptr;
    if (SUCCEEDED(dev->GetSwapChain(0, &sc)) && sc) {
        D3DPRESENT_PARAMETERS pp{};
        if (SUCCEEDED(sc->GetPresentParameters(&pp))) {
            if (!pp.Windowed) {
                detected = "Fullscreen";
            } else {
                HWND hwnd = pp.hDeviceWindow;
                if (!hwnd) {
                    D3DDEVICE_CREATION_PARAMETERS cp{};
                    if (SUCCEEDED(dev->GetCreationParameters(&cp))) {
                        hwnd = cp.hFocusWindow;
                    }
                }
                if (hwnd && IsWindow(hwnd)) {
                    const DWORD style = static_cast<DWORD>(GetWindowLongA(hwnd, GWL_STYLE));
                    detected = ((style & (WS_CAPTION | WS_THICKFRAME)) == 0) ? "Borderless" : "Windowed";
                } else {
                    detected = "Windowed";
                }
            }
        }
        sc->Release();
    }
    if (detected) {
        copyTrunc(g_probedDisplayMode, sizeof(g_probedDisplayMode), detected);
        if (st && st->displayMode[0] == '\0') {
            g_cachedStatusSeq = -1; // trigger banner refresh
        }
    }
}

bool getViewportSize(float& outW, float& outH) {
    if (!g_rendBase) return false;
    void* rb = *reinterpret_cast<void* volatile*>(g_rendBase + proffsets::renddx9::kGlobal_RendererBase);
    if (!rb) return false;
    auto** rbVt = *reinterpret_cast<void***>(rb);
    if (!rbVt) return false;
    auto fnGetView = reinterpret_cast<FnGetRenderViewDup>(rbVt[proffsets::renddx9::kSlot_RendererBase_GetViewDup]);
    if (!fnGetView) return false;
    void* view = fnGetView(rb);
    if (!view) return false;
    auto** viewVt = *reinterpret_cast<void***>(view);
    if (!viewVt) return false;
    auto fnGetVp = reinterpret_cast<FnGetViewport>(viewVt[proffsets::renddx9::kSlot_RenderView_GetViewport]);
    if (!fnGetVp) return false;
    const float* vp = fnGetVp(view);
    if (!vp) return false;
    const float w = vp[2];
    const float h = vp[3];
    if (!(w >= 320.0f && w <= 16384.0f && h >= 240.0f && h <= 16384.0f)) return false;
    outW = w;
    outH = h;
    return true;
}

void releaseD3dxResources() {
    if (g_d3dxFont) {
        g_d3dxFont->Release();
        g_d3dxFont = nullptr;
    }
    if (g_d3dxSprite) {
        g_d3dxSprite->Release();
        g_d3dxSprite = nullptr;
    }
    g_d3dxDev = nullptr;
    g_d3dxFontPx = 0;
    for (size_t i = 0; i < kMaxBannerLines; ++i) {
        g_lines[i].measuredFontPx = 0;
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookStateMgrOnLost(void* self) {
    onDeviceLost();
    if (g_origOnLost) g_origOnLost(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookStateMgrOnReset(void* self) {
    if (g_origOnReset) g_origOnReset(self);
    onDeviceReset();
}

void installDeviceLifecycleHooks() {
    if (g_lostSlot || !g_rendBase) return;
    static_assert(proffsets::renddx9::kVtableSlot_StateMgr_OnResetDevice ==
                      proffsets::renddx9::kVtableSlot_StateMgr_OnLostDevice + 4,
                  "StateManager OnResetDevice vtable slot must immediately follow OnLostDevice");
    auto* lostSlot = reinterpret_cast<uintptr_t*>(g_rendBase + proffsets::renddx9::kVtableSlot_StateMgr_OnLostDevice);
    auto* resetSlot = reinterpret_cast<uintptr_t*>(g_rendBase + proffsets::renddx9::kVtableSlot_StateMgr_OnResetDevice);
    {
        propti::ScopedProtect guard(lostSlot, sizeof(uintptr_t) * 2, PAGE_READWRITE);
        if (!guard.ok()) return;
        g_origOnLost = reinterpret_cast<FnStateMgrDeviceEvent>(*lostSlot);
        g_origOnReset = reinterpret_cast<FnStateMgrDeviceEvent>(*resetSlot);
        std::atomic_thread_fence(std::memory_order_release);
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(lostSlot),
                                   reinterpret_cast<void*>(&hookStateMgrOnLost));
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(resetSlot),
                                   reinterpret_cast<void*>(&hookStateMgrOnReset));
        g_lostSlot = lostSlot;
        g_resetSlot = resetSlot;
    }
}

void restoreDeviceLifecycleHooks() {
    if (g_lostSlot && g_origOnLost) {
        propti::ScopedProtect guard(g_lostSlot, sizeof(uintptr_t), PAGE_READWRITE);
        if (guard.ok()) {
            InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(g_lostSlot),
                                              reinterpret_cast<void*>(g_origOnLost),
                                              reinterpret_cast<void*>(&hookStateMgrOnLost));
        }
        g_lostSlot = nullptr;
        g_origOnLost = nullptr;
    }
    if (g_resetSlot && g_origOnReset) {
        propti::ScopedProtect guard(g_resetSlot, sizeof(uintptr_t), PAGE_READWRITE);
        if (guard.ok()) {
            InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(g_resetSlot),
                                              reinterpret_cast<void*>(g_origOnReset),
                                              reinterpret_cast<void*>(&hookStateMgrOnReset));
        }
        g_resetSlot = nullptr;
        g_origOnReset = nullptr;
    }
}

bool ensureD3dxFont(IDirect3DDevice9* dev, int desiredPx) {
    if (g_d3dxUnavailable || g_d3dxDeviceLost || !dev) return false;
    if (!g_d3dxProbed) {
        g_d3dxProbed = true;
        HMODULE hD3dx = GetModuleHandleA("d3dx9_43.dll");
        if (!hD3dx) hD3dx = GetModuleHandleA("d3dx9_25.dll");
        if (hD3dx) {
            g_fnCreateFontW = reinterpret_cast<FnD3DXCreateFontW>(
                reinterpret_cast<void*>(GetProcAddress(hD3dx, "D3DXCreateFontW")));
            g_fnCreateSprite = reinterpret_cast<FnD3DXCreateSprite>(
                reinterpret_cast<void*>(GetProcAddress(hD3dx, "D3DXCreateSprite")));
        }
        if (!g_fnCreateFontW || !g_fnCreateSprite) {
            g_d3dxUnavailable = true;
            return false;
        }
        if (g_manageDeviceHooks) {
            installDeviceLifecycleHooks();
        }
    }

    if (g_d3dxFont && g_d3dxSprite && g_d3dxDev == dev && g_d3dxFontPx == desiredPx) {
        return true;
    }

    const DWORD now = GetTickCount();
    if (g_d3dxNextRetryTick != 0 && static_cast<int32_t>(now - g_d3dxNextRetryTick) < 0) {
        return false;
    }

    releaseD3dxResources();

    ID3DXSprite* spr = nullptr;
    if (FAILED(g_fnCreateSprite(dev, &spr)) || !spr) {
        g_d3dxNextRetryTick = now + 1000u;
        return false;
    }

    ID3DXFont* fnt = nullptr;
    // Use negative height (em-height) + FW_BOLD + ANTIALIASED_QUALITY for razor-sharp
    // sans-serif text matching PR's modern UI on both Windows and Wine/DXVK.
    HRESULT hr = g_fnCreateFontW(
        dev, -desiredPx, 0, FW_BOLD, 1, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
        DEFAULT_PITCH | FF_SWISS, L"Arial", &fnt);
    if (FAILED(hr) || !fnt) {
        spr->Release();
        g_d3dxNextRetryTick = now + 1000u;
        return false;
    }

    g_d3dxNextRetryTick = 0;
    g_d3dxDev = dev;
    g_d3dxSprite = spr;
    g_d3dxFont = fnt;
    g_d3dxFontPx = desiredPx;
    return true;
}

int measureD3dxSegment(ID3DXFont* font, const std::string& text) {
    if (text.empty()) return 0;
    const int len = static_cast<int>(text.size());
    RECT rc{0, 0, 0, 0};
    // DT_CALCRECT omits trailing space width in GDI/D3DX unless we measure with a sentinel;
    // append '|' and subtract '|' width when trailing space is present so "PR Opti v1.5.3 " keeps its gap.
    if (text.back() == ' ') {
        std::string tmp = text;
        tmp.push_back('|');
        RECT rcWith{0, 0, 0, 0};
        RECT rcBar{0, 0, 0, 0};
        font->DrawTextA(nullptr, tmp.c_str(), static_cast<int>(tmp.size()), &rcWith,
                        DT_LEFT | DT_SINGLELINE | DT_CALCRECT | DT_NOCLIP, 0);
        font->DrawTextA(nullptr, "|", 1, &rcBar,
                        DT_LEFT | DT_SINGLELINE | DT_CALCRECT | DT_NOCLIP, 0);
        return std::max(0L, rcWith.right - rcBar.right);
    }
    font->DrawTextA(nullptr, text.c_str(), len, &rc, DT_LEFT | DT_SINGLELINE | DT_CALCRECT | DT_NOCLIP, 0);
    return static_cast<int>(rc.right);
}

void drawD3dxSegment(ID3DXFont* font, ID3DXSprite* sprite, int x, int y, int shadowOff,
                     uint32_t argb, const std::string& text) {
    if (text.empty()) return;
    const int len = static_cast<int>(text.size());
    RECT rcS{x + shadowOff, y + shadowOff, x + shadowOff + 2000, y + shadowOff + 200};
    font->DrawTextA(sprite, text.c_str(), len, &rcS, DT_LEFT | DT_SINGLELINE | DT_NOCLIP, kColShadow);
    RECT rc{x, y, x + 2000, y + 200};
    font->DrawTextA(sprite, text.c_str(), len, &rc, DT_LEFT | DT_SINGLELINE | DT_NOCLIP, argb);
}

bool drawWithD3dx(float vpW, float vpH, bool inGameNow) {
    IDirect3DDevice9* dev = getRendererDevice();
    if (!dev) return false;

    // Resolution-aware crisp em-height: ~14px @ 720p, ~17px @ 900p, ~20px @ 1080p, ~27px @ 1440p, ~40px @ 4K
    const int fontPx = std::clamp(static_cast<int>(std::lround(vpH * 0.0185f)), 13, 42);
    if (!ensureD3dxFont(dev, fontPx)) return false;

    for (size_t i = 0; i < g_lineCount; ++i) {
        BannerLine& ln = g_lines[i];
        if (ln.measuredFontPx != fontPx) {
            ln.wPre = measureD3dxSegment(g_d3dxFont, ln.prefix);
            ln.wBdg = measureD3dxSegment(g_d3dxFont, ln.badge);
            ln.wSuf = measureD3dxSegment(g_d3dxFont, ln.suffix);
            ln.measuredFontPx = fontPx;
        }
    }

    const int lineStep = static_cast<int>(std::ceil(static_cast<float>(fontPx) * 1.32f));
    const int shadowOff = std::max(1, fontPx / 16);

    if (FAILED(g_d3dxSprite->Begin(D3DXSPRITE_ALPHABLEND))) {
        return false;
    }

    if (!inGameNow) {
        // Main Menu: tucked cleanly below "PROJECT REALITY v1.9.0.1" inside the dark left sidebar.
        const int startX = static_cast<int>(std::lround(vpH * 0.033f));
        const int startY = static_cast<int>(std::lround(vpH * 0.232f));
        for (size_t i = 0; i < g_lineCount; ++i) {
            const BannerLine& ln = g_lines[i];
            int cx = startX;
            const int cy = startY + static_cast<int>(i) * lineStep;
            if (!ln.prefix.empty()) {
                drawD3dxSegment(g_d3dxFont, g_d3dxSprite, cx, cy, shadowOff, ln.prefixColor, ln.prefix);
                cx += ln.wPre;
            }
            if (!ln.badge.empty()) {
                drawD3dxSegment(g_d3dxFont, g_d3dxSprite, cx, cy, shadowOff, ln.badgeColor, ln.badge);
                cx += ln.wBdg;
            }
            if (!ln.suffix.empty()) {
                drawD3dxSegment(g_d3dxFont, g_d3dxSprite, cx, cy, shadowOff, ln.suffixColor, ln.suffix);
            }
        }
    } else {
        // In-game (when ~ console is open or status_overlay=always): clean top-right corner.
        const int marginX = static_cast<int>(std::lround(vpH * 0.016f));
        const int startY = static_cast<int>(std::lround(vpH * 0.014f));
        for (size_t i = 0; i < g_lineCount; ++i) {
            const BannerLine& ln = g_lines[i];
            int cx = std::max(8, static_cast<int>(std::lround(vpW)) - marginX - (ln.wPre + ln.wBdg + ln.wSuf));
            const int cy = startY + static_cast<int>(i) * lineStep;
            if (!ln.prefix.empty()) {
                drawD3dxSegment(g_d3dxFont, g_d3dxSprite, cx, cy, shadowOff, ln.prefixColor, ln.prefix);
                cx += ln.wPre;
            }
            if (!ln.badge.empty()) {
                drawD3dxSegment(g_d3dxFont, g_d3dxSprite, cx, cy, shadowOff, ln.badgeColor, ln.badge);
                cx += ln.wBdg;
            }
            if (!ln.suffix.empty()) {
                drawD3dxSegment(g_d3dxFont, g_d3dxSprite, cx, cy, shadowOff, ln.suffixColor, ln.suffix);
            }
        }
    }

    g_d3dxSprite->End();

    if (!g_firstDrawLogged && g_logFn) {
        g_firstDrawLogged = true;
        g_logFn("status_overlay: first draw (backend=d3dx9 vp=%.0fx%.0f fontPx=%d lines=%u in_game=%d)",
                vpW, vpH, fontPx, static_cast<unsigned>(g_lineCount), inGameNow ? 1 : 0);
    }
    return true;
}

// Fallback when d3dx9_43.dll is unavailable: unscaled (1.0x) native FontPorted (zero atlas bleed).
void drawWithFontPortedFallback(void* writer, float vpW, float vpH, bool inGameNow) {
    if (!writer || !g_strCtor || !g_strDtor) return;
    const auto* writerBytes = reinterpret_cast<const uint8_t*>(writer);
    if (writerBytes[proffsets::renddx9::kDebugTextWriter_FontLoadedOff] == 0) return;

    void* font = *reinterpret_cast<void* const*>(writerBytes + proffsets::renddx9::kDebugTextWriter_FontOff);
    if (!font) return;
    auto** fontVt = *reinterpret_cast<void***>(font);
    if (!fontVt) return;

    auto fnDraw = reinterpret_cast<FnFontDrawColoured>(fontVt[proffsets::renddx9::kSlot_FontPorted_DrawColoured]);
    auto fnGetHeight = reinterpret_cast<FnFontGetHeight>(fontVt[proffsets::renddx9::kSlot_FontPorted_GetHeight]);
    auto fnGetWidth = reinterpret_cast<FnFontGetTextWidth>(fontVt[proffsets::renddx9::kSlot_FontPorted_GetTextWidth]);
    if (!fnDraw || !fnGetHeight) return;

    const float lineStep = static_cast<float>(std::max(12, fnGetHeight(font) + 4));
    const float startX = inGameNow ? 0.0f : std::round(vpH * 0.033f);
    const float startY = inGameNow ? std::round(vpH * 0.014f) : std::round(vpH * 0.232f);

    for (size_t i = 0; i < g_lineCount; ++i) {
        const BannerLine& ln = g_lines[i];
        propti::VC71String s{};
        g_strCtor(&s, ln.full.c_str());
        float x = startX;
        if (inGameNow && fnGetWidth) {
            x = std::max(8.0f, vpW - 12.0f - static_cast<float>(fnGetWidth(font, &s)));
        }
        const float y = startY + static_cast<float>(i) * lineStep;
        fnDraw(font, x + 1.0f, y + 1.0f, &s, kColShadow);
        fnDraw(font, x, y, &s, ln.badge.empty() ? ln.prefixColor : ln.badgeColor);
        g_strDtor(&s);
    }

    if (!g_firstDrawLogged && g_logFn) {
        g_firstDrawLogged = true;
        g_logFn("status_overlay: first draw (backend=fontported vp=%.0fx%.0f lines=%u in_game=%d)",
                vpW, vpH, static_cast<unsigned>(g_lineCount), inGameNow ? 1 : 0);
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookDebugTextWriterMgrDraw(void* mgr) {
    if (g_origDraw) {
        g_origDraw(mgr);
    }

    prloader::LoaderStatus* st = g_loaderStatus;
    if (!st || !g_rendBase) return;

    const LONG mode = InterlockedCompareExchange(&st->overlayMode, 0, 0);
    if (mode == prloader::kOverlayOff) return;

    const bool inGameNow = isInGame();
    const bool consoleNow = isConsoleOpen();
    const bool shouldShow = (mode == prloader::kOverlayAlways) ||
                            !g_exeVerified ||
                            !inGameNow ||
                            consoleNow;
    if (!shouldShow) return;

    void* writer = *reinterpret_cast<void* volatile*>(
        g_rendBase + proffsets::renddx9::kGlobal_DebugTextWriter);
    if (!writer) return;

    const auto* writerBytes = reinterpret_cast<const uint8_t*>(writer);
    if (writerBytes[proffsets::renddx9::kDebugTextWriter_ActiveOff] == 0) return;

    // Wait until Fonts/BF1942.font has loaded (guarantees the menu/render pipeline is past early splash)
    if (writerBytes[proffsets::renddx9::kDebugTextWriter_FontLoadedOff] == 0) return;

    float vpW = 0.0f, vpH = 0.0f;
    if (!getViewportSize(vpW, vpH)) return;

    probeLiveDisplayMode(st);
    refreshCachedLines(st);
    if (g_lineCount == 0) return;

    if (!drawWithD3dx(vpW, vpH, inGameNow)) {
        drawWithFontPortedFallback(writer, vpW, vpH, inGameNow);
    }
}

} // namespace

void reportToLoader(prloader::ModuleId moduleId,
                    prloader::ModuleState state,
                    const char* version,
                    const char* detail,
                    prloader::OverlayMode overlayMode,
                    bool checkUpdates) {
    HMODULE hD3d9 = GetModuleHandleA("d3d9.dll");
    if (!hD3d9) return;

    auto fnReport = reinterpret_cast<prloader::FnReportModuleStatus>(
        reinterpret_cast<void*>(GetProcAddress(hD3d9, "PrLoader_ReportModuleStatus")));
    if (fnReport) {
        fnReport(static_cast<int32_t>(moduleId), static_cast<int32_t>(state),
                 version ? version : "", detail ? detail : "");
    }

    auto fnPrefs = reinterpret_cast<prloader::FnReportOverlayPrefs>(
        reinterpret_cast<void*>(GetProcAddress(hD3d9, "PrLoader_ReportOverlayPrefs")));
    if (fnPrefs) {
        fnPrefs(static_cast<int32_t>(overlayMode), checkUpdates ? 1 : 0);
    }
}

void installStatusOverlay(prloader::ModuleId moduleId,
                          HMODULE exeMod,
                          HMODULE rendMod,
                          bool exeVerified,
                          bool rendVerified,
                          prloader::OverlayMode fallbackOverlayMode,
                          prloader::ModuleState fallbackState,
                          const char* fallbackVersion,
                          const char* fallbackDetail,
                          prdiag::LogFn logFn,
                          bool manageDeviceHooks) {
    if (g_hookInstalled) return;

    // Suppress automatically during automated timedemo/benchmark captures.
    if (!prdiag::getEnvUtf8(L"PRBENCH_OUT_DIR").empty()) {
        return;
    }

    if (!rendMod || !rendVerified) {
        if (logFn && !rendVerified) {
            logFn("status_overlay: skipped (RendDX9.dll binary unverified)");
        }
        return;
    }

    const LONG ownerTag = (moduleId == prloader::kModOpti) ? 1 : 2;
    prloader::LoaderStatus* loaderSt = queryLoaderStatus();
    if (loaderSt) {
        if (InterlockedCompareExchange(&loaderSt->overlayOwner, ownerTag, 0) != 0) {
            return;
        }
        g_loaderStatus = loaderSt;
    } else {
        char evName[64];
        std::snprintf(evName, sizeof(evName), "Local\\PROptiStatusOverlay_%lu",
                      static_cast<unsigned long>(GetCurrentProcessId()));
        HANDLE ev = CreateEventA(nullptr, TRUE, FALSE, evName);
        if (ev && GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(ev);
            return;
        }
        g_fallbackOwnerEvent = ev;
        std::memset(&g_fallbackStatus, 0, sizeof(g_fallbackStatus));
        g_fallbackStatus.structSize = sizeof(g_fallbackStatus);
        g_fallbackStatus.abiVersion = prloader::kLoaderStatusAbiVersion;
        g_fallbackStatus.overlayMode = static_cast<LONG>(fallbackOverlayMode);
        g_fallbackStatus.checkUpdates = 0;
        prloader::ModuleStatus& slot = (moduleId == prloader::kModOpti)
                                           ? g_fallbackStatus.opti
                                           : g_fallbackStatus.qol;
        slot.state = static_cast<LONG>(fallbackState);
        copyTrunc(slot.version, sizeof(slot.version), fallbackVersion);
        copyTrunc(slot.detail, sizeof(slot.detail), fallbackDetail);
        g_fallbackStatus.statusSeq = 1;
        g_loaderStatus = &g_fallbackStatus;
    }

    auto releaseOwnership = [&]() {
        if (loaderSt) {
            InterlockedCompareExchange(&loaderSt->overlayOwner, 0, ownerTag);
        }
        if (g_fallbackOwnerEvent) {
            CloseHandle(g_fallbackOwnerEvent);
            g_fallbackOwnerEvent = nullptr;
        }
        g_loaderStatus = nullptr;
    };

    const uintptr_t rendBase = reinterpret_cast<uintptr_t>(rendMod);
    auto* ctorSlot = reinterpret_cast<FnVc71StrCtorCStr*>(
        rendBase + proffsets::renddx9::kIat_Vc71Str_CtorCStr);
    auto* dtorSlot = reinterpret_cast<FnVc71StrDtor*>(
        rendBase + proffsets::renddx9::kIat_Vc71Str_Dtor);
    if (!*ctorSlot || !*dtorSlot) {
        if (logFn) logFn("status_overlay: RendDX9 MSVCP71 string IAT slots unavailable; skipped");
        releaseOwnership();
        return;
    }

    auto* vt = reinterpret_cast<uintptr_t*>(rendBase + proffsets::renddx9::kVtable_DebugTextWriterManager);
    const uintptr_t expectedDraw = rendBase + proffsets::renddx9::kFn_DebugTextWriterMgr_Draw;
    const uintptr_t actualDraw = vt[proffsets::renddx9::kSlot_DebugTextWriterMgr_Draw];
    if (actualDraw != expectedDraw) {
        if (logFn) {
            logFn("status_overlay: DebugTextWriterManager::draw vtable mismatch (got 0x%08lX, expected 0x%08lX); skipped",
                  static_cast<unsigned long>(actualDraw), static_cast<unsigned long>(expectedDraw));
        }
        releaseOwnership();
        return;
    }

    g_exeBase = reinterpret_cast<uintptr_t>(exeMod);
    g_rendBase = rendBase;
    g_exeVerified = exeVerified;
    g_manageDeviceHooks = manageDeviceHooks;
    g_strCtor = *ctorSlot;
    g_strDtor = *dtorSlot;
    g_logFn = logFn;
    g_firstDrawLogged = false;
    g_origDraw = reinterpret_cast<FnDebugTextMgrDraw>(actualDraw);
    g_vtableSlot = &vt[proffsets::renddx9::kSlot_DebugTextWriterMgr_Draw];

    {
        propti::ScopedProtect guard(g_vtableSlot, sizeof(uintptr_t), PAGE_READWRITE);
        if (!guard.ok()) {
            g_vtableSlot = nullptr;
            g_origDraw = nullptr;
            if (logFn) logFn("status_overlay: VirtualProtect failed on DebugTextWriterManager vtable");
            releaseOwnership();
            return;
        }
        std::atomic_thread_fence(std::memory_order_release);
        InterlockedExchangePointer(reinterpret_cast<void* volatile*>(g_vtableSlot),
                                   reinterpret_cast<void*>(&hookDebugTextWriterMgrDraw));
    }

    g_hookInstalled = true;
    if (logFn) {
        logFn("status_overlay: installed (owner=%s mode=%ld exe_ok=%d)",
              (moduleId == prloader::kModOpti) ? "pr_opti" : "pr_qol",
              static_cast<long>(InterlockedCompareExchange(&g_loaderStatus->overlayMode, 0, 0)),
              exeVerified ? 1 : 0);
    }
}

void onDeviceLost() {
    if (g_d3dxDeviceLost) return;
    g_d3dxDeviceLost = true;
    if (g_d3dxSprite) g_d3dxSprite->OnLostDevice();
    if (g_d3dxFont) g_d3dxFont->OnLostDevice();
}

void onDeviceReset() {
    g_probedDisplayDev = nullptr;
    g_d3dxNextRetryTick = 0;
    if (!g_d3dxDeviceLost) return;
    bool resetOk = true;
    if (g_d3dxSprite && FAILED(g_d3dxSprite->OnResetDevice())) {
        resetOk = false;
    }
    if (g_d3dxFont && FAILED(g_d3dxFont->OnResetDevice())) {
        resetOk = false;
    }
    if (!resetOk) {
        releaseD3dxResources();
    }
    g_d3dxDeviceLost = false;
}

void shutdownStatusOverlay() {
    restoreDeviceLifecycleHooks();
    releaseD3dxResources();
    if (g_hookInstalled && g_vtableSlot && g_origDraw) {
        propti::ScopedProtect guard(g_vtableSlot, sizeof(uintptr_t), PAGE_READWRITE);
        if (guard.ok()) {
            InterlockedCompareExchangePointer(reinterpret_cast<void* volatile*>(g_vtableSlot),
                                              reinterpret_cast<void*>(g_origDraw),
                                              reinterpret_cast<void*>(&hookDebugTextWriterMgrDraw));
        }
        g_hookInstalled = false;
        g_vtableSlot = nullptr;
    }
    if (g_fallbackOwnerEvent) {
        CloseHandle(g_fallbackOwnerEvent);
        g_fallbackOwnerEvent = nullptr;
    }
}

} // namespace prstatus
