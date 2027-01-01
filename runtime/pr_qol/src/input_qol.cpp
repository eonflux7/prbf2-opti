#include "input_qol.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "pr_offsets.h"
#include "window_hook.h"

namespace prqol {

namespace {

// Retail PRBF2 uses DirectInput8 (sizeof(DIDEVICEOBJECTDATA) == 20 with uAppData)
struct DIDeviceObjectData8 {
    DWORD dwOfs;
    DWORD dwData;
    DWORD dwTimeStamp;
    DWORD dwSequence;
    UINT_PTR uAppData;
};
static_assert(sizeof(DIDeviceObjectData8) == 20, "DIDEVICEOBJECTDATA8 must be 20 bytes on x86");

constexpr HRESULT kDI_OK = 0;
constexpr HRESULT kDI_BUFFEROVERFLOW = 1;
constexpr HRESULT kDIERR_NOTACQUIRED = static_cast<HRESULT>(0x8007000C);
constexpr HRESULT kDIERR_INPUTLOST = static_cast<HRESULT>(0x8007001E);

struct RawEvent {
    int32_t dx;
    int32_t dy;
    int32_t wheel;
    uint32_t buttonDownMask;
    uint32_t buttonUpMask;
    double timeMs;
    uint64_t seq;
};

uintptr_t g_exeBase = 0;
uintptr_t g_rendBase = 0;
bool g_kbdOverflowFix = false;
bool g_fixDroppedTaps = false;
bool g_fixAxisQuantization = false;
bool g_zoomSensScale = false;
float g_zoomSensCoeff = 0.0f;
float g_adsSensScale = 1.0f;
int g_hardwareCursorMode = -1; // -1 = auto/PRLauncher, 0 = force off, 1 = force on
LogFn g_logFn = nullptr;

CRITICAL_SECTION g_rawCs;
bool g_rawCsInit = false;
std::vector<RawEvent> g_incomingEvents;
std::vector<RawEvent> g_sampleQueue;
std::vector<RawEvent> g_peakQueue;
uint64_t g_nextSeq = 0;
uint64_t g_lastConsumedSeq = 0;
double g_pollTimeMs = 0.0;
double g_sampleTimeMs = 0.0;
double g_qpcFreqMs = 1.0;
int32_t g_wheelAccum = 0; // fractional wheel residual guarded by g_rawCs
uint32_t g_deferredBtnUpMask = 0;
uint8_t g_deferredKeyUp[256] = {};
uint32_t g_deferredKeyUpCount = 0;
const void* g_lastValidKbdHead = nullptr;
std::atomic<bool> g_pendingMouseFocusReset{false};
std::atomic<bool> g_mouseDeviceActive{false};
std::atomic<bool> g_diMouseAcquired{false};
std::atomic<uint32_t> g_suppressHeldBtnMask{0};
std::atomic<double> g_suppressArmTimeMs{0.0};
uint8_t g_prevMouseActive = 0;
bool g_pendingActiveReclaim = false;
std::atomic<bool> g_cursorClipped{false};
std::atomic<uint64_t> g_cursorClipApplies{0};
std::atomic<bool> g_rhooksCached{false};
std::atomic<bool> g_hwCursorOverrideApplied{false};
std::atomic<uint64_t> g_hwCursorClipYields{0};
std::atomic<uint64_t> g_hwCursorMenuLoadUnclips{0};
std::atomic<uint64_t> g_hwCursorOvershootSuppressed{0};

bool isRhooksLoaded() {
    if (g_rhooksCached.load(std::memory_order_acquire)) return true;
    if (GetModuleHandleA("rhooks.dll") != nullptr) {
        g_rhooksCached.store(true, std::memory_order_release);
        return true;
    }
    return false;
}

// Exact HUD state set driven by rhooks.dll's hardware OS cursor jump table (0x10006AB4):
// Spawn/Kit (1), Scoreboard cursor (12), Squad create/rename (13), Commander/Squad
// screens (15..21), and Commander/map cursor screens (25..27).
// Excludes 3D gameplay (0), Commorose (3..8, 30, 31), Spotted (6), Chat (14),
// and Commander artillery/UAV/supply targeting (22..24).
bool isRhooksOsCursorHudState(int hudState) {
    return hudState == 1 || hudState == 12 || hudState == 13 ||
           (hudState >= 15 && hudState <= 21) ||
           (hudState >= 25 && hudState <= 27);
}

bool isSwiffMenuActive() {
    if (!g_exeBase) return false;
    return *reinterpret_cast<void* volatile*>(g_exeBase + proffsets::exe::kGlobal_MenuLogic) != nullptr;
}

bool isHudMenuLoading() {
    if (!g_exeBase) return false;
    const auto* hudMgr = *reinterpret_cast<const uint8_t* volatile*>(
        g_exeBase + proffsets::exe::kGlobal_HudManager);
    if (!hudMgr) return false;
    return hudMgr[proffsets::exe::kHudMgr_MenuLoadingOff] != 0;
}

// Version-safe detection of active rhooks.dll hardware OS cursor:
// rhooks zeroes BF2HudManager::m_pointerWidth/Height (+0x154/+0x158) exclusively when
// HardwareMouseEnabled == 1 (vanilla PR sets 25.0f in generalhudsettings.con / 32.0f in ctor).
bool isRhooksHardwareCursorActiveIgnoringFocus() {
    if (!g_exeBase || !isRhooksLoaded() || isSwiffMenuActive()) return false;
    const auto* hudMgr = *reinterpret_cast<const uint8_t* volatile*>(
        g_exeBase + proffsets::exe::kGlobal_HudManager);
    if (!hudMgr) return false;
    if (hudMgr[proffsets::exe::kHudMgr_MenuLoadingOff] != 0) return false;
    const int hudState = *reinterpret_cast<const int*>(hudMgr + proffsets::exe::kHudMgr_ModeOff);
    if (!isRhooksOsCursorHudState(hudState)) return false;
    const float ptrW = *reinterpret_cast<const float*>(hudMgr + proffsets::exe::kHudMgr_PointerWidthOff);
    const float ptrH = *reinterpret_cast<const float*>(hudMgr + proffsets::exe::kHudMgr_PointerHeightOff);
    return ptrW == 0.0f && ptrH == 0.0f;
}

bool isRhooksHardwareCursorActive() {
    if (!isAppFocused()) return false;
    return isRhooksHardwareCursorActiveIgnoringFocus();
}

CursorPolicy queryCursorPolicy() {
    if (!isAppFocused()) {
        return CursorPolicy::ForceArrow;
    }
    if (isRhooksHardwareCursorActiveIgnoringFocus()) {
        return CursorPolicy::KeepCurrent;
    }
    if (isRawMouseRegistered() &&
        g_mouseDeviceActive.load(std::memory_order_relaxed) &&
        !isSwiffMenuActive() &&
        !isHudMenuLoading()) {
        return CursorPolicy::ForceHidden;
    }
    return CursorPolicy::PassThrough;
}

void armHeldButtonSuppression(uint32_t extraMask);

bool onMouseActivate(UINT mouseMsg) {
    if (!g_exeBase) return false;
    void* gameClient = *reinterpret_cast<void* volatile*>(
        g_exeBase + proffsets::exe::kGlobal_GameClient);
    if (!gameClient || isSwiffMenuActive() ||
        isRhooksHardwareCursorActiveIgnoringFocus() || isHudMenuLoading()) {
        return false;
    }
    uint32_t extraMask = 0;
    if (mouseMsg == WM_LBUTTONDOWN || mouseMsg == WM_LBUTTONDBLCLK) {
        extraMask = (1u << 0);
    } else if (mouseMsg == WM_RBUTTONDOWN || mouseMsg == WM_RBUTTONDBLCLK) {
        extraMask = (1u << 1);
    } else if (mouseMsg == WM_MBUTTONDOWN || mouseMsg == WM_MBUTTONDBLCLK) {
        extraMask = (1u << 2);
    }
    armHeldButtonSuppression(extraMask);
    return true;
}

void applyHardwareCursorOverrideIfReady() {
    if (g_hardwareCursorMode < 0) return;
    if (g_hwCursorOverrideApplied.load(std::memory_order_acquire)) return;
    if (!g_exeBase) return;

    // Wait until GameClient, BF2HudManager, OldConsole, and rhooks.dll are live so
    // mods/pr/init.con + settings/launcher.con have already executed.
    void* gameClient = *reinterpret_cast<void* volatile*>(
        g_exeBase + proffsets::exe::kGlobal_GameClient);
    void* hudMgr = *reinterpret_cast<void* volatile*>(
        g_exeBase + proffsets::exe::kGlobal_HudManager);
    void* oldConsole = *reinterpret_cast<void* volatile*>(
        g_exeBase + proffsets::exe::kGlobal_OldConsole);
    if (!gameClient || !hudMgr || !oldConsole) return;
    if (!isRhooksLoaded()) return;

    if (g_hwCursorOverrideApplied.exchange(true, std::memory_order_acq_rel)) return;
    registerMainThreadTickCallback(nullptr);

    using FnVc71StrCtor = void(__thiscall*)(void*);
    using FnVc71StrCtorCStr = void(__thiscall*)(void*, const char*);
    using FnVc71StrDtor = void(__thiscall*)(void*);
    using FnExecLine = void(__thiscall*)(void*, const void*, void*, bool, bool, bool, bool, bool);

    auto ctorEmpty = *reinterpret_cast<FnVc71StrCtor*>(g_exeBase + proffsets::exe::kIat_Vc71Str_Ctor);
    auto ctorCStr  = *reinterpret_cast<FnVc71StrCtorCStr*>(g_exeBase + proffsets::exe::kIat_Vc71Str_CtorCStr);
    auto dtorStr   = *reinterpret_cast<FnVc71StrDtor*>(g_exeBase + proffsets::exe::kIat_Vc71Str_Dtor);
    if (!ctorEmpty || !ctorCStr || !dtorStr) return;

    void** conVt = *reinterpret_cast<void***>(oldConsole);
    if (!conVt) return;
    auto fnExec = reinterpret_cast<FnExecLine>(conVt[proffsets::exe::kSlot_OldConsole_ExecLine]);
    if (!fnExec) return;

    const char* cmd = (g_hardwareCursorMode == 1) ? "pr.hardwaremouse 1" : "pr.hardwaremouse 0";
    alignas(4) uint8_t cmdBuf[0x1C] = {};
    alignas(4) uint8_t outBuf[0x1C] = {};
    ctorCStr(cmdBuf, cmd);
    ctorEmpty(outBuf);
    fnExec(oldConsole, cmdBuf, outBuf, false, false, false, true, true);
    dtorStr(outBuf);
    dtorStr(cmdBuf);

    if (g_logFn) {
        g_logFn("hardware_cursor: executed '%s' via OldConsole", cmd);
    }
}

void releaseCursorClip() {
    if (g_cursorClipped.exchange(false, std::memory_order_acq_rel)) {
        ClipCursor(nullptr);
    }
}

void updateCursorClip(bool mouseActive, uint32_t coopMode) {
    // Retail PRBF2 relies on DirectInput8 DISCL_EXCLUSIVE (m_mode == 0) to confine the OS
    // cursor while MouseDevice::m_active != 0. Reclaiming WM_INPUT via RegisterRawInputDevices
    // lifts dinput8's cursor capture, allowing the hidden cursor to drift onto adjacent monitors
    // on multi-monitor setups and unfocus the game on LMB click. Re-apply Win32 ClipCursor to
    // the game window's client rect whenever Raw Input owns an active exclusive MouseDevice.
    if (!mouseActive || coopMode != 0u || !isRawMouseRegistered() || !isAppFocused()) {
        releaseCursorClip();
        return;
    }
    // During the Esc "Menu is loading" transition (BF2HudManager+0xBF), rhooks.dll unclips
    // the cursor every 30Hz tick; yield cleanly instead of fighting over ClipCursor.
    if (isHudMenuLoading()) {
        if (g_cursorClipped.load(std::memory_order_acquire)) {
            g_hwCursorMenuLoadUnclips.fetch_add(1, std::memory_order_relaxed);
        }
        releaseCursorClip();
        return;
    }
    HWND hwnd = getGameHwnd();
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd) || GetForegroundWindow() != hwnd) {
        releaseCursorClip();
        return;
    }

