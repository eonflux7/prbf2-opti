#include "status_overlay.h"

#include <d3d9.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstddef>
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

// Micro-HUD 5x7 color palette (ARGB)
constexpr uint32_t kColShadow = 0xE0000000u; // crisp 1px drop shadow
constexpr uint32_t kColLabel  = 0xFFE6EDF5u; // off-white module names
constexpr uint32_t kColVer    = 0xFF9FB0C4u; // muted steel for version numbers
constexpr uint32_t kColOk     = 0xFF4ADE80u; // emerald green ([OK])
constexpr uint32_t kColUpDate = 0xFF6EE7B7u; // soft mint green (up to date)
constexpr uint32_t kColMuted  = 0xFF8293A8u; // subtle cool slate (backend / [stable])
constexpr uint32_t kColWarn   = 0xFFFFCA4Fu; // warm amber ([WARN], [beta], updates)
constexpr uint32_t kColError  = 0xFFFF6B6Bu; // soft red ([ERR])

// Self-contained printable ASCII 5x8 (5x7 + row 7 descenders) bitmap pixel font.
// Bits 4..0 (0x10 = col 0 .. 0x01 = col 4) encode each 5px row.
constexpr uint8_t kGlyphFirst = 0x20u; // ' '
constexpr uint8_t kGlyphLast  = 0x7Eu; // '~'
constexpr size_t  kGlyphCount = static_cast<size_t>(kGlyphLast - kGlyphFirst + 1u);
constexpr int     kGlyphW     = 5;
constexpr int     kGlyphH     = 8;
constexpr int     kGlyphAdv   = 6;  // 5px glyph + 1px spacing
constexpr int     kLineStep   = 11; // 8px glyph height + 3px leading

// Atlas layout: 16 cols x 6 rows of 8x10 cells inside 128x64 (1px transparent gutter on all sides)
constexpr int kAtlasW     = 128;
constexpr int kAtlasH     = 64;
constexpr int kAtlasCols  = 16;
constexpr int kAtlasCellW = 8;
constexpr int kAtlasCellH = 10;