    RECT client{};
    if (!GetClientRect(hwnd, &client) || client.right <= client.left || client.bottom <= client.top) {
        releaseCursorClip();
        return;
    }
    POINT tl{client.left, client.top};
    POINT br{client.right, client.bottom};
    if (!ClientToScreen(hwnd, &tl) || !ClientToScreen(hwnd, &br) || br.x <= tl.x || br.y <= tl.y) {
        releaseCursorClip();
        return;
    }

    const bool hwCursorActive = isRhooksHardwareCursorActive();
    RECT clip{tl.x, tl.y, br.x, br.y};
    // When rhooks.dll's hardware OS cursor owns a 2D HUD screen (Spawn/Squad/Commander), match
    // rhooks's exact full client rect (0px inset) so the cursor reaches screen edges and never
    // fights rhooks over ClipCursor. During 3D look and Commorose, keep a 2px safety margin so
    // edge clicks never hit window borders, auto-hide taskbars, or adjacent monitors.
    if (!hwCursorActive && (clip.right - clip.left) > 16 && (clip.bottom - clip.top) > 16) {
        clip.left += 2;
        clip.top += 2;
        clip.right -= 2;
        clip.bottom -= 2;
    }

    RECT curClip{};
    const bool alreadyClipped = g_cursorClipped.load(std::memory_order_acquire);
    const bool curMatches = GetClipCursor(&curClip) &&
                            curClip.left == clip.left && curClip.top == clip.top &&
                            curClip.right == clip.right && curClip.bottom == clip.bottom;
    if (hwCursorActive && curMatches) {
        if (!alreadyClipped) {
            g_cursorClipped.store(true, std::memory_order_release);
        }
        g_hwCursorClipYields.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!alreadyClipped || !curMatches) {
        if (ClipCursor(&clip)) {
            g_cursorClipped.store(true, std::memory_order_release);
            g_cursorClipApplies.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

// Delta-sigma fractional residual state for PlayerAction::set mouse-look axes (PIMouseLookX/Y)
double g_axisQuantRem[2] = {0.0, 0.0};
uint32_t g_axisIdleTicks[2] = {0, 0};

std::atomic<uint64_t> g_rawPacketCount{0};
std::atomic<uint64_t> g_rawAnyPacketCount{0};
std::atomic<uint64_t> g_kbdOverflowDrains{0};
std::atomic<uint64_t> g_zoomSensScaledCalls{0};
std::atomic<uint64_t> g_preservedMouseTaps{0};
std::atomic<uint64_t> g_preservedKeyTaps{0};
std::atomic<uint64_t> g_axisQuantAdjusted{0};
std::atomic<uint64_t> g_postPacerDrains{0};
std::atomic<uint64_t> g_preRenderDrains{0};

using FnMouseActivate = bool(__thiscall*)(void* thisPtr);
using FnMouseDeActivate = bool(__thiscall*)(void* thisPtr);
using FnMouseUpdate = void(__thiscall*)(void* thisPtr, float dt);
using FnMousePeakXY = void(__thiscall*)(void* thisPtr, float* outX, float* outY);
using FnKbdUpdate = void(__thiscall*)(void* thisPtr, float dt);
using FnKbdPushBack = void(__thiscall*)(void* listPtr, const DIDeviceObjectData8* ev);
using FnListClear = void(__thiscall*)(void* listPtr);
using FnSoldierGetMouseMod = float(__thiscall*)(void* soldier);
using FnPlayerActionSet = void(__thiscall*)(void* actionPtr, const void* playerInput);

FnMouseActivate g_origMouseActivate = nullptr;
FnMouseDeActivate g_origMouseDeActivate = nullptr;
FnMouseUpdate g_origMouseUpdate = nullptr;
FnMousePeakXY g_origMousePeakXY = nullptr;
FnKbdUpdate g_origKbdUpdate = nullptr;
FnSoldierGetMouseMod g_origSoldierMouseMod = nullptr;
FnPlayerActionSet g_origPlayerActionSet = nullptr;

double nowMs() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return static_cast<double>(li.QuadPart) / g_qpcFreqMs;
}

void flushRawMouseQueues() {
    g_deferredBtnUpMask = 0;
    if (g_rawCsInit) {
        EnterCriticalSection(&g_rawCs);
        g_incomingEvents.clear();
        g_sampleQueue.clear();
        g_peakQueue.clear();
        g_pollTimeMs = 0.0;
        g_sampleTimeMs = 0.0;
        g_wheelAccum = 0;
        LeaveCriticalSection(&g_rawCs);
    }
}

void armHeldButtonSuppression(uint32_t extraMask) {
    uint32_t mask = extraMask;
    if (GetAsyncKeyState(VK_LBUTTON) & 0x8000) mask |= (1u << 0);
    if (GetAsyncKeyState(VK_RBUTTON) & 0x8000) mask |= (1u << 1);
    if (GetAsyncKeyState(VK_MBUTTON) & 0x8000) mask |= (1u << 2);
    if (mask != 0) {
        g_suppressHeldBtnMask.fetch_or(mask, std::memory_order_acq_rel);
        g_suppressArmTimeMs.store(nowMs(), std::memory_order_release);
    }
}

bool isPureMotion(const RawEvent& ev) {
    return ev.wheel == 0 && ev.buttonDownMask == 0 && ev.buttonUpMask == 0;
}

void compactQueuePreserveButtons(std::vector<RawEvent>& q) {
    if (q.size() <= 1) return;
    size_t out = 0;
    for (size_t i = 0; i < q.size(); ++i) {
        const RawEvent& cur = q[i];
        if (out > 0 && isPureMotion(cur) && isPureMotion(q[out - 1])) {
            q[out - 1].dx += cur.dx;
            q[out - 1].dy += cur.dy;
            q[out - 1].timeMs = cur.timeMs;
            if (cur.seq > q[out - 1].seq) q[out - 1].seq = cur.seq;
        } else {
            q[out++] = cur;
        }
    }
    q.resize(out);
}

void processRawMouseData(const RAWMOUSE& m) {
    g_rawAnyPacketCount.fetch_add(1, std::memory_order_relaxed);
    RawEvent ev{};
    // On absolute-mode events (RDP/tablets/Steam Input/Wine virtual mouse), zero relative
    // motion instead of returning early so button clicks and scroll wheel are preserved.
    if ((m.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
        ev.dx = m.lLastX;
        ev.dy = m.lLastY;
    }
    ev.timeMs = nowMs();

    const USHORT bf = m.usButtonFlags;
    int32_t rawWheelDelta = 0;
    if (bf & RI_MOUSE_WHEEL) {
        rawWheelDelta = static_cast<int16_t>(m.usButtonData);
    }
    if (bf & RI_MOUSE_LEFT_BUTTON_DOWN)   ev.buttonDownMask |= (1u << 0);
    if (bf & RI_MOUSE_LEFT_BUTTON_UP)     ev.buttonUpMask   |= (1u << 0);
    if (bf & RI_MOUSE_RIGHT_BUTTON_DOWN)  ev.buttonDownMask |= (1u << 1);
    if (bf & RI_MOUSE_RIGHT_BUTTON_UP)    ev.buttonUpMask   |= (1u << 1);
    if (bf & RI_MOUSE_MIDDLE_BUTTON_DOWN) ev.buttonDownMask |= (1u << 2);
    if (bf & RI_MOUSE_MIDDLE_BUTTON_UP)   ev.buttonUpMask   |= (1u << 2);
    if (bf & RI_MOUSE_BUTTON_4_DOWN)      ev.buttonDownMask |= (1u << 3);
    if (bf & RI_MOUSE_BUTTON_4_UP)        ev.buttonUpMask   |= (1u << 3);
    if (bf & RI_MOUSE_BUTTON_5_DOWN)      ev.buttonDownMask |= (1u << 4);
    if (bf & RI_MOUSE_BUTTON_5_UP)        ev.buttonUpMask   |= (1u << 4);

    // Suppress held button DOWN events carried over from click-to-focus until UP arrives
    // (or safety expiry verifies the button is already released so nothing can ever wedge).
    uint32_t suppress = g_suppressHeldBtnMask.load(std::memory_order_relaxed);
    if (suppress != 0) {
        if (ev.buttonUpMask) {
            suppress = g_suppressHeldBtnMask.fetch_and(~ev.buttonUpMask, std::memory_order_acq_rel) &
                       ~ev.buttonUpMask;
        }
        if (suppress != 0 && (ev.timeMs - g_suppressArmTimeMs.load(std::memory_order_relaxed)) >= 250.0) {
            uint32_t stillDown = 0;
            if ((suppress & (1u << 0)) && (GetAsyncKeyState(VK_LBUTTON) & 0x8000)) stillDown |= (1u << 0);
            if ((suppress & (1u << 1)) && (GetAsyncKeyState(VK_RBUTTON) & 0x8000)) stillDown |= (1u << 1);
            if ((suppress & (1u << 2)) && (GetAsyncKeyState(VK_MBUTTON) & 0x8000)) stillDown |= (1u << 2);
            const uint32_t cleared = suppress & ~stillDown;
            if (cleared) {
                suppress = g_suppressHeldBtnMask.fetch_and(~cleared, std::memory_order_acq_rel) & ~cleared;
            }
        }
        ev.buttonDownMask &= ~suppress;
    }

    if (ev.dx == 0 && ev.dy == 0 && rawWheelDelta == 0 &&
        ev.buttonDownMask == 0 && ev.buttonUpMask == 0) {
        return;
    }

    EnterCriticalSection(&g_rawCs);
    if (rawWheelDelta != 0) {
        g_wheelAccum += rawWheelDelta;
        const int32_t notches = g_wheelAccum / WHEEL_DELTA;
        if (notches != 0) {
            ev.wheel = notches * WHEEL_DELTA;
            g_wheelAccum -= ev.wheel;
        }
    }
    if (ev.dx == 0 && ev.dy == 0 && ev.wheel == 0 &&
        ev.buttonDownMask == 0 && ev.buttonUpMask == 0) {
        LeaveCriticalSection(&g_rawCs);
        return;
    }

    const bool pure = isPureMotion(ev);
    if (pure && !g_incomingEvents.empty() && isPureMotion(g_incomingEvents.back()) &&
        (ev.timeMs - g_incomingEvents.back().timeMs) <= 0.5) {
        RawEvent& back = g_incomingEvents.back();
        back.dx += ev.dx;
        back.dy += ev.dy;
        back.timeMs = ev.timeMs;
    } else if (g_incomingEvents.size() < 4096) {
        g_incomingEvents.push_back(ev);
    } else {
        compactQueuePreserveButtons(g_incomingEvents);
        if (g_incomingEvents.size() < 4096 || (!pure && g_incomingEvents.size() < 8192)) {
            g_incomingEvents.push_back(ev);
        } else if (pure && !g_incomingEvents.empty() && isPureMotion(g_incomingEvents.back())) {
            g_incomingEvents.back().dx += ev.dx;
            g_incomingEvents.back().dy += ev.dy;
            g_incomingEvents.back().timeMs = ev.timeMs;
        }
    }
    LeaveCriticalSection(&g_rawCs);

    uint64_t prev = g_rawPacketCount.fetch_add(1, std::memory_order_relaxed);
    if (prev == 0 && g_logFn) {
        g_logFn("raw_input: first WM_INPUT mouse packet received (dx=%d dy=%d btnDown=0x%x)",
                ev.dx, ev.dy, ev.buttonDownMask);
    }
}

void onRawInput(HRAWINPUT hRawInput) {
    // Fast single-syscall path for standard mouse RAWINPUT packets (40 bytes on x86);
    // only query required size and allocate heap buffer if the packet exceeds 128 bytes.
    constexpr UINT kMinMouseRawSize = static_cast<UINT>(sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE));
    alignas(8) uint8_t stackBuf[128];
    std::vector<uint8_t> heapBuf;
    uint8_t* buf = stackBuf;
    UINT size = sizeof(stackBuf);
    UINT copied = GetRawInputData(hRawInput, RID_INPUT, stackBuf, &size, sizeof(RAWINPUTHEADER));
    if (copied == static_cast<UINT>(-1)) {
        UINT reqSize = 0;
        if (GetRawInputData(hRawInput, RID_INPUT, nullptr, &reqSize, sizeof(RAWINPUTHEADER)) != 0 ||
            reqSize < kMinMouseRawSize) {
            return;
        }
        heapBuf.resize(reqSize);
        buf = heapBuf.data();
        copied = GetRawInputData(hRawInput, RID_INPUT, buf, &reqSize, sizeof(RAWINPUTHEADER));
        if (copied == static_cast<UINT>(-1) || copied < kMinMouseRawSize) {
            return;
        }
    } else if (copied < kMinMouseRawSize) {
        return;
    }
    const auto* ri = reinterpret_cast<const RAWINPUT*>(buf);
    if (ri->header.dwType != RIM_TYPEMOUSE) return;
    processRawMouseData(ri->data.mouse);
}

void onFocusChanged(bool focused, HWND) {
    if (!focused) {
        releaseCursorClip();
        g_pendingMouseFocusReset.store(true, std::memory_order_release);
        g_suppressHeldBtnMask.store(0, std::memory_order_release);
        g_prevMouseActive = 0;
        g_pendingActiveReclaim = false;
        std::memset(g_deferredKeyUp, 0, sizeof(g_deferredKeyUp));
        g_deferredKeyUpCount = 0;
        g_lastValidKbdHead = nullptr;
        g_axisQuantRem[0] = 0.0;
        g_axisQuantRem[1] = 0.0;
        g_axisIdleTicks[0] = 0;
        g_axisIdleTicks[1] = 0;
        flushRawMouseQueues();
    } else {
        armHeldButtonSuppression(0);
    }
}

void pruneConsumedPeakLocked() {
    size_t drop = 0;
    while (drop < g_peakQueue.size() && g_peakQueue[drop].seq <= g_lastConsumedSeq) {
        ++drop;
    }
    if (drop > 0) {
        g_peakQueue.erase(g_peakQueue.begin(),
                          g_peakQueue.begin() + static_cast<ptrdiff_t>(drop));
    }
}

void transferIncomingRawEventsLocked() {
    if (g_incomingEvents.empty()) return;
    const bool mouseActive = g_mouseDeviceActive.load(std::memory_order_relaxed);
    if (!mouseActive) {
        g_incomingEvents.clear();
        return;
    }
    if (g_sampleQueue.size() > 1024) {
        compactQueuePreserveButtons(g_sampleQueue);
    }
    pruneConsumedPeakLocked();
    // Never compact g_peakQueue across g_lastConsumedSeq: while in a vehicle/chopper or menu,
    // peakXYAxis is not called, so compacting would merge old already-consumed deltas into a newer
    // seq and replay a burst of stale mouse motion on the first frame back on foot. Match retail
    // MouseDevice::update(0)'s 256-entry cap by dropping stale backlog cleanly.
    if (g_peakQueue.size() > 256) {
        g_peakQueue.clear();
    }
    for (auto ev : g_incomingEvents) {
        ev.seq = ++g_nextSeq;
        g_sampleQueue.push_back(ev);
        if (g_peakQueue.size() < 256) {
            g_peakQueue.push_back(ev);
        }
    }
    g_incomingEvents.clear();
}

void* getActiveControlMap() {
    if (!g_exeBase) return nullptr;
    void* mgr = *reinterpret_cast<void**>(g_exeBase + 0x5FFCB4); // ds:0x009FFCB4
    if (!mgr) return nullptr;
    auto** vt = *reinterpret_cast<void***>(mgr);
    using FnGetActive = void*(__thiscall*)(void*);
    return reinterpret_cast<FnGetActive>(vt[0x34 / 4])(mgr);
}

float controlMapGetAxisScale(void* map, int axis) {
    auto** vt = *reinterpret_cast<void***>(map);
    using Fn = float(__thiscall*)(void*, int);
    return reinterpret_cast<Fn>(vt[0x9C / 4])(map, axis);
}

float controlMapGetMouseSens(void* map) {
    auto** vt = *reinterpret_cast<void***>(map);
    using Fn = float(__thiscall*)(void*);
    return reinterpret_cast<Fn>(vt[0x8C / 4])(map);
}

bool controlMapGetInvertMouse(void* map) {
    auto** vt = *reinterpret_cast<void***>(map);
    using Fn = bool(__thiscall*)(void*);
    return reinterpret_cast<Fn>(vt[0x84 / 4])(map);
}

float controlMapGetYawFactor(void* map) {
    auto** vt = *reinterpret_cast<void***>(map);
    using Fn = float(__thiscall*)(void*);
    return reinterpret_cast<Fn>(vt[0xA8 / 4])(map); // ControlMap::getYawFactor (0x006B0D10: flds 0x68(%ecx))
}

float controlMapGetPitchFactor(void* map) {
    auto** vt = *reinterpret_cast<void***>(map);
    using Fn = float(__thiscall*)(void*);
    return reinterpret_cast<Fn>(vt[0xAC / 4])(map); // ControlMap::getPitchFactor (0x006B0D20: flds 0x6C(%ecx))
}

bool isHudPointerActive() {
    if (!g_exeBase) return false;
    uint8_t* hudMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_HudManager);
    if (!hudMgr) return false;
    return hudMgr[proffsets::exe::kHudMgr_PointerEnabledOff] != 0;
}

// Computes the pre-wire aim scale ratio (finalMod / retailMod, clamped to [0.04, 1.0]) for the
// local human infantry soldier. Applying this scalar to PIMouseLookX/Y BEFORE PlayerAction::set
// (and identically in MouseDevice::peakXYAxis for render-frame interpolation) ensures the dedicated
// server (PRBF2_w32ded.exe), local 30Hz prediction, and render-frame camera all integrate the exact
// same rotation — eliminating MP server aim desync while strictly preserving retail's fairness
// ceiling (finalMod <= retailMod, so deployed LMGs / heavy AT can never turn faster than retail PR).
float computeLocalInfantryAimScale() {
    if (!g_exeBase || !g_origSoldierMouseMod) return 1.0f;
    if (!g_zoomSensScale && g_adsSensScale >= 0.9999f) return 1.0f;
    if (isHudPointerActive()) return 1.0f;

    void* pm = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_PlayerManager);
    if (!pm) return 1.0f;
    auto** pmVt = *reinterpret_cast<void***>(pm);
    using FnGetPtr = void*(__thiscall*)(void*);
    void* player = reinterpret_cast<FnGetPtr>(pmVt[0x30 / 4])(pm); // getLocalHumanPlayer
    if (!player) return 1.0f;

    auto** plVt = *reinterpret_cast<void***>(player);
    using FnGetBool = uint8_t(__thiscall*)(void*);
    if (reinterpret_cast<FnGetBool>(plVt[0x68 / 4])(player) == 0) return 1.0f; // !isAlive

    void* cam = reinterpret_cast<FnGetPtr>(plVt[0x17C / 4])(player); // getCamera
    if (!cam) return 1.0f;

    // Match BF2FrameInterpolator::interpolate: camera parent must be a CID_SoldierTemplate
    // (covers on-foot infantry and open-seat passengers with hand weapons; excludes vehicle
    // drivers/pilots/turrets and free camera).
    const uint32_t iidObj =
        *reinterpret_cast<const uint32_t*>(g_exeBase + proffsets::exe::kGlobal_IID_IObject);
    auto** camVt = *reinterpret_cast<void***>(cam);
    using FnQI = void*(__thiscall*)(void*, uint32_t);
    void* camObj = reinterpret_cast<FnQI>(camVt[0x0C / 4])(cam, iidObj);
    if (!camObj) return 1.0f;

    void* soldier = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(camObj) + 0x28);
    if (!soldier) return 1.0f;
    auto* s = static_cast<uint8_t*>(soldier);
    void* tmpl = *reinterpret_cast<void* const*>(s + 0x14);
    if (!tmpl) return 1.0f;
    auto** tVt = *reinterpret_cast<void***>(tmpl);
    using FnGetCid = uint32_t(__thiscall*)(void*);
    const uint32_t cidSoldier = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_CID_SoldierTemplate);
    if (reinterpret_cast<FnGetCid>(tVt[0x10 / 4])(tmpl) != cidSoldier) return 1.0f;

    const float retailMod = g_origSoldierMouseMod(soldier);
    if (!(retailMod > 1e-5f)) return 1.0f;

    using FnGetFloat = float(__thiscall*)(void*);
    const float playerFov = reinterpret_cast<FnGetFloat>(plVt[0x8C / 4])(player);
    const float activeFov = reinterpret_cast<FnGetFloat>(camVt[0x58 / 4])(cam);
    if (!(playerFov > 0.01f && playerFov < 3.1f && activeFov > 0.1f && activeFov < 3.1f)) {
        return 1.0f;
    }

    // Detect active weapon zoom state via IItemContainer (+0x158) -> getItem(m_activeItemIndex +0x1E0)
    // -> queryInterface(IID_IWeaponObject) -> IWeaponObject::getZoom() (+0x108).
    bool isZoomed = (activeFov > playerFov + 0.01f);
    if (!isZoomed && g_adsSensScale < 0.9999f) {
        const int activeIdx = *reinterpret_cast<int*>(s + 0x1E0);
        void* item = nullptr;
        if (activeIdx >= 0) {
            uint8_t* itemCont = s + 0x158;
            auto** itemVt = *reinterpret_cast<void***>(itemCont);
            using FnGetItem = void*(__thiscall*)(void*, int);
            item = reinterpret_cast<FnGetItem>(itemVt[0x14 / 4])(itemCont, activeIdx);
        }
        if (item) {
            const uint32_t iidWeapon =
                *reinterpret_cast<uint32_t*>(g_exeBase + proffsets::exe::kGlobal_IID_IWeaponObject);
            auto** objVt = *reinterpret_cast<void***>(item);
            void* weapon = reinterpret_cast<FnQI>(objVt[0x0C / 4])(item, iidWeapon);
            if (weapon) {
                auto** weapVt = *reinterpret_cast<void***>(weapon);
                using FnGetZoom = int(__thiscall*)(void*);
                isZoomed = (reinterpret_cast<FnGetZoom>(weapVt[0x108 / 4])(weapon) != 0);
            }
        }
    }

    // Retail PR hipfire baseline is (activeFov > 1.0f) ? (1.0f / activeFov) : 1.0f (= 0.90909 for 1.1 rad).
    const float baseMod = (activeFov > 1.0f) ? (1.0f / activeFov) : 1.0f;

    float fovScale = 1.0f;
    if (g_zoomSensScale && activeFov > playerFov + 0.01f) {
        const double tCur = std::tan(0.5 * static_cast<double>(playerFov));
        const double tBase = std::tan(0.5 * static_cast<double>(activeFov));
        if (tCur > 1e-6 && tBase > 1e-6) {
            double ratio = 1.0;
            if (g_zoomSensCoeff <= 0.001f) {
                // 0% Monitor Distance = true focal-length scaling: tan(cur/2) / tan(base/2)
                ratio = tCur / tBase;
            } else {
                // BF4-style Monitor Distance Coefficient c (1.0 = linear FOV, 1.33 = 133% 4:3 USA)
                const double c = static_cast<double>(g_zoomSensCoeff);
                ratio = std::atan(c * tCur) / std::atan(c * tBase);
            }
            fovScale = std::clamp(static_cast<float>(ratio), 0.04f, 1.0f);
        }
    }

    const float adsMul = isZoomed ? g_adsSensScale : 1.0f;
    const float desiredMod = baseMod * fovScale * adsMul;

    // Fairness ceiling: never exceed retail PR turn speed (preserves deployed LMG / heavy AT limits).
    const float finalMod = (desiredMod < retailMod) ? desiredMod : retailMod;
    if (finalMod >= retailMod - 1e-5f) {
        return 1.0f;
    }
    g_zoomSensScaledCalls.fetch_add(1, std::memory_order_relaxed);
    return std::clamp(finalMod / retailMod, 0.04f, 1.0f);
}