// clang-format off
constexpr uint8_t kFont5x8[kGlyphCount][kGlyphH] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' ' (0x20)
    {0x04,0x04,0x04,0x04,0x04,0x00,0x04,0x00}, // '!' (0x21)
    {0x0A,0x0A,0x0A,0x00,0x00,0x00,0x00,0x00}, // '"' (0x22)
    {0x0A,0x0A,0x1F,0x0A,0x1F,0x0A,0x0A,0x00}, // '#' (0x23)
    {0x04,0x0F,0x14,0x0E,0x05,0x1E,0x04,0x00}, // '$' (0x24)
    {0x18,0x19,0x02,0x04,0x08,0x13,0x03,0x00}, // '%' (0x25)
    {0x08,0x14,0x14,0x08,0x15,0x12,0x0D,0x00}, // '&' (0x26)
    {0x04,0x04,0x08,0x00,0x00,0x00,0x00,0x00}, // ''' (0x27)
    {0x02,0x04,0x08,0x08,0x08,0x04,0x02,0x00}, // '(' (0x28)
    {0x08,0x04,0x02,0x02,0x02,0x04,0x08,0x00}, // ')' (0x29)
    {0x00,0x04,0x15,0x0E,0x15,0x04,0x00,0x00}, // '*' (0x2A)
    {0x00,0x04,0x04,0x1F,0x04,0x04,0x00,0x00}, // '+' (0x2B)
    {0x00,0x00,0x00,0x00,0x00,0x04,0x04,0x08}, // ',' (0x2C)
    {0x00,0x00,0x00,0x1F,0x00,0x00,0x00,0x00}, // '-' (0x2D)
    {0x00,0x00,0x00,0x00,0x00,0x04,0x04,0x00}, // '.' (0x2E)
    {0x01,0x01,0x02,0x04,0x08,0x10,0x10,0x00}, // '/' (0x2F)
    {0x0E,0x13,0x15,0x15,0x19,0x11,0x0E,0x00}, // '0' (0x30)
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E,0x00}, // '1' (0x31)
    {0x0E,0x11,0x01,0x06,0x08,0x10,0x1F,0x00}, // '2' (0x32)
    {0x0E,0x11,0x01,0x06,0x01,0x11,0x0E,0x00}, // '3' (0x33)
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02,0x00}, // '4' (0x34)
    {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E,0x00}, // '5' (0x35)
    {0x0E,0x10,0x1E,0x11,0x11,0x11,0x0E,0x00}, // '6' (0x36)
    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08,0x00}, // '7' (0x37)
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E,0x00}, // '8' (0x38)
    {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C,0x00}, // '9' (0x39)
    {0x00,0x00,0x04,0x00,0x00,0x04,0x00,0x00}, // ':' (0x3A)
    {0x00,0x00,0x04,0x00,0x00,0x04,0x04,0x08}, // ';' (0x3B)
    {0x02,0x04,0x08,0x10,0x08,0x04,0x02,0x00}, // '<' (0x3C)
    {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00,0x00}, // '=' (0x3D)
    {0x08,0x04,0x02,0x01,0x02,0x04,0x08,0x00}, // '>' (0x3E)
    {0x0E,0x11,0x01,0x06,0x04,0x00,0x04,0x00}, // '?' (0x3F)
    {0x0E,0x11,0x17,0x15,0x17,0x10,0x0E,0x00}, // '@' (0x40)
    {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11,0x00}, // 'A' (0x41)
    {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E,0x00}, // 'B' (0x42)
    {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E,0x00}, // 'C' (0x43)
    {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E,0x00}, // 'D' (0x44)
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F,0x00}, // 'E' (0x45)
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10,0x00}, // 'F' (0x46)
    {0x0E,0x11,0x10,0x17,0x11,0x11,0x0E,0x00}, // 'G' (0x47)
    {0x11,0x11,0x11,0x1F,0x11,0x11,0x11,0x00}, // 'H' (0x48)
    {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E,0x00}, // 'I' (0x49)
    {0x07,0x02,0x02,0x02,0x12,0x12,0x0C,0x00}, // 'J' (0x4A)
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11,0x00}, // 'K' (0x4B)
    {0x10,0x10,0x10,0x10,0x10,0x10,0x1F,0x00}, // 'L' (0x4C)
    {0x11,0x1B,0x15,0x11,0x11,0x11,0x11,0x00}, // 'M' (0x4D)
    {0x11,0x19,0x15,0x13,0x11,0x11,0x11,0x00}, // 'N' (0x4E)
    {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E,0x00}, // 'O' (0x4F)
    {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10,0x00}, // 'P' (0x50)
    {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D,0x00}, // 'Q' (0x51)
    {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11,0x00}, // 'R' (0x52)
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E,0x00}, // 'S' (0x53)
    {0x1F,0x04,0x04,0x04,0x04,0x04,0x04,0x00}, // 'T' (0x54)
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0E,0x00}, // 'U' (0x55)
    {0x11,0x11,0x11,0x11,0x11,0x0A,0x04,0x00}, // 'V' (0x56)
    {0x11,0x11,0x11,0x11,0x15,0x1B,0x11,0x00}, // 'W' (0x57)
    {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11,0x00}, // 'X' (0x58)
    {0x11,0x11,0x0A,0x04,0x04,0x04,0x04,0x00}, // 'Y' (0x59)
    {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F,0x00}, // 'Z' (0x5A)
    {0x0E,0x08,0x08,0x08,0x08,0x08,0x0E,0x00}, // '[' (0x5B)
    {0x10,0x10,0x08,0x04,0x02,0x01,0x01,0x00}, // '\' (0x5C)
    {0x0E,0x02,0x02,0x02,0x02,0x02,0x0E,0x00}, // ']' (0x5D)
    {0x04,0x0A,0x11,0x00,0x00,0x00,0x00,0x00}, // '^' (0x5E)
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x1F}, // '_' (0x5F)
    {0x08,0x04,0x02,0x00,0x00,0x00,0x00,0x00}, // '`' (0x60)
    {0x00,0x00,0x0E,0x01,0x0F,0x11,0x0F,0x00}, // 'a' (0x61)
    {0x10,0x10,0x1E,0x11,0x11,0x11,0x1E,0x00}, // 'b' (0x62)
    {0x00,0x00,0x0E,0x11,0x10,0x11,0x0E,0x00}, // 'c' (0x63)
    {0x01,0x01,0x0F,0x11,0x11,0x11,0x0F,0x00}, // 'd' (0x64)
    {0x00,0x00,0x0E,0x11,0x1F,0x10,0x0E,0x00}, // 'e' (0x65)
    {0x06,0x09,0x08,0x1E,0x08,0x08,0x08,0x00}, // 'f' (0x66)
    {0x00,0x00,0x0F,0x11,0x11,0x0F,0x01,0x0E}, // 'g' (0x67)
    {0x10,0x10,0x1E,0x11,0x11,0x11,0x11,0x00}, // 'h' (0x68)
    {0x04,0x00,0x0C,0x04,0x04,0x04,0x0E,0x00}, // 'i' (0x69)
    {0x02,0x00,0x06,0x02,0x02,0x02,0x12,0x0C}, // 'j' (0x6A)
    {0x10,0x10,0x12,0x14,0x18,0x14,0x12,0x00}, // 'k' (0x6B)
    {0x0C,0x04,0x04,0x04,0x04,0x04,0x0E,0x00}, // 'l' (0x6C)
    {0x00,0x00,0x1A,0x15,0x15,0x11,0x11,0x00}, // 'm' (0x6D)
    {0x00,0x00,0x1E,0x11,0x11,0x11,0x11,0x00}, // 'n' (0x6E)
    {0x00,0x00,0x0E,0x11,0x11,0x11,0x0E,0x00}, // 'o' (0x6F)
    {0x00,0x00,0x1E,0x11,0x11,0x1E,0x10,0x10}, // 'p' (0x70)
    {0x00,0x00,0x0F,0x11,0x11,0x0F,0x01,0x01}, // 'q' (0x71)
    {0x00,0x00,0x16,0x19,0x10,0x10,0x10,0x00}, // 'r' (0x72)
    {0x00,0x00,0x0F,0x10,0x0E,0x01,0x1E,0x00}, // 's' (0x73)
    {0x08,0x08,0x1E,0x08,0x08,0x09,0x06,0x00}, // 't' (0x74)
    {0x00,0x00,0x11,0x11,0x11,0x11,0x0F,0x00}, // 'u' (0x75)
    {0x00,0x00,0x11,0x11,0x11,0x0A,0x04,0x00}, // 'v' (0x76)
    {0x00,0x00,0x11,0x11,0x15,0x15,0x0A,0x00}, // 'w' (0x77)
    {0x00,0x00,0x11,0x0A,0x04,0x0A,0x11,0x00}, // 'x' (0x78)
    {0x00,0x00,0x11,0x11,0x11,0x0F,0x01,0x0E}, // 'y' (0x79)
    {0x00,0x00,0x1F,0x02,0x04,0x08,0x1F,0x00}, // 'z' (0x7A)
    {0x02,0x04,0x04,0x08,0x04,0x04,0x02,0x00}, // '{' (0x7B)
    {0x04,0x04,0x04,0x04,0x04,0x04,0x04,0x00}, // '|' (0x7C)
    {0x08,0x04,0x04,0x02,0x04,0x04,0x08,0x00}, // '}' (0x7D)
    {0x00,0x00,0x08,0x15,0x02,0x00,0x00,0x00}, // '~' (0x7E)
};
// clang-format on

struct BannerSeg {
    std::string text;
    uint32_t color = kColLabel;
};

constexpr size_t kMaxLineSegs = 4;
constexpr size_t kMaxBannerLines = 6;

struct BannerLine {
    BannerSeg segs[kMaxLineSegs];
    size_t segCount = 0;
    std::string full;
    uint32_t fallbackColor = kColLabel;
};

struct OverlayVert {
    float x;
    float y;
    float z;
    float rhw;
    D3DCOLOR color;
    float u;
    float v;
};

constexpr DWORD kOverlayFvf = D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_TEX1;
constexpr size_t kMaxQuads = 1024; // up to 512 non-space glyphs x 2 (shadow + fg)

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

// Chained StateManager device lifecycle vtable hooks
bool g_manageDeviceHooks = true;
bool g_deviceHooksInstalled = false;
uintptr_t* g_lostSlot = nullptr;
uintptr_t* g_resetSlot = nullptr;
uintptr_t* g_destroySlot = nullptr;
FnStateMgrDeviceEvent g_origOnLost = nullptr;
FnStateMgrDeviceEvent g_origOnReset = nullptr;
FnStateMgrDeviceEvent g_origOnDestroy = nullptr;

// Self-contained D3DPOOL_MANAGED 5x8 bitmap font atlas (zero d3dx9/GDI dependency)
IDirect3DDevice9* g_atlasDev = nullptr;
IDirect3DTexture9* g_atlasTex = nullptr;
std::atomic<bool> g_deviceLost{false};
DWORD g_atlasNextRetryTick = 0;
OverlayVert g_verts[kMaxQuads * 6];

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
    constexpr uint32_t kMinStructSize =
        static_cast<uint32_t>(offsetof(prloader::LoaderStatus, displayMode) +
                              sizeof(prloader::LoaderStatus::displayMode));
    if (!st || st->structSize < kMinStructSize ||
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

std::string toLowerAscii(const char* src) {
    std::string out;
    if (!src) return out;
    for (const unsigned char* p = reinterpret_cast<const unsigned char*>(src); *p != '\0'; ++p) {
        out.push_back(static_cast<char>(std::tolower(*p)));
    }
    return out;
}

bool isBetaChannel(const prloader::LoaderStatus* st) {
    if (st) {
        constexpr uint32_t kNeedChannelSize =
            static_cast<uint32_t>(offsetof(prloader::LoaderStatus, releaseChannel) +
                                  sizeof(prloader::LoaderStatus::releaseChannel));
        if (st->structSize >= kNeedChannelSize && st->releaseChannel[0] != '\0') {
            return _stricmp(st->releaseChannel, "beta") == 0;
        }
    }
    const std::string envCh = prdiag::getEnvUtf8(L"PR_OPTI_CHANNEL");
    if (!envCh.empty()) {
        if (_stricmp(envCh.c_str(), "beta") == 0) return true;
        if (_stricmp(envCh.c_str(), "stable") == 0) return false;
    }
    if (st) {
        if (std::strchr(st->opti.version, '-') != nullptr) return true;
        if (std::strchr(st->qol.version, '-') != nullptr) return true;
        if (std::strchr(st->loaderVersion, '-') != nullptr) return true;
    }
    return false;
}

BannerLine* beginLine(uint32_t fallbackColor = kColLabel) {
    if (g_lineCount >= kMaxBannerLines) return nullptr;
    BannerLine& dst = g_lines[g_lineCount++];
    dst.segCount = 0;
    dst.full.clear();
    dst.fallbackColor = fallbackColor;
    return &dst;
}

void addSeg(BannerLine* ln, std::string text, uint32_t color) {
    if (!ln || text.empty() || ln->segCount >= kMaxLineSegs) return;
    ln->full.append(text);
    BannerSeg& seg = ln->segs[ln->segCount++];
    seg.text = std::move(text);
    seg.color = color;
}

void appendModuleLine(const char* paddedName, const prloader::ModuleStatus& mod, size_t verColWidth) {
    const LONG st = InterlockedCompareExchange(const_cast<volatile LONG*>(&mod.state), 0, 0);
    if (st == prloader::kModNotPresent) return;

    const bool isDisabled = (st == prloader::kModDisabled);
    uint32_t fbCol = kColOk;
    if (isDisabled) fbCol = kColMuted;
    else if (st == prloader::kModWarn) fbCol = kColWarn;
    else if (st == prloader::kModError) fbCol = kColError;

    BannerLine* ln = beginLine(fbCol);
    if (!ln) return;

    addSeg(ln, paddedName, isDisabled ? kColMuted : kColLabel);

    std::string ver;
    if (mod.version[0] != '\0') {
        ver = toLowerAscii(mod.version);
    }
    if (verColWidth > 0) {
        const size_t pad = (ver.size() < verColWidth) ? (verColWidth - ver.size()) : 0u;
        ver.append(pad + 2u, ' ');
        addSeg(ln, std::move(ver), isDisabled ? kColMuted : kColVer);
    }

    switch (st) {
        case prloader::kModOk:
            addSeg(ln, "[OK]", kColOk);
            break;
        case prloader::kModDisabled:
            addSeg(ln, "[OFF]", kColMuted);
            break;
        case prloader::kModWarn:
            addSeg(ln, "[WARN]", kColWarn);
            if (mod.detail[0] != '\0') {
                std::string suf = " ";
                suf += mod.detail;
                addSeg(ln, std::move(suf), kColWarn);
            }
            break;
        case prloader::kModError:
            addSeg(ln, "[ERR]", kColError);
            if (mod.detail[0] != '\0') {
                std::string suf = " ";
                suf += mod.detail;
                addSeg(ln, std::move(suf), kColError);
            }
            break;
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

    // Align version column cleanly across pr_opti and pr_qol (even when one is a longer -beta.1 tag)
    size_t verColWidth = 0;
    if (InterlockedCompareExchange(&st->opti.state, 0, 0) != prloader::kModNotPresent) {
        verColWidth = std::max(verColWidth, std::strlen(st->opti.version));
    }
    if (InterlockedCompareExchange(&st->qol.state, 0, 0) != prloader::kModNotPresent) {
        verColWidth = std::max(verColWidth, std::strlen(st->qol.version));
    }

    appendModuleLine("pr_opti  ", st->opti, verColWidth);
    appendModuleLine("pr_qol   ", st->qol, verColWidth);

    const bool beta = isBetaChannel(st);
    const char* chTag = beta ? "[beta]" : "[stable]";
    const uint32_t chCol = beta ? kColWarn : kColMuted;

    const char* backendStr = (st->d3dBackend[0] != '\0') ? st->d3dBackend : "";
    const char* displayStr = (st->displayMode[0] != '\0') ? st->displayMode : g_probedDisplayMode;
    const LONG checkEnabled = InterlockedCompareExchange(&st->checkUpdates, 0, 0);

    if (backendStr[0] != '\0' || displayStr[0] != '\0' || checkEnabled == 0) {
        std::string info;
        if (backendStr[0] != '\0') {
            info += toLowerAscii(backendStr);
        }
        if (displayStr[0] != '\0') {
            if (!info.empty()) info += " / ";
            info += toLowerAscii(displayStr);
        }
        BannerLine* ln = beginLine(kColMuted);
        if (ln) {
            if (checkEnabled == 0) {
                if (!info.empty()) {
                    info += "  ";
                    addSeg(ln, std::move(info), kColMuted);
                }
                addSeg(ln, chTag, chCol);
            } else {
                addSeg(ln, std::move(info), kColMuted);
            }
        }
    }

    if (checkEnabled != 0) {
        switch (uState) {
            case prloader::kUpdateChecking:
                if (BannerLine* ln = beginLine(kColMuted)) {
                    addSeg(ln, "checking updates...  ", kColMuted);
                    addSeg(ln, chTag, chCol);
                }
                break;
            case prloader::kUpdateUpToDate:
                if (BannerLine* ln = beginLine(kColUpDate)) {
                    addSeg(ln, "up to date  ", kColUpDate);
                    addSeg(ln, chTag, chCol);
                }
                break;
            case prloader::kUpdateAvailable: {
                const bool hasOpti = (st->latestOptiVersion[0] != '\0');
                const bool hasQol = (st->latestQolVersion[0] != '\0');
                if (hasOpti || hasQol) {
                    if (BannerLine* ln = beginLine(kColWarn)) {
                        std::string u = "update ";
                        u += chTag;
                        u += ": ";
                        if (hasOpti && hasQol) {
                            u += toLowerAscii(st->latestOptiVersion);
                            u += " / qol ";
                            u += toLowerAscii(st->latestQolVersion);
                        } else if (hasOpti) {
                            u += "pr_opti ";
                            u += toLowerAscii(st->latestOptiVersion);
                        } else {
                            u += "pr_qol ";
                            u += toLowerAscii(st->latestQolVersion);
                        }
                        addSeg(ln, std::move(u), kColWarn);
                    }
                    if (BannerLine* ln = beginLine(kColVer)) {
                        addSeg(ln, "> run pr opti manager", kColVer);
                    }
                }
                break;
            }
            case prloader::kUpdateFailed:
                if (BannerLine* ln = beginLine(kColMuted)) {
                    addSeg(ln, "update check offline  ", kColMuted);
                    addSeg(ln, chTag, chCol);
                }
                break;
            default:
                if (BannerLine* ln = beginLine(chCol)) {
                    addSeg(ln, chTag, chCol);
                }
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

void releaseAtlasResources() {
    if (g_atlasTex) {
        g_atlasTex->Release();
        g_atlasTex = nullptr;
    }
    g_atlasDev = nullptr;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookStateMgrOnLost(void* self) {
    onDeviceLost();
    if (g_origOnLost) g_origOnLost(self);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookStateMgrOnReset(void* self) {
    if (g_origOnReset) g_origOnReset(self);
    onDeviceReset();
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookStateMgrOnDestroy(void* self) {
    onDeviceDestroy();
    if (g_origOnDestroy) g_origOnDestroy(self);
}

void installDeviceLifecycleHooks() {
    if (g_lostSlot || !g_rendBase) return;
    static_assert(proffsets::renddx9::kVtableSlot_StateMgr_OnResetDevice ==
                      proffsets::renddx9::kVtableSlot_StateMgr_OnLostDevice + 4,
                  "StateManager OnResetDevice vtable slot must immediately follow OnLostDevice");
    static_assert(proffsets::renddx9::kVtableSlot_StateMgr_OnDestroyDevice ==
                      proffsets::renddx9::kVtableSlot_StateMgr_OnLostDevice + 8,
                  "StateManager OnDestroyDevice vtable slot must immediately follow OnResetDevice");
    auto* lostSlot = reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kVtableSlot_StateMgr_OnLostDevice);
    auto* resetSlot = reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kVtableSlot_StateMgr_OnResetDevice);
    auto* destroySlot = reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kVtableSlot_StateMgr_OnDestroyDevice);

    if (!propti::patchVtableSlotAt(lostSlot, 0, reinterpret_cast<const void*>(&hookStateMgrOnLost),
                                   reinterpret_cast<void**>(&g_origOnLost))) {
        return;
    }
    if (!propti::patchVtableSlotAt(resetSlot, 0, reinterpret_cast<const void*>(&hookStateMgrOnReset),
                                   reinterpret_cast<void**>(&g_origOnReset))) {
        propti::patchVtableSlotAt(lostSlot, 0, reinterpret_cast<const void*>(g_origOnLost), nullptr);
        g_origOnLost = nullptr;
        return;
    }
    if (!propti::patchVtableSlotAt(destroySlot, 0, reinterpret_cast<const void*>(&hookStateMgrOnDestroy),
                                   reinterpret_cast<void**>(&g_origOnDestroy))) {
        propti::patchVtableSlotAt(resetSlot, 0, reinterpret_cast<const void*>(g_origOnReset), nullptr);
        propti::patchVtableSlotAt(lostSlot, 0, reinterpret_cast<const void*>(g_origOnLost), nullptr);
        g_origOnReset = nullptr;
        g_origOnLost = nullptr;
        return;
    }
    g_lostSlot = reinterpret_cast<uintptr_t*>(lostSlot);
    g_resetSlot = reinterpret_cast<uintptr_t*>(resetSlot);
    g_destroySlot = reinterpret_cast<uintptr_t*>(destroySlot);
}

void restoreDeviceLifecycleHooks() {
    if (g_lostSlot && g_origOnLost) {
        bool restored = false;
        {
            propti::ScopedProtect guard(g_lostSlot, sizeof(uintptr_t), PAGE_READWRITE);
            if (guard.ok()) {
                restored = (InterlockedCompareExchangePointer(
                                reinterpret_cast<void* volatile*>(g_lostSlot),
                                reinterpret_cast<void*>(g_origOnLost),
                                reinterpret_cast<void*>(&hookStateMgrOnLost)) ==
                            reinterpret_cast<void*>(&hookStateMgrOnLost));
            }
        }
        g_lostSlot = nullptr;
        if (restored) g_origOnLost = nullptr;
    }
    if (g_resetSlot && g_origOnReset) {
        bool restored = false;
        {
            propti::ScopedProtect guard(g_resetSlot, sizeof(uintptr_t), PAGE_READWRITE);
            if (guard.ok()) {
                restored = (InterlockedCompareExchangePointer(
                                reinterpret_cast<void* volatile*>(g_resetSlot),
                                reinterpret_cast<void*>(g_origOnReset),
                                reinterpret_cast<void*>(&hookStateMgrOnReset)) ==
                            reinterpret_cast<void*>(&hookStateMgrOnReset));
            }
        }
        g_resetSlot = nullptr;
        if (restored) g_origOnReset = nullptr;
    }
    if (g_destroySlot && g_origOnDestroy) {
        bool restored = false;
        {
            propti::ScopedProtect guard(g_destroySlot, sizeof(uintptr_t), PAGE_READWRITE);
            if (guard.ok()) {
                restored = (InterlockedCompareExchangePointer(
                                reinterpret_cast<void* volatile*>(g_destroySlot),
                                reinterpret_cast<void*>(g_origOnDestroy),
                                reinterpret_cast<void*>(&hookStateMgrOnDestroy)) ==
                            reinterpret_cast<void*>(&hookStateMgrOnDestroy));
            }
        }
        g_destroySlot = nullptr;
        if (restored) g_origOnDestroy = nullptr;
    }
}

bool ensureBitmapAtlas(IDirect3DDevice9* dev) {
    if (g_deviceLost.load(std::memory_order_acquire) || !dev) return false;
    if (!g_deviceHooksInstalled) {
        g_deviceHooksInstalled = true;
        if (g_manageDeviceHooks) {
            installDeviceLifecycleHooks();
        }
    }
    if (g_atlasTex && g_atlasDev == dev) {
        return true;
    }

    const DWORD now = GetTickCount();
    if (g_atlasNextRetryTick != 0 && static_cast<int32_t>(now - g_atlasNextRetryTick) < 0) {
        return false;
    }

    releaseAtlasResources();

    IDirect3DTexture9* tex = nullptr;
    HRESULT hr = dev->CreateTexture(
        static_cast<UINT>(kAtlasW), static_cast<UINT>(kAtlasH), 1,
        0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr);
    if (FAILED(hr) || !tex) {
        g_atlasNextRetryTick = now + 1000u;
        return false;
    }

    D3DLOCKED_RECT lr{};
    if (FAILED(tex->LockRect(0, &lr, nullptr, 0)) || !lr.pBits) {
        tex->Release();
        g_atlasNextRetryTick = now + 1000u;
        return false;
    }

    auto* base = static_cast<uint8_t*>(lr.pBits);
    for (int y = 0; y < kAtlasH; ++y) {
        std::memset(base + y * lr.Pitch, 0, static_cast<size_t>(kAtlasW) * 4u);
    }

    for (size_t gi = 0; gi < kGlyphCount; ++gi) {
        const int col = static_cast<int>(gi % kAtlasCols);
        const int row = static_cast<int>(gi / kAtlasCols);
        const int ox = col * kAtlasCellW + 1; // 1px transparent gutter
        const int oy = row * kAtlasCellH + 1;
        for (int r = 0; r < kGlyphH; ++r) {
            const uint8_t bits = kFont5x8[gi][r];
            if (bits == 0) continue;
            auto* dstRow = reinterpret_cast<uint32_t*>(base + (oy + r) * lr.Pitch);
            for (int c = 0; c < kGlyphW; ++c) {
                if ((bits & (0x10u >> c)) != 0u) {
                    dstRow[ox + c] = 0xFFFFFFFFu;
                }
            }
        }
    }

    tex->UnlockRect(0);

    g_atlasNextRetryTick = 0;
    g_atlasDev = dev;
    g_atlasTex = tex;
    return true;
}

// Saves and restores the exact subset of D3D9 pipeline state touched by our single
// DrawPrimitiveUP call (avoiding D3DPOOL_DEFAULT IDirect3DStateBlock9 allocations).
//
// Retail PRBF2 creates its D3D9 device with D3DCREATE_PUREDEVICE (GSDeviceBehavior = 0x50).
// On native Windows System32\d3d9.dll, IDirect3DDevice9::Get* methods return D3DERR_INVALIDCALL
// on a pure device; blindly restoring zero-initialized outputs would clobber D3DRS_COLORWRITEENABLE,
// D3DRS_FILLMODE, D3DRS_CULLMODE, D3DRS_CLIPPING, shaders, VB0, and texture 0 behind StateManager's
// back. When Get* fails, fall back to RendDX9's live StateManager f0Device mirror (and standard
// D3D9 defaults for fixed-function states not tracked by StateManager).
struct D3D9OverlayStateGuard {
    static constexpr D3DRENDERSTATETYPE kRsKeys[] = {
        D3DRS_ZENABLE,
        D3DRS_ZWRITEENABLE,
        D3DRS_ALPHABLENDENABLE,
        D3DRS_SRCBLEND,
        D3DRS_DESTBLEND,
        D3DRS_SEPARATEALPHABLENDENABLE,
        D3DRS_ALPHATESTENABLE,
        D3DRS_CULLMODE,
        D3DRS_FILLMODE,
        D3DRS_LIGHTING,
        D3DRS_FOGENABLE,
        D3DRS_SCISSORTESTENABLE,
        D3DRS_STENCILENABLE,
        D3DRS_SRGBWRITEENABLE,
        D3DRS_COLORWRITEENABLE,
        D3DRS_CLIPPING,
    };
    static constexpr DWORD kRsDefaults[] = {
        D3DZB_TRUE,     // D3DRS_ZENABLE
        TRUE,           // D3DRS_ZWRITEENABLE
        FALSE,          // D3DRS_ALPHABLENDENABLE
        D3DBLEND_ONE,   // D3DRS_SRCBLEND
        D3DBLEND_ZERO,  // D3DRS_DESTBLEND
        FALSE,          // D3DRS_SEPARATEALPHABLENDENABLE
        FALSE,          // D3DRS_ALPHATESTENABLE
        D3DCULL_CCW,    // D3DRS_CULLMODE
        D3DFILL_SOLID,  // D3DRS_FILLMODE
        TRUE,           // D3DRS_LIGHTING
        FALSE,          // D3DRS_FOGENABLE
        FALSE,          // D3DRS_SCISSORTESTENABLE
        FALSE,          // D3DRS_STENCILENABLE
        FALSE,          // D3DRS_SRGBWRITEENABLE
        0x0Fu,          // D3DRS_COLORWRITEENABLE
        TRUE,           // D3DRS_CLIPPING
    };
    static_assert(sizeof(kRsKeys) / sizeof(kRsKeys[0]) == sizeof(kRsDefaults) / sizeof(kRsDefaults[0]),
                  "kRsKeys/kRsDefaults length mismatch");

    static constexpr D3DTEXTURESTAGESTATETYPE kTss0Keys[] = {
        D3DTSS_COLOROP,
        D3DTSS_COLORARG1,
        D3DTSS_COLORARG2,
        D3DTSS_ALPHAOP,
        D3DTSS_ALPHAARG1,
        D3DTSS_ALPHAARG2,
        D3DTSS_TEXCOORDINDEX,
        D3DTSS_TEXTURETRANSFORMFLAGS,
    };
    static constexpr DWORD kTss0Defaults[] = {
        D3DTOP_MODULATE,    // D3DTSS_COLOROP
        D3DTA_TEXTURE,      // D3DTSS_COLORARG1
        D3DTA_CURRENT,      // D3DTSS_COLORARG2
        D3DTOP_SELECTARG1,  // D3DTSS_ALPHAOP
        D3DTA_TEXTURE,      // D3DTSS_ALPHAARG1
        D3DTA_CURRENT,      // D3DTSS_ALPHAARG2
        0u,                 // D3DTSS_TEXCOORDINDEX
        D3DTTFF_DISABLE,    // D3DTSS_TEXTURETRANSFORMFLAGS
    };
    static_assert(sizeof(kTss0Keys) / sizeof(kTss0Keys[0]) == sizeof(kTss0Defaults) / sizeof(kTss0Defaults[0]),
                  "kTss0Keys/kTss0Defaults length mismatch");

    static constexpr D3DSAMPLERSTATETYPE kSamp0Keys[] = {
        D3DSAMP_MINFILTER,
        D3DSAMP_MAGFILTER,
        D3DSAMP_MIPFILTER,
        D3DSAMP_ADDRESSU,
        D3DSAMP_ADDRESSV,
        D3DSAMP_SRGBTEXTURE,
    };
    static constexpr DWORD kSamp0Defaults[] = {
        D3DTEXF_POINT,    // D3DSAMP_MINFILTER
        D3DTEXF_POINT,    // D3DSAMP_MAGFILTER
        D3DTEXF_NONE,     // D3DSAMP_MIPFILTER
        D3DTADDRESS_WRAP, // D3DSAMP_ADDRESSU
        D3DTADDRESS_WRAP, // D3DSAMP_ADDRESSV
        FALSE,            // D3DSAMP_SRGBTEXTURE
    };
    static_assert(sizeof(kSamp0Keys) / sizeof(kSamp0Keys[0]) == sizeof(kSamp0Defaults) / sizeof(kSamp0Defaults[0]),
                  "kSamp0Keys/kSamp0Defaults length mismatch");

    static const uint8_t* getStateManagerBytes() {
        if (!g_rendBase) return nullptr;
        return *reinterpret_cast<const uint8_t* volatile*>(
            g_rendBase + proffsets::renddx9::kGlobal_StateManager);
    }

    static bool readSmCell(const uint8_t* sm, uintptr_t blockOff, uint32_t index, uint32_t maxIndex, uint32_t& outVal) {
        if (!sm || index >= maxIndex) return false;
        const uint8_t* cell = sm + blockOff + 4u + static_cast<uintptr_t>(index) * 16u;
        const uint8_t flags = cell[12];
        if ((flags & 4u) == 0u) return false;
        outVal = *reinterpret_cast<const uint32_t*>(cell);
        return true;
    }

    IDirect3DDevice9* dev = nullptr;
    bool pureDevice = false;
    IDirect3DVertexShader9* prevVs = nullptr;
    bool ownVs = false;
    IDirect3DPixelShader9* prevPs = nullptr;
    bool ownPs = false;
    IDirect3DVertexDeclaration9* prevDecl = nullptr;
    bool ownDecl = false;
    DWORD prevFvf = 0;
    bool haveFvf = false;
    IDirect3DVertexBuffer9* prevVb0 = nullptr;
    bool ownVb0 = false;
    UINT prevVb0Off = 0;
    UINT prevVb0Stride = 0;
    IDirect3DBaseTexture9* prevTex0 = nullptr;
    bool ownTex0 = false;
    DWORD prevRs[sizeof(kRsKeys) / sizeof(kRsKeys[0])] = {};
    DWORD prevTss0[sizeof(kTss0Keys) / sizeof(kTss0Keys[0])] = {};
    DWORD prevTss1ColorOp = D3DTOP_DISABLE;
    DWORD prevTss1AlphaOp = D3DTOP_DISABLE;
    DWORD prevSamp0[sizeof(kSamp0Keys) / sizeof(kSamp0Keys[0])] = {};

    explicit D3D9OverlayStateGuard(IDirect3DDevice9* d, IDirect3DTexture9* atlasTex) : dev(d) {
        D3DDEVICE_CREATION_PARAMETERS cp{};
        if (SUCCEEDED(dev->GetCreationParameters(&cp))) {
            pureDevice = (cp.BehaviorFlags & D3DCREATE_PUREDEVICE) != 0u;
        }
        const uint8_t* sm = getStateManagerBytes();

        if (!pureDevice && SUCCEEDED(dev->GetVertexShader(&prevVs))) {
            ownVs = (prevVs != nullptr);
        } else if (sm) {
            prevVs = *reinterpret_cast<IDirect3DVertexShader9* const*>(sm + proffsets::renddx9::kStateMgr_CurVsOff);
        }

        if (!pureDevice && SUCCEEDED(dev->GetPixelShader(&prevPs))) {
            ownPs = (prevPs != nullptr);
        } else if (sm) {
            prevPs = *reinterpret_cast<IDirect3DPixelShader9* const*>(sm + proffsets::renddx9::kStateMgr_CurPsOff);
        }

        if (!pureDevice && SUCCEEDED(dev->GetVertexDeclaration(&prevDecl))) {
            ownDecl = (prevDecl != nullptr);
        } else if (sm) {
            prevDecl = *reinterpret_cast<IDirect3DVertexDeclaration9* const*>(sm + proffsets::renddx9::kStateMgr_CurVDeclOff);
        }

        if (!pureDevice && SUCCEEDED(dev->GetFVF(&prevFvf))) {
            haveFvf = true;
        }

        if (!pureDevice && SUCCEEDED(dev->GetStreamSource(0, &prevVb0, &prevVb0Off, &prevVb0Stride))) {
            ownVb0 = (prevVb0 != nullptr);
        } else if (sm) {
            auto* vb = *reinterpret_cast<IDirect3DVertexBuffer9* const*>(sm + proffsets::renddx9::kStateMgr_StreamVBBaseOff);
            const uint32_t off = *reinterpret_cast<const uint32_t*>(sm + proffsets::renddx9::kStateMgr_StreamOffsetBaseOff);
            const uint32_t stride = *reinterpret_cast<const uint32_t*>(sm + proffsets::renddx9::kStateMgr_StreamStrideBaseOff);
            if (vb && off != 0xFFFFFFFFu && stride != 0xFFFFFFFFu) {
                prevVb0 = vb;
                prevVb0Off = off;
                prevVb0Stride = stride;
            }
        }

        if (!pureDevice && SUCCEEDED(dev->GetTexture(0, &prevTex0))) {
            ownTex0 = (prevTex0 != nullptr);
        } else if (sm) {
            uint32_t rawTex = 0;
            if (readSmCell(sm, proffsets::renddx9::kStateMgr_TexSlotsBaseOff, 0u, 16u, rawTex)) {
                prevTex0 = reinterpret_cast<IDirect3DBaseTexture9*>(static_cast<uintptr_t>(rawTex));
            }
        }

        for (size_t i = 0; i < sizeof(kRsKeys) / sizeof(kRsKeys[0]); ++i) {
            DWORD val = kRsDefaults[i];
            if (!pureDevice && SUCCEEDED(dev->GetRenderState(kRsKeys[i], &val))) {
                prevRs[i] = val;
            } else {
                uint32_t smVal = 0;
                if (readSmCell(sm, proffsets::renddx9::kStateMgr_RenderStatesOff,
                               static_cast<uint32_t>(kRsKeys[i]), 255u, smVal)) {
                    prevRs[i] = smVal;
                } else {
                    prevRs[i] = kRsDefaults[i];
                }
            }
        }
        for (size_t i = 0; i < sizeof(kTss0Keys) / sizeof(kTss0Keys[0]); ++i) {
            DWORD val = kTss0Defaults[i];
            if (!pureDevice && SUCCEEDED(dev->GetTextureStageState(0, kTss0Keys[i], &val))) {
                prevTss0[i] = val;
            } else if (kTss0Keys[i] == D3DTSS_TEXTURETRANSFORMFLAGS) {
                uint32_t smVal = 0;
                if (readSmCell(sm, proffsets::renddx9::kStateMgr_TtfBaseOff, 0u, 1u, smVal)) {
                    prevTss0[i] = smVal;
                } else {
                    prevTss0[i] = kTss0Defaults[i];
                }
            } else {
                prevTss0[i] = kTss0Defaults[i];
            }
        }
        if (pureDevice || FAILED(dev->GetTextureStageState(1, D3DTSS_COLOROP, &prevTss1ColorOp))) {
            prevTss1ColorOp = D3DTOP_DISABLE;
        }
        if (pureDevice || FAILED(dev->GetTextureStageState(1, D3DTSS_ALPHAOP, &prevTss1AlphaOp))) {
            prevTss1AlphaOp = D3DTOP_DISABLE;
        }
        for (size_t i = 0; i < sizeof(kSamp0Keys) / sizeof(kSamp0Keys[0]); ++i) {
            DWORD val = kSamp0Defaults[i];
            if (!pureDevice && SUCCEEDED(dev->GetSamplerState(0, kSamp0Keys[i], &val))) {
                prevSamp0[i] = val;
            } else {
                uint32_t smVal = 0;
                if (readSmCell(sm, proffsets::renddx9::kStateMgr_SamplersBaseOff,
                               static_cast<uint32_t>(kSamp0Keys[i]), 16u, smVal)) {
                    prevSamp0[i] = smVal;
                } else {
                    prevSamp0[i] = kSamp0Defaults[i];
                }
            }
        }

        dev->SetVertexShader(nullptr);
        dev->SetPixelShader(nullptr);
        dev->SetVertexDeclaration(nullptr);
        dev->SetFVF(kOverlayFvf);
        dev->SetTexture(0, atlasTex);

        dev->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
        dev->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 0x0Fu);
        dev->SetRenderState(D3DRS_CLIPPING, FALSE);

        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        dev->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
        dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
        dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);

        dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        dev->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    }

    ~D3D9OverlayStateGuard() {
        for (size_t i = 0; i < sizeof(kSamp0Keys) / sizeof(kSamp0Keys[0]); ++i) {
            dev->SetSamplerState(0, kSamp0Keys[i], prevSamp0[i]);
        }
        dev->SetTextureStageState(1, D3DTSS_ALPHAOP, prevTss1AlphaOp);
        dev->SetTextureStageState(1, D3DTSS_COLOROP, prevTss1ColorOp);
        for (size_t i = 0; i < sizeof(kTss0Keys) / sizeof(kTss0Keys[0]); ++i) {
            dev->SetTextureStageState(0, kTss0Keys[i], prevTss0[i]);
        }
        for (size_t i = 0; i < sizeof(kRsKeys) / sizeof(kRsKeys[0]); ++i) {
            dev->SetRenderState(kRsKeys[i], prevRs[i]);
        }

        dev->SetTexture(0, prevTex0);
        if (ownTex0 && prevTex0) prevTex0->Release();

        dev->SetStreamSource(0, prevVb0, prevVb0Off, prevVb0Stride);
        if (ownVb0 && prevVb0) prevVb0->Release();

        if (prevDecl) {
            dev->SetVertexDeclaration(prevDecl);
            if (ownDecl) prevDecl->Release();
        } else if (haveFvf) {
            dev->SetFVF(prevFvf);
        }

        dev->SetVertexShader(prevVs);
        if (ownVs && prevVs) prevVs->Release();

        dev->SetPixelShader(prevPs);
        if (ownPs && prevPs) prevPs->Release();
    }
};

inline void emitGlyphQuad(size_t& quadCount, char ch, int px, int py, int scale, D3DCOLOR color) {
    if (quadCount >= kMaxQuads) return;
    const unsigned char uc = static_cast<unsigned char>(ch);
    if (uc <= kGlyphFirst || uc > kGlyphLast) return;

    const size_t gi = static_cast<size_t>(uc - kGlyphFirst);
    const int col = static_cast<int>(gi % kAtlasCols);
    const int row = static_cast<int>(gi / kAtlasCols);
    const float u0 = static_cast<float>(col * kAtlasCellW + 1) / static_cast<float>(kAtlasW);
    const float v0 = static_cast<float>(row * kAtlasCellH + 1) / static_cast<float>(kAtlasH);
    const float u1 = static_cast<float>(col * kAtlasCellW + 1 + kGlyphW) / static_cast<float>(kAtlasW);
    const float v1 = static_cast<float>(row * kAtlasCellH + 1 + kGlyphH) / static_cast<float>(kAtlasH);

    // D3D9 half-pixel center offset ensures exact 1:1 texel-to-pixel alignment with D3DTEXF_POINT.
    const float x0 = static_cast<float>(px) - 0.5f;
    const float y0 = static_cast<float>(py) - 0.5f;
    const float x1 = x0 + static_cast<float>(kGlyphW * scale);
    const float y1 = y0 + static_cast<float>(kGlyphH * scale);

    OverlayVert* v = &g_verts[quadCount * 6u];
    v[0] = {x0, y0, 0.0f, 1.0f, color, u0, v0};
    v[1] = {x1, y0, 0.0f, 1.0f, color, u1, v0};
    v[2] = {x1, y1, 0.0f, 1.0f, color, u1, v1};
    v[3] = {x0, y0, 0.0f, 1.0f, color, u0, v0};
    v[4] = {x1, y1, 0.0f, 1.0f, color, u1, v1};
    v[5] = {x0, y1, 0.0f, 1.0f, color, u0, v1};
    ++quadCount;
}

bool drawWithBitmapFont(float vpW, float vpH, bool inGameNow) {
    IDirect3DDevice9* dev = getRendererDevice();
    if (!dev || !ensureBitmapAtlas(dev)) return false;

    // Integer scaling: crisp 1x at 720p-1440p, 2x at 4K (2160p), 3x at 6K+.
    const int scale = (vpH >= 3200.0f) ? 3 : ((vpH >= 1800.0f) ? 2 : 1);
    const int charAdv = kGlyphAdv * scale;
    const int lineStep = kLineStep * scale;
    const int shadowOff = scale;

    const int menuStartX = static_cast<int>(std::lround(vpH * 0.033f));
    const int menuStartY = static_cast<int>(std::lround(vpH * 0.232f));
    const int gameMarginX = static_cast<int>(std::lround(vpH * 0.016f));
    const int gameStartY = static_cast<int>(std::lround(vpH * 0.014f));
    const int vpWi = static_cast<int>(std::lround(vpW));

    size_t quadCount = 0;

    // Pass 1: 1px drop shadow quads (emitted before foreground so adjacent lines never clip glyphs)
    for (size_t i = 0; i < g_lineCount; ++i) {
        const BannerLine& ln = g_lines[i];
        const int lineW = static_cast<int>(ln.full.size()) * charAdv;
        int cx = inGameNow ? std::max(8, vpWi - gameMarginX - lineW) : menuStartX;
        const int cy = (inGameNow ? gameStartY : menuStartY) + static_cast<int>(i) * lineStep;
        for (size_t s = 0; s < ln.segCount; ++s) {
            for (char ch : ln.segs[s].text) {
                emitGlyphQuad(quadCount, ch, cx + shadowOff, cy + shadowOff, scale, kColShadow);
                cx += charAdv;
            }
        }
    }

    // Pass 2: foreground colored bitmap glyphs
    for (size_t i = 0; i < g_lineCount; ++i) {
        const BannerLine& ln = g_lines[i];
        const int lineW = static_cast<int>(ln.full.size()) * charAdv;
        int cx = inGameNow ? std::max(8, vpWi - gameMarginX - lineW) : menuStartX;
        const int cy = (inGameNow ? gameStartY : menuStartY) + static_cast<int>(i) * lineStep;
        for (size_t s = 0; s < ln.segCount; ++s) {
            const uint32_t col = ln.segs[s].color;
            for (char ch : ln.segs[s].text) {
                emitGlyphQuad(quadCount, ch, cx, cy, scale, col);
                cx += charAdv;
            }
        }
    }

    if (quadCount == 0) return true;

    bool usedPureDevice = false;
    {
        D3D9OverlayStateGuard guard(dev, g_atlasTex);
        usedPureDevice = guard.pureDevice;
        dev->DrawPrimitiveUP(D3DPT_TRIANGLELIST, static_cast<UINT>(quadCount * 2u),
                             g_verts, sizeof(OverlayVert));
    }

    if (!g_firstDrawLogged && g_logFn) {
        g_firstDrawLogged = true;
        g_logFn("status_overlay: first draw (backend=bitmap5x7 vp=%.0fx%.0f scale=%dx lines=%u in_game=%d pure_dev=%d)",
                vpW, vpH, scale, static_cast<unsigned>(g_lineCount), inGameNow ? 1 : 0, usedPureDevice ? 1 : 0);
    }
    return true;
}

// Fallback when texture creation fails transiently: unscaled (1.0x) native FontPorted.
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
        fnDraw(font, x, y, &s, ln.fallbackColor);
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

    if (!drawWithBitmapFont(vpW, vpH, inGameNow)) {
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
        copyTrunc(g_fallbackStatus.releaseChannel, sizeof(g_fallbackStatus.releaseChannel),
                  (fallbackVersion && std::strchr(fallbackVersion, '-') != nullptr) ? "beta" : "stable");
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
    g_deviceLost.store(true, std::memory_order_release);
}

void onDeviceReset() {
    g_probedDisplayDev = nullptr;
    g_atlasNextRetryTick = 0;
    g_deviceLost.store(false, std::memory_order_release);
}

void onDeviceDestroy() {
    g_probedDisplayDev = nullptr;
    g_deviceLost.store(true, std::memory_order_release);
    releaseAtlasResources();
}

void shutdownStatusOverlay() {
    restoreDeviceLifecycleHooks();
    releaseAtlasResources();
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