// Intercepts local 30 Hz input packing in GameClient::sampleInput (0x005C0361, MP client) and
// GameServer::processLocalPlayersInputs (0x004C984E, SP/listen server) -> PlayerAction::set (0x005BC890).
// Applies pre-wire infantry zoom/ADS sensitivity scaling (keeping client & server bit-identical)
// and optional delta-sigma rounding on PIMouseLookX/Y to eliminate retail _ftol2 truncation loss.
void __fastcall hookSampleInputActionSet(void* actionPtr, void* /*edx*/, const void* playerInput) {
    if (g_origPlayerActionSet) {
        g_origPlayerActionSet(actionPtr, playerInput);
    }
    if (!actionPtr || !playerInput || isHudPointerActive()) {
        g_axisQuantRem[0] = 0.0;
        g_axisQuantRem[1] = 0.0;
        g_axisIdleTicks[0] = 0;
        g_axisIdleTicks[1] = 0;
        return;
    }

    const float aimScale = computeLocalInfantryAimScale();
    const bool applyAimScale = (aimScale < 0.9999f);
    if (!g_fixAxisQuantization && !applyAimScale) {
        return;
    }

    constexpr double kAxisScale = 2048.0;
    constexpr double kInvAxisScale = 1.0 / 2048.0;
    constexpr double kHalfStep = 0.5 / 2048.0;

    const auto* inp = static_cast<const uint8_t*>(playerInput);
    const uint32_t mapLow = *reinterpret_cast<const uint32_t*>(inp + 0x100);
    const auto* inputs = reinterpret_cast<const float*>(inp);
    auto* mAxis = reinterpret_cast<int16_t*>(static_cast<uint8_t*>(actionPtr) + 0x04);

    // Axis 4 = PIMouseLookX (+0x0C), Axis 5 = PIMouseLookY (+0x0E)
    for (int i = 0; i < 2; ++i) {
        const int axis = 4 + i;
        if ((mapLow & (1u << axis)) == 0) {
            g_axisQuantRem[i] = 0.0;
            g_axisIdleTicks[i] = 0;
            continue;
        }
        const float rawF = inputs[axis];
        if (!std::isfinite(rawF)) {
            g_axisQuantRem[i] = 0.0;
            g_axisIdleTicks[i] = 0;
            continue;
        }
        const double v = static_cast<double>(rawF) * static_cast<double>(aimScale);
        if (!g_fixAxisQuantization) {
            double scaled = std::clamp(v * kAxisScale, -32767.0, 32767.0);
            mAxis[axis] = static_cast<int16_t>(scaled);
            continue;
        }
        if (std::fabs(v) < 1e-9) {
            if (++g_axisIdleTicks[i] >= 4) {
                g_axisQuantRem[i] = 0.0;
            }
            continue;
        }
        g_axisIdleTicks[i] = 0;

        const double vAdj = v + g_axisQuantRem[i];
        double scaled = vAdj * kAxisScale;
        bool saturated = false;
        if (scaled > 32767.0) {
            scaled = 32767.0;
            saturated = true;
        } else if (scaled < -32767.0) {
            scaled = -32767.0;
            saturated = true;
        }

        const int16_t q = static_cast<int16_t>(std::llround(scaled));
        const int16_t origQ = mAxis[axis];
        if (q != origQ) {
            mAxis[axis] = q;
            g_axisQuantAdjusted.fetch_add(1, std::memory_order_relaxed);
        }
        if (saturated) {
            g_axisQuantRem[i] = 0.0;
        } else {
            double newRem = vAdj - static_cast<double>(q) * kInvAxisScale;
            g_axisQuantRem[i] = std::clamp(newRem, -kHalfStep, kHalfStep);
        }
    }
}

void __fastcall hookMousePeakXYAxis(void* thisPtr, void* /*edx*/, float* outX, float* outY) {
    float x = 0.0f;
    float y = 0.0f;

    if (!isRawMouseRegistered()) {
        if (g_origMousePeakXY) g_origMousePeakXY(thisPtr, &x, &y);
    } else {
        // Drain any WM_INPUT reports that arrived during the simulation/object-update phase so the
        // rendered camera reflects the freshest mouse deltas right before bf2Render->render().
        const uint32_t fresh = drainPendingRawInputMessages();
        if (fresh > 0) {
            g_preRenderDrains.fetch_add(fresh, std::memory_order_relaxed);
        }

        // Match retail MouseDevice::peakXYAxis (0x006D8200): drain the peak queue and sum ONLY
        // events whose sequence number is strictly greater than m_lastConsumedSeq (0x100(%esi)).
        // This prevents double-counting deltas already applied by MouseDevice::update(dt) on
        // 30Hz simulation tick frames (which otherwise caused snap-back and 1px oscillation).
        double rx = 0.0;
        double ry = 0.0;
        EnterCriticalSection(&g_rawCs);
        transferIncomingRawEventsLocked();
        for (const auto& ev : g_peakQueue) {
            if (ev.seq > g_lastConsumedSeq) {
                rx += static_cast<double>(ev.dx);
                ry += static_cast<double>(ev.dy);
            }
        }
        g_peakQueue.clear();
        LeaveCriticalSection(&g_rawCs);

        x = static_cast<float>(rx);
        y = static_cast<float>(ry);

        void* map = getActiveControlMap();
        if (map) {
            x = controlMapGetAxisScale(map, 0) * x;
            x = controlMapGetMouseSens(map) * x;
            y = controlMapGetAxisScale(map, 1) * y;
            y = controlMapGetMouseSens(map) * y;
            // Match ControlMap::axisToAxis (0x006AE858) yaw/pitch factor parity so render-frame
            // interpolation and 30Hz simulation ticks agree when yawFactor != pitchFactor.
            const float yawF = controlMapGetYawFactor(map);
            const float pitchF = controlMapGetPitchFactor(map);
            if (yawF > pitchF && pitchF > 0.0f) {
                x *= (yawF / pitchF);
            }
            if (pitchF > yawF && yawF > 0.0f) {
                y *= (pitchF / yawF);
            }
            if (controlMapGetInvertMouse(map)) {
                y = -y;
            }
        }
    }

    const float aimScale = computeLocalInfantryAimScale();
    if (aimScale < 0.9999f) {
        x *= aimScale;
        y *= aimScale;
    }

    if (outX) *outX = x;
    if (outY) *outY = y;
}

bool __fastcall hookMouseActivate(void* thisPtr, void* /*edx*/) {
    auto* self = static_cast<uint8_t*>(thisPtr);
    void* diDev = *reinterpret_cast<void**>(self + 0xD0);
    if (!diDev) return false;
    if (isRawMouseRegistered()) {
        if (self[0x30] == 0) {
            if (!isAppFocused()) {
                syncFocusFromForeground();
            }
            if (isAppFocused()) {
                self[0x30] = 1;
                g_mouseDeviceActive.store(true, std::memory_order_relaxed);
                ensureRawMouseRegistered(false);
            }
        }
        return true;
    }
    const bool r = g_origMouseActivate ? g_origMouseActivate(thisPtr) : false;
    const bool active = (self[0x30] != 0);
    g_mouseDeviceActive.store(active, std::memory_order_relaxed);
    if (active) {
        g_diMouseAcquired.store(true, std::memory_order_release);
    }
    return r;
}

bool __fastcall hookMouseDeActivate(void* thisPtr, void* /*edx*/) {
    auto* self = static_cast<uint8_t*>(thisPtr);
    void* diDev = *reinterpret_cast<void**>(self + 0xD0);
    if (!diDev) return false;
    const bool wasActive = (self[0x30] != 0);
    if (isRawMouseRegistered() && !g_diMouseAcquired.load(std::memory_order_acquire)) {
        if (wasActive) {
            self[0x30] = 0;
            g_mouseDeviceActive.store(false, std::memory_order_relaxed);
            if (g_exeBase) {
                auto fnClear = reinterpret_cast<FnListClear>(g_exeBase + 0x060320); // 0x00460320
                fnClear(self + 0xD8);
            }
            *reinterpret_cast<uint32_t*>(self + 0x10) = 0;
            *reinterpret_cast<uint32_t*>(self + 0x14) = 0;
            auto* axesClr = reinterpret_cast<float*>(self + 0x18);
            axesClr[0] = 0.0f;
            axesClr[1] = 0.0f;
            axesClr[2] = 0.0f;
            axesClr[3] = 0.0f;
            flushRawMouseQueues();
            releaseCursorClip();
        }
        return true;
    }
    const bool r = g_origMouseDeActivate ? g_origMouseDeActivate(thisPtr) : false;
    g_diMouseAcquired.store(false, std::memory_order_release);
    g_mouseDeviceActive.store(self[0x30] != 0, std::memory_order_relaxed);
    if (wasActive) {
        flushRawMouseQueues();
        releaseCursorClip();
    }
    return r;
}

void __fastcall hookMouseUpdate(void* thisPtr, void* /*edx*/, float dt) {
    if (!isRawMouseRegistered()) {
        if (g_origMouseUpdate) {
            g_origMouseUpdate(thisPtr, dt);
            auto* self = static_cast<uint8_t*>(thisPtr);
            if (self[0x30] != 0) {
                g_diMouseAcquired.store(true, std::memory_order_release);
            }
        }
        return;
    }

    auto* self = static_cast<uint8_t*>(thisPtr);
    if (dt <= 0.0f) {
        syncFocusFromForeground();
    }
    // Clear live MouseDevice button/axis state after focus loss so holding LMB/RMB/M4/M5 across
    // Alt-Tab or overlay focus theft can never stick a button DOWN (Raw Input bypasses DIERR_INPUTLOST).
    if (g_pendingMouseFocusReset.exchange(false, std::memory_order_acq_rel)) {
        *reinterpret_cast<uint32_t*>(self + 0x10) = 0;
        *reinterpret_cast<uint32_t*>(self + 0x14) = 0;
        auto* axesClr = reinterpret_cast<float*>(self + 0x18);
        axesClr[0] = 0.0f;
        axesClr[1] = 0.0f;
        axesClr[2] = 0.0f;
        axesClr[3] = 0.0f;
        flushRawMouseQueues();
    }
    uint8_t curActive = self[0x30];
    const uint32_t coopMode = *reinterpret_cast<const uint32_t*>(self + 0x08); // 0 = IDM_EXCLUSIVE
    g_mouseDeviceActive.store(curActive != 0, std::memory_order_relaxed);
    if (dt <= 0.0f) {
        updateCursorClip(curActive != 0, coopMode);
    }
    if (curActive != 0 && g_prevMouseActive == 0) {
        g_pendingActiveReclaim = true;
        // Flush stale menu/spawn-map state so returning to active 3D look never fires a ghost click or jerk.
        *reinterpret_cast<uint32_t*>(self + 0x10) = 0;
        *reinterpret_cast<uint32_t*>(self + 0x14) = 0;
        auto* axesClr = reinterpret_cast<float*>(self + 0x18);
        axesClr[0] = 0.0f;
        axesClr[1] = 0.0f;
        axesClr[2] = 0.0f;
        axesClr[3] = 0.0f;
        flushRawMouseQueues();
    }
    g_prevMouseActive = curActive;
    if (curActive == 0) return; // !m_active
    void* diDev = *reinterpret_cast<void**>(self + 0xD0);
    if (!diDev) return; // !m_device

    if (dt > 0.0f) {
        // Equivalent to MouseDevice::updateSamples(dt) driven by high-precision Raw Input queue
        auto* buttons = reinterpret_cast<uint32_t*>(self + 0x10);
        auto* prevButtons = reinterpret_cast<uint32_t*>(self + 0x14);
        auto* axes = reinterpret_cast<float*>(self + 0x18);
        auto* btnLatency = reinterpret_cast<float*>(self + 0x48);

        axes[0] = 0.0f;
        axes[1] = 0.0f;
        axes[2] = 0.0f;
        axes[3] = 0.0f;
        *prevButtons = *buttons;

        // Release any sub-tick latched button from the previous 30Hz tick now that
        // *prevButtons captured the latched DOWN state (preserving buttonReleased).
        const uint32_t prevDeferred = g_deferredBtnUpMask;
        if (prevDeferred) {
            *buttons &= ~prevDeferred;
            g_deferredBtnUpMask = 0;
        }
        const uint32_t heldBeforeTick = *buttons;
        uint32_t pressedThisTick = 0;
        uint32_t releasedAfterPressThisTick = 0;

        g_sampleTimeMs += static_cast<double>(dt) * 1000.0;

        EnterCriticalSection(&g_rawCs);
        size_t consumed = 0;
        while (consumed < g_sampleQueue.size()) {
            const RawEvent& ev = g_sampleQueue[consumed];
            if (ev.timeMs > g_sampleTimeMs) break;

            double ageSec = (g_pollTimeMs - ev.timeMs) * 0.001;
            if (ageSec < 0.0) ageSec = 0.0;
            float latency = static_cast<float>(ageSec <= 0.033333335 ? ageSec : 0.033333335);

            axes[0] += static_cast<float>(ev.dx);
            axes[1] += static_cast<float>(ev.dy);
            axes[2] += static_cast<float>(ev.wheel);

            if (ev.buttonDownMask) {
                for (unsigned i = 0; i < 8; ++i) {
                    uint32_t mask = (1u << i);
                    if (ev.buttonDownMask & mask) {
                        *buttons |= mask;
                        btnLatency[i] = latency;
                    }
                }
                pressedThisTick |= ev.buttonDownMask;
                releasedAfterPressThisTick &= ~ev.buttonDownMask;
            }
            if (ev.buttonUpMask) {
                *buttons &= ~ev.buttonUpMask;
                releasedAfterPressThisTick |= (ev.buttonUpMask & pressedThisTick);
            }
            g_lastConsumedSeq = ev.seq;
            *reinterpret_cast<uint32_t*>(self + 0x100) = static_cast<uint32_t>(ev.seq);
            ++consumed;
        }
        if (consumed > 0) {
            g_sampleQueue.erase(g_sampleQueue.begin(),
                                g_sampleQueue.begin() + static_cast<ptrdiff_t>(consumed));
            pruneConsumedPeakLocked();
        }
        LeaveCriticalSection(&g_rawCs);

        if (g_fixDroppedTaps) {
            // If a button was deferred-released on this tick AND freshly pressed again
            // (rapid semi-auto double-tap), clear *prevButtons so buttonPressed fires again.
            const uint32_t rapidRepress = prevDeferred & pressedThisTick;
            if (rapidRepress) {
                *prevButtons &= ~rapidRepress;
            }
            // If a button started UP and saw both DOWN and UP within this single 30Hz tick,
            // latch it DOWN for this 1 tick and defer the UP release to the next tick.
            const uint32_t swallowed = releasedAfterPressThisTick & ~heldBeforeTick & ~(*buttons);
            if (swallowed) {
                *buttons |= swallowed;
                g_deferredBtnUpMask |= swallowed;
                g_preservedMouseTaps.fetch_add(1, std::memory_order_relaxed);
            }
        }

        void* map = getActiveControlMap();
        if (map) {
            axes[0] = controlMapGetAxisScale(map, 0) * axes[0];
            axes[1] = controlMapGetAxisScale(map, 1) * axes[1];
            axes[2] = controlMapGetAxisScale(map, 2) * axes[2];
            axes[3] = controlMapGetAxisScale(map, 3) * axes[3];
        }
        // While rhooks.dll's hardware OS cursor owns the 2D HUD pointer, BF2HudManager::handleGameInput
        // still adds MouseDevice X/Y deltas (x40) onto ref2System->m_pointerX/Y right before rhooks
        // overwrites them from GetCursorPos(), causing a 1-tick hover overshoot on fast sweeps.
        // Zero X/Y axes here while preserving scroll wheel (axes[2]) and all mouse buttons.
        if (isRhooksHardwareCursorActive()) {
            if (axes[0] != 0.0f || axes[1] != 0.0f) {
                axes[0] = 0.0f;
                axes[1] = 0.0f;
                g_hwCursorOvershootSuppressed.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return;
    }

    applyHardwareCursorOverrideIfReady();

    // Poll phase (dt <= 0.0f): drain any WM_INPUT packets that arrived during frame_pacer sleep
    // (BF2::handleInGameWinMessages pumps PeekMessage BEFORE mainLoop's frame pacer wait!),
    // then transfer incoming events into sample & peak accumulators.
    const uint32_t postPacerFresh = drainPendingRawInputMessages();
    if (postPacerFresh > 0) {
        g_postPacerDrains.fetch_add(postPacerFresh, std::memory_order_relaxed);
    }

    double now = nowMs();

    // DirectInput8 registers its own hidden window for raw mouse input during MouseDevice init
    // AND again when re-acquiring after Alt-Tab. Reclaim WM_INPUT on first poll, whenever focus
    // or MouseDevice::m_active transitions back to active (+ a 250ms deferred reclaim in case
    // DirectInput re-acquires on a subsequent tick), and immediately if legacy Win32 mouse
    // messages arrive on gameHwnd while WM_INPUT packets are stalled.
    static bool s_reclaimedAfterInit = false;
    static uint32_t s_seenFocusEpoch = 0;
    static double s_deferredReclaimAtMs = 0.0;
    static double s_lastActivityCheckMs = 0.0;
    static double s_watchdogBackoffMs = 150.0;
    static uint64_t s_lastRawPkts = 0;
    static uint64_t s_lastLegacyAct = 0;

    const bool isFgGame = isAppFocused() && GetForegroundWindow() == getGameHwnd();
    const uint32_t curEpoch = getFocusGainEpoch();
    bool reclaimedNow = false;
    if (isFgGame && (!s_reclaimedAfterInit || curEpoch != s_seenFocusEpoch || g_pendingActiveReclaim)) {
        if (ensureRawMouseRegistered(true)) {
            reclaimedNow = true;
            s_reclaimedAfterInit = true;
            g_pendingActiveReclaim = false;
            s_seenFocusEpoch = curEpoch;
            s_deferredReclaimAtMs = now + 250.0;
            s_lastActivityCheckMs = now;
            s_watchdogBackoffMs = 150.0;
            s_lastRawPkts = g_rawAnyPacketCount.load(std::memory_order_relaxed);
            s_lastLegacyAct = getLegacyMouseActivity();
        }
    } else if (isFgGame && s_deferredReclaimAtMs > 0.0 && now >= s_deferredReclaimAtMs) {
        s_deferredReclaimAtMs = 0.0;
        if (!isRawMouseOwnedByGameWindow()) {
            reclaimedNow = ensureRawMouseRegistered(true);
        }
    } else if (isFgGame && now - s_lastActivityCheckMs >= s_watchdogBackoffMs) {
        s_lastActivityCheckMs = now;
        uint64_t curRaw = g_rawAnyPacketCount.load(std::memory_order_relaxed);
        uint64_t curLegacy = getLegacyMouseActivity();
        if (curRaw != s_lastRawPkts) {
            s_watchdogBackoffMs = 150.0;
        } else if (!isRawMouseOwnedByGameWindow() || curLegacy != s_lastLegacyAct) {
            // Raw input ownership lost or legacy mouse messages arriving while WM_INPUT is flat;
            // reclaim with exponential backoff so overlays/Wine never thrash registration.
            reclaimedNow = ensureRawMouseRegistered(true);
            s_watchdogBackoffMs = std::min(s_watchdogBackoffMs * 2.0, 1000.0);
        }
        s_lastRawPkts = curRaw;
        s_lastLegacyAct = curLegacy;
    }
    if (reclaimedNow) {
        updateCursorClip(true, coopMode);
    }

    if (g_pollTimeMs == 0.0) {
        g_sampleTimeMs = now;
    } else {
        g_sampleTimeMs = g_pollTimeMs;
    }
    g_pollTimeMs = now;

    // Keep retail m_pollTime / m_sampleTime fields populated without double->uint32 UB past 49.7d
    *reinterpret_cast<uint32_t*>(self + 0xCC) = static_cast<uint32_t>(static_cast<uint64_t>(g_sampleTimeMs));
    *reinterpret_cast<uint32_t*>(self + 0xC8) = static_cast<uint32_t>(static_cast<uint64_t>(g_pollTimeMs));

    EnterCriticalSection(&g_rawCs);
    transferIncomingRawEventsLocked();
    LeaveCriticalSection(&g_rawCs);
}

// VC7.1 std::list<DIDEVICEOBJECTDATA8> node layout verified at KeyboardDevice::updateCurrentState (0x006AE540)
struct KbdListNode {
    KbdListNode* next;
    KbdListNode* prev;
    DIDeviceObjectData8 ev;
};

// KeyboardDevice::update(float dt) non-destructive DI_BUFFEROVERFLOW drain + sub-tick key-tap preservation
void __fastcall hookKeyboardUpdate(void* thisPtr, void* /*edx*/, float dt) {
    auto* self = static_cast<uint8_t*>(thisPtr);
    if (self[0x220] == 0) return; // !m_active
    void* diDev = *reinterpret_cast<void**>(self + 0x218);
    if (!diDev) return; // !m_device

    if (dt > 0.0f) {
        if (!g_fixDroppedTaps) {
            g_origKbdUpdate(thisPtr, dt);
            return;
        }

        auto* head = *reinterpret_cast<KbdListNode**>(self + 0x10);
        bool headValid = false;
        if (head) {
            if (head == g_lastValidKbdHead) {
                headValid = true;
            } else if (isReadable(head, sizeof(KbdListNode))) {
                g_lastValidKbdHead = head;
                headValid = true;
            }
        }
        const bool listEmpty = (!headValid || !head->next || head->next == head);
        if (listEmpty && g_deferredKeyUpCount == 0) {
            g_origKbdUpdate(thisPtr, dt);
            return;
        }

        uint8_t* const keys = self + 0x18;
        uint8_t* const prevKeys = self + 0x118;

        // Read-only scan of the buffered events that updateCurrentState(dt) is about to consume
        // (matching retail unsigned 32-bit boundary arithmetic at 0x006AE56C..0x006AE598).
        uint8_t sawDown[256] = {};
        uint8_t sawUpAfterDown[256] = {};
        uint8_t heldBefore[256];
        for (int k = 0; k < 256; ++k) {
            heldBefore[k] = (keys[k] != 0 && g_deferredKeyUp[k] == 0) ? 1 : 0;
        }

        if (!listEmpty) {
            bool haveFirstTs = false;
            DWORD firstTs = 0;
            const DWORD spanMs = static_cast<DWORD>(static_cast<int32_t>(static_cast<double>(dt) * 1000.0));
            int guard = 0;
            for (KbdListNode* node = head->next;
                 node && node != head && guard < 2048;
                 node = node->next, ++guard) {
                if (!haveFirstTs) {
                    haveFirstTs = true;
                    firstTs = node->ev.dwTimeStamp;
                }
                // Wrap-safe unsigned modular comparison across 49.7-day GetTickCount rollover.
                if (static_cast<DWORD>(node->ev.dwTimeStamp - firstTs) >= spanMs) break;
                const DWORD ofs = node->ev.dwOfs;
                if (ofs < 255) {
                    const uint8_t down = static_cast<uint8_t>((node->ev.dwData >> 7) & 1u);
                    if (down) {
                        sawDown[ofs] = 1;
                        sawUpAfterDown[ofs] = 0;
                    } else if (sawDown[ofs]) {
                        sawUpAfterDown[ofs] = 1;
                    }
                }
            }
        }

        // Run retail updateCurrentState(dt): copies keys->prevKeys, applies events, frees list nodes cleanly.
        g_origKbdUpdate(thisPtr, dt);

        // Apply 1-tick deferred releases and sub-tick tap latching without interfering with held keys.
        for (int k = 0; k < 255; ++k) {
            if (g_deferredKeyUp[k]) {
                if (!sawDown[k]) {
                    keys[k] = 0;
                    g_deferredKeyUp[k] = 0;
                    if (g_deferredKeyUpCount > 0) --g_deferredKeyUpCount;
                } else {
                    // Rapid back-to-back tap: allow keyPressed to fire again on this tick.
                    prevKeys[k] = 0;
                    if (sawUpAfterDown[k] && keys[k] == 0) {
                        keys[k] = 1;
                        g_deferredKeyUp[k] = 1;
                        g_preservedKeyTaps.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        g_deferredKeyUp[k] = 0;
                        if (g_deferredKeyUpCount > 0) --g_deferredKeyUpCount;
                    }
                }
            } else if (!heldBefore[k] && sawDown[k] && sawUpAfterDown[k] && keys[k] == 0) {
                keys[k] = 1;
                g_deferredKeyUp[k] = 1;
                ++g_deferredKeyUpCount;
                g_preservedKeyTaps.fetch_add(1, std::memory_order_relaxed);
            }
        }
        return;
    }

    if (!g_kbdOverflowFix) {
        g_origKbdUpdate(thisPtr, dt);
        return;
    }

    auto** vt = *reinterpret_cast<void***>(diDev);
    using FnAcquire = HRESULT(STDMETHODCALLTYPE*)(void*);
    using FnGetDeviceData = HRESULT(STDMETHODCALLTYPE*)(void*, DWORD, DIDeviceObjectData8*, DWORD*, DWORD);
    auto fnAcquire = reinterpret_cast<FnAcquire>(vt[0x1C / 4]);
    auto fnGetDeviceData = reinterpret_cast<FnGetDeviceData>(vt[0x28 / 4]);

    auto fnListClear = reinterpret_cast<FnListClear>(g_exeBase + 0x060320); // 0x00460320
    auto fnListPushBack = reinterpret_cast<FnKbdPushBack>(g_exeBase + 0x2AE4C0); // 0x006AE4C0

    DIDeviceObjectData8 buf[256];
    for (int iter = 0; iter < 16; ++iter) {
        DWORD count = 256;
        HRESULT hr = fnGetDeviceData(diDev, sizeof(DIDeviceObjectData8), buf, &count, 0);
        if (hr == kDIERR_INPUTLOST || hr == kDIERR_NOTACQUIRED) {
            fnListClear(self + 0x0C);
            std::memset(self + 0x18, 0, 256);
            std::memset(g_deferredKeyUp, 0, sizeof(g_deferredKeyUp));
            g_deferredKeyUpCount = 0;
            if (fnAcquire(diDev) != kDI_OK) return;
            continue;
        }
        if (hr == kDI_OK || hr == kDI_BUFFEROVERFLOW) {
            if (count > 256u) count = 256u;
            for (DWORD i = 0; i < count; ++i) {
                if (buf[i].dwOfs < 255) {
                    fnListPushBack(self + 0x0C, &buf[i]);
                }
            }
            if (hr == kDI_BUFFEROVERFLOW) {
                g_kbdOverflowDrains.fetch_add(1, std::memory_order_relaxed);
                continue; // keep draining without wiping m_keys
            }
            if (count == 256) {
                continue; // buffer filled cleanly; drain remaining events
            }
        }
        break;
    }
}

} // namespace

void installInputQol(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    g_exeBase = exeBase;
    g_rendBase = rendBase;
    g_kbdOverflowFix = cfg.kbdOverflowFix;
    g_fixDroppedTaps = cfg.fixDroppedTaps;
    g_fixAxisQuantization = cfg.fixAxisQuantization;
    g_zoomSensScale = cfg.zoomSensScale;
    g_zoomSensCoeff = std::clamp(cfg.zoomSensCoeff, 0.0f, 3.0f);
    g_adsSensScale = std::clamp(cfg.adsSensScale, 0.1f, 1.0f);
    g_hardwareCursorMode = std::clamp(cfg.hardwareCursor, -1, 1);
    g_logFn = logFn;

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    g_qpcFreqMs = (freq.QuadPart > 0) ? (static_cast<double>(freq.QuadPart) / 1000.0) : 1.0;

    bool focusRegistered = false;
    bool peakHooked = false;
    static const uint8_t kMousePeakExpected[7] = {0x55, 0x8B, 0xEC, 0x53, 0x8B, 0x5D, 0x08};
    void* mousePeakTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_MouseDevice_PeakXYAxis);

    if (cfg.rawInput) {
        if (!g_rawCsInit) {
            InitializeCriticalSection(&g_rawCs);
            g_rawCsInit = true;
        }
        g_incomingEvents.reserve(512);
        g_sampleQueue.reserve(512);
        g_peakQueue.reserve(256);

        // Belt-and-suspenders: bump MouseDevice::init DIPROP_BUFFERSIZE 0x80 -> 0x400
        static const uint8_t kMouseBufExpected[7] = {0xC7, 0x45, 0xFC, 0x80, 0x00, 0x00, 0x00};
        static const uint8_t kMouseBufPatched[7]  = {0xC7, 0x45, 0xFC, 0x00, 0x04, 0x00, 0x00};
        void* mouseBufSite = reinterpret_cast<void*>(exeBase + proffsets::exe::kPatch_MouseDevice_BufSize);
        if (verifyBytes(mouseBufSite, kMouseBufExpected, sizeof(kMouseBufExpected))) {
            writeBytes(mouseBufSite, kMouseBufPatched, sizeof(kMouseBufPatched));
        }

        // Hook MouseDevice::update (0x006D8570: 55 8B EC 51 53 56)
        static const uint8_t kMouseUpdExpected[6] = {0x55, 0x8B, 0xEC, 0x51, 0x53, 0x56};
        void* mouseUpdTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_MouseDevice_Update);

        if (verifyBytes(mouseUpdTarget, kMouseUpdExpected, sizeof(kMouseUpdExpected)) &&
            verifyBytes(mousePeakTarget, kMousePeakExpected, sizeof(kMousePeakExpected))) {
            void* mouseUpdTramp = installDetour(mouseUpdTarget,
                                                reinterpret_cast<const void*>(&hookMouseUpdate),
                                                kMouseUpdExpected, sizeof(kMouseUpdExpected),
                                                reinterpret_cast<void**>(&g_origMouseUpdate));
            void* mousePeakTramp = installDetour(mousePeakTarget,
                                                 reinterpret_cast<const void*>(&hookMousePeakXYAxis),
                                                 kMousePeakExpected, sizeof(kMousePeakExpected),
                                                 reinterpret_cast<void**>(&g_origMousePeakXY));

            if (mouseUpdTramp && mousePeakTramp) {
                peakHooked = true;
                static const uint8_t kMouseActExpected[9] = {
                    0x56, 0x8B, 0xF1, 0x8B, 0x86, 0xD0, 0x00, 0x00, 0x00
                };
                static const uint8_t kMouseDeActExpected[10] = {
                    0x53, 0x56, 0x8B, 0xF1, 0x8B, 0x86, 0xD0, 0x00, 0x00, 0x00
                };
                void* mouseActTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_MouseDevice_Activate);
                void* mouseDeActTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_MouseDevice_DeActivate);
                void* actTramp = installDetour(mouseActTarget,
                                               reinterpret_cast<const void*>(&hookMouseActivate),
                                               kMouseActExpected, sizeof(kMouseActExpected),
                                               reinterpret_cast<void**>(&g_origMouseActivate));
                void* deActTramp = installDetour(mouseDeActTarget,
                                                 reinterpret_cast<const void*>(&hookMouseDeActivate),
                                                 kMouseDeActExpected, sizeof(kMouseDeActExpected),
                                                 reinterpret_cast<void**>(&g_origMouseDeActivate));
                if ((!actTramp || !deActTramp) && logFn) {
                    logFn("raw_input: MouseDevice activate/deActivate hook partial (act=%d deact=%d)",
                          actTramp ? 1 : 0, deActTramp ? 1 : 0);
                }

                registerRawInputCallback(&onRawInput);
                registerSetCursorGuardCallback(&queryCursorPolicy);
                registerMouseActivateCallback(&onMouseActivate);
                registerFocusCallback(&onFocusChanged);
                focusRegistered = true;
                requestRawMouseRegistration();
                if (logFn) {
                    logFn("raw_input: hooks installed (update=%p peakXY=%p act=%d deact=%d zoom_sens=%d dropped_taps=%d hw_cursor=%d)",
                          mouseUpdTarget, mousePeakTarget, actTramp ? 1 : 0, deActTramp ? 1 : 0,
                          cfg.zoomSensScale ? 1 : 0, cfg.fixDroppedTaps ? 1 : 0, g_hardwareCursorMode);
                }
            } else {
                if (logFn) logFn("raw_input: failed to install MouseDevice detours");
            }
        } else {
            if (logFn) logFn("raw_input: prologue mismatch on MouseDevice hooks");
        }
    }

    if (g_hardwareCursorMode >= 0) {
        registerSetCursorGuardCallback(&queryCursorPolicy);
        registerMainThreadTickCallback(&applyHardwareCursorOverrideIfReady);
        if (logFn) {
            logFn("hardware_cursor: override armed (mode=%d -> pr.hardwaremouse %d once in-game)",
                  g_hardwareCursorMode, g_hardwareCursorMode);
        }
    }

    if (cfg.kbdOverflowFix || cfg.fixDroppedTaps) {
        bool bufOk = false;
        if (cfg.kbdOverflowFix) {
            // Patch KeyboardDevice::init DIPROP_BUFFERSIZE 0x64 -> 0x400
            static const uint8_t kKbdBufExpected[7] = {0xC7, 0x45, 0xFC, 0x64, 0x00, 0x00, 0x00};
            static const uint8_t kKbdBufPatched[7]  = {0xC7, 0x45, 0xFC, 0x00, 0x04, 0x00, 0x00};
            void* kbdBufSite = reinterpret_cast<void*>(exeBase + proffsets::exe::kPatch_KeyboardDevice_BufSize);
            if (verifyBytes(kbdBufSite, kKbdBufExpected, sizeof(kKbdBufExpected))) {
                bufOk = writeBytes(kbdBufSite, kKbdBufPatched, sizeof(kKbdBufPatched));
            }
        }

        // Hook KeyboardDevice::update (0x006AE5F0: 55 8B EC 56 8B F1)
        static const uint8_t kKbdUpdExpected[6] = {0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1};
        void* kbdUpdTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_KeyboardDevice_Update);
        void* kbdUpdTramp = installDetour(kbdUpdTarget,
                                          reinterpret_cast<const void*>(&hookKeyboardUpdate),
                                          kKbdUpdExpected, sizeof(kKbdUpdExpected),
                                          reinterpret_cast<void**>(&g_origKbdUpdate));
        if (kbdUpdTramp) {
            if (!focusRegistered && cfg.fixDroppedTaps) {
                registerFocusCallback(&onFocusChanged);
                focusRegistered = true;
            }
            if (logFn) {
                logFn("kbd_qol: installed (overflow_fix=%d buf_1024=%d dropped_taps=%d update=%p)",
                      cfg.kbdOverflowFix ? 1 : 0, bufOk ? 1 : 0, cfg.fixDroppedTaps ? 1 : 0, kbdUpdTarget);
            }
        } else {
            if (logFn) logFn("kbd_qol: prologue mismatch at %p (buf_1024=%d)", kbdUpdTarget, bufOk ? 1 : 0);
        }
        if (logFn && cfg.fixDroppedTaps && !cfg.rawInput) {
            logFn("fix_dropped_taps: mouse tap latching requires raw_input=1 (keyboard tap latching remains active)");
        }
    }

    if (cfg.fixJoystickFreeze) {
        // GameControllerDevice::update (0x006D6DE9): bound infinite DIERR_INPUTLOST Acquire() loop
        static const uint8_t kJoyExpected[7] = {0x3D, 0x1E, 0x00, 0x07, 0x80, 0x74, 0xF0};
        static const uint8_t kNop2[2] = {0x90, 0x90};
        uint8_t* joySite = reinterpret_cast<uint8_t*>(exeBase + proffsets::exe::kPatch_GameCtrl_AcquireLoop);
        bool okJoy = verifyBytes(joySite, kJoyExpected, sizeof(kJoyExpected)) &&
                     writeBytes(joySite + 5, kNop2, sizeof(kNop2));
        if (logFn) {
            logFn("fix_joystick_freeze: %s at %p", okJoy ? "patched" : "mismatch", joySite);
        }
    }

    if (cfg.fixLookDeadzone) {
        // Soldier::handlePlayerInput (0x005AE242 / 0x005AE25B): skip the 0.001f sim-tick zeroing
        // so high-DPI / low-sens micro-aiming matches increaseSoldierCameraTransformation 1:1.
        static const uint8_t kDzXExpected[9] = {0x7A, 0x07, 0xC7, 0x45, 0xFC, 0x00, 0x00, 0x00, 0x00};
        static const uint8_t kDzYExpected[9] = {0x7A, 0x07, 0xC7, 0x45, 0xF8, 0x00, 0x00, 0x00, 0x00};
        static const uint8_t kJmpShort = 0xEB;
        void* siteX = reinterpret_cast<void*>(exeBase + proffsets::exe::kPatch_Soldier_LookDeadzoneX);
        void* siteY = reinterpret_cast<void*>(exeBase + proffsets::exe::kPatch_Soldier_LookDeadzoneY);
        bool okX = verifyBytes(siteX, kDzXExpected, sizeof(kDzXExpected)) && writeBytes(siteX, &kJmpShort, 1);
        bool okY = verifyBytes(siteY, kDzYExpected, sizeof(kDzYExpected)) && writeBytes(siteY, &kJmpShort, 1);
        if (logFn) {
            logFn("fix_look_deadzone: x=%d y=%d (sites=%p,%p)", okX ? 1 : 0, okY ? 1 : 0, siteX, siteY);
        }
    }

    const bool wantZoomScaling = (cfg.zoomSensScale || cfg.adsSensScale < 0.9999f);
    if (wantZoomScaling) {
        g_origSoldierMouseMod = reinterpret_cast<FnSoldierGetMouseMod>(
            exeBase + proffsets::exe::kFn_Soldier_GetMouseSpeedMod);
        if (!peakHooked) {
            if (verifyBytes(mousePeakTarget, kMousePeakExpected, sizeof(kMousePeakExpected))) {
                void* mousePeakTramp = installDetour(mousePeakTarget,
                                                     reinterpret_cast<const void*>(&hookMousePeakXYAxis),
                                                     kMousePeakExpected, sizeof(kMousePeakExpected),
                                                     reinterpret_cast<void**>(&g_origMousePeakXY));
                peakHooked = (mousePeakTramp != nullptr);
            }
        }
    }

    if (cfg.fixAxisQuantization || wantZoomScaling) {
        // Patch both local-human PlayerAction::set call sites:
        //   - GameClient::sampleInput (0x005C0361, dedicated MP)
        //   - GameServer::processLocalPlayersInputs (0x004C984E, SP / listen server)
        g_origPlayerActionSet = reinterpret_cast<FnPlayerActionSet>(
            exeBase + proffsets::exe::kFn_PlayerAction_Set);
        static const uint8_t kCallActSetExpected[5] = {0xE8, 0x2A, 0xC5, 0xFF, 0xFF};
        static const uint8_t kCallSrvActExpected[5] = {0xE8, 0x3D, 0x30, 0x0F, 0x00};
        void* actSetSite = reinterpret_cast<void*>(exeBase + proffsets::exe::kCallSite_SampleInput_ActSet);
        void* srvActSite = reinterpret_cast<void*>(exeBase + proffsets::exe::kCallSite_ServerLocalInput_ActSet);
        bool okClient = verifyBytes(actSetSite, kCallActSetExpected, sizeof(kCallActSetExpected)) &&
                        patchCall(actSetSite, reinterpret_cast<const void*>(&hookSampleInputActionSet));
        bool okServer = verifyBytes(srvActSite, kCallSrvActExpected, sizeof(kCallSrvActExpected)) &&
                        patchCall(srvActSite, reinterpret_cast<const void*>(&hookSampleInputActionSet));
        if ((okClient || okServer) && !focusRegistered) {
            registerFocusCallback(&onFocusChanged);
            focusRegistered = true;
        }
        if (cfg.fixAxisQuantization && logFn) {
            if (okClient && okServer) {
                logFn("fix_axis_quantization: installed (client=%p server=%p)", actSetSite, srvActSite);
            } else {
                logFn("fix_axis_quantization: mismatch (client=%d server=%d sites=%p,%p)",
                      okClient ? 1 : 0, okServer ? 1 : 0, actSetSite, srvActSite);
            }
        }
        if (wantZoomScaling && logFn) {
            if (okClient && okServer && peakHooked) {
                logFn("zoom_sens_scale: installed pre-wire (usa=%d coeff=%.2f ads=%.2f)",
                      cfg.zoomSensScale ? 1 : 0, g_zoomSensCoeff, g_adsSensScale);
            } else {
                logFn("zoom_sens_scale: mismatch (client=%d server=%d peak=%d usa=%d coeff=%.2f ads=%.2f)",
                      okClient ? 1 : 0, okServer ? 1 : 0, peakHooked ? 1 : 0,
                      cfg.zoomSensScale ? 1 : 0, g_zoomSensCoeff, g_adsSensScale);
            }
        }
    }
}

void shutdownInputQol() {
    releaseCursorClip();
}

void logInputQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("input_stats: raw_registered=%d raw_packets=%llu raw_drained=%llu post_pacer_drains=%llu pre_render_drains=%llu sysmenu_suppressed=%llu kbd_overflow_drains=%llu axis_quant_adjusted=%llu zoom_scaled_calls=%llu preserved_mouse_taps=%llu preserved_key_taps=%llu cursor_clips=%llu hw_cursor_mode=%d hw_cursor_applied=%d hw_clip_yields=%llu hw_menuload_unclips=%llu hw_setcursor_guards=%llu hw_overshoot_suppressed=%llu",
          isRawMouseRegistered() ? 1 : 0,
          static_cast<unsigned long long>(g_rawPacketCount.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(getDrainedRawMsgCount()),
          static_cast<unsigned long long>(g_postPacerDrains.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_preRenderDrains.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(getSuppressedSysMenuCount()),
          static_cast<unsigned long long>(g_kbdOverflowDrains.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_axisQuantAdjusted.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_zoomSensScaledCalls.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_preservedMouseTaps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_preservedKeyTaps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_cursorClipApplies.load(std::memory_order_relaxed)),
          g_hardwareCursorMode,
          g_hwCursorOverrideApplied.load(std::memory_order_relaxed) ? 1 : 0,
          static_cast<unsigned long long>(g_hwCursorClipYields.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_hwCursorMenuLoadUnclips.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(getHwSetCursorGuardCount()),
          static_cast<unsigned long long>(g_hwCursorOvershootSuppressed.load(std::memory_order_relaxed)));
}

} // namespace prqol
