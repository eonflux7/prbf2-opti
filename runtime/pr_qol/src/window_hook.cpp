#include "window_hook.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <vector>

#include "pr_offsets.h"

namespace prqol {

namespace {

using FnWndProc = LRESULT(CALLBACK*)(HWND, UINT, WPARAM, LPARAM);
FnWndProc g_origWndProc = nullptr;
uintptr_t g_exeBase = 0;
LogFn g_logFn = nullptr;

std::atomic<HWND> g_gameHwnd{nullptr};
std::atomic<bool> g_appFocused{true};
std::atomic<bool> g_wantRawMouse{false};
std::atomic<bool> g_rawMouseRegistered{false};
std::atomic<bool> g_rawLoggedInitial{false};
std::atomic<uint32_t> g_rawReclaimCount{0};
std::atomic<uint32_t> g_focusGainEpoch{0};
std::atomic<uint64_t> g_legacyMouseActivity{0};
std::atomic<uint64_t> g_suppressedSysMenu{0};
std::atomic<uint64_t> g_drainedRawMsgs{0};
std::atomic<uint64_t> g_hwSetCursorGuards{0};

std::atomic<bool> g_borderlessEnabled{false};
std::atomic<bool> g_borderlessLogged{false};
std::atomic<bool> g_clearedEngineFullscreen{false};
std::atomic<uint64_t> g_borderlessApplies{0};
std::atomic<uint64_t> g_borderlessPosClamps{0};
std::atomic<uint64_t> g_borderlessStyleStrips{0};
thread_local bool t_inBorderlessPos = false;

constexpr UINT kMsgDpiChanged = 0x02E0;

constexpr DWORD kBorderlessStripStyle =
    WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZEBOX | WS_SYSMENU | WS_MAXIMIZE;
constexpr DWORD kBorderlessStripExStyle =
    WS_EX_TOPMOST | WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE | WS_EX_WINDOWEDGE;

std::atomic<uintptr_t> g_rendBase{0};
std::atomic<uint8_t*> g_cachedMainWindow{nullptr};

uintptr_t getRendBaseCached() {
    uintptr_t base = g_rendBase.load(std::memory_order_acquire);
    if (base) return base;
    if (HMODULE rendMod = GetModuleHandleA("RendDX9.dll")) {
        base = reinterpret_cast<uintptr_t>(rendMod);
        g_rendBase.store(base, std::memory_order_release);
    }
    return base;
}

uint8_t* getValidatedMainWindow(HWND hwnd, bool allowVirtualQuery) {
    uint8_t* winObj = g_cachedMainWindow.load(std::memory_order_acquire);
    if (winObj) {
        HWND objHwnd = *reinterpret_cast<HWND*>(winObj + 0x10);
        if (!hwnd || objHwnd == hwnd) return winObj;
        winObj = nullptr;
    }
    if (!allowVirtualQuery || !g_exeBase) return nullptr;
    auto** pMainWin = reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_MainWindow);
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(pMainWin, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return nullptr;
    winObj = *pMainWin;
    if (!winObj) return nullptr;
    if (!VirtualQuery(winObj, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) return nullptr;
    HWND objHwnd = *reinterpret_cast<HWND*>(winObj + 0x10);
    if (hwnd && objHwnd != hwnd) return nullptr;
    g_cachedMainWindow.store(winObj, std::memory_order_release);
    return winObj;
}

void setEngineMainWindowHasFocus(HWND hwnd, uint8_t val) {
    uint8_t* winObj = getValidatedMainWindow(hwnd, true);
    if (!winObj) return;
    HWND objHwnd = *reinterpret_cast<HWND*>(winObj + 0x10);
    if (hwnd && objHwnd != hwnd) return;
    winObj[0x39] = val;
}

bool getMonitorRectFromHandle(HMONITOR mon, RECT& outRc) {
    if (!mon) return false;
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return false;
    const LONG monW = mi.rcMonitor.right - mi.rcMonitor.left;
    const LONG monH = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (monW <= 0 || monH <= 0) return false;
    outRc = mi.rcMonitor;
    return true;
}

bool getMonitorRectForWindow(HWND hwnd, RECT& outRc) {
    return getMonitorRectFromHandle(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), outRc);
}

bool getMonitorRectForWindowPos(HWND hwnd, const WINDOWPOS* wp, RECT& outRc) {
    if (wp && (wp->flags & SWP_NOMOVE) == 0 && (wp->flags & SWP_NOSIZE) == 0 &&
        wp->cx > 0 && wp->cy > 0) {
        POINT center{wp->x + wp->cx / 2, wp->y + wp->cy / 2};
        if (getMonitorRectFromHandle(MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST), outRc)) {
            return true;
        }
    } else if (wp && (wp->flags & SWP_NOMOVE) == 0) {
        RECT curRc{};
        if (GetWindowRect(hwnd, &curRc)) {
            const LONG w = curRc.right - curRc.left;
            const LONG h = curRc.bottom - curRc.top;
            POINT center{wp->x + w / 2, wp->y + h / 2};
            if (getMonitorRectFromHandle(MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST), outRc)) {
                return true;
            }
        }
    }
    return getMonitorRectForWindow(hwnd, outRc);
}

void ensureEngineAppActiveFlags() {
    if (g_exeBase) {
        auto** pEngine = reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_BF2Engine);
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(pEngine, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT && *pEngine) {
            uint8_t* eng = *pEngine;
            if (VirtualQuery(eng + proffsets::exe::kBF2Engine_AppActiveOff, &mbi, sizeof(mbi)) &&
                mbi.State == MEM_COMMIT && eng[proffsets::exe::kBF2Engine_AppActiveOff] == 0) {
                eng[proffsets::exe::kBF2Engine_AppActiveOff] = 1;
            }
        }
    }
    if (uintptr_t rendBase = getRendBaseCached()) {
        auto** pRendBase = reinterpret_cast<uint8_t**>(
            rendBase + proffsets::renddx9::kGlobal_RendererBase);
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(pRendBase, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT && *pRendBase) {
            uint8_t* rb = *pRendBase;
            if (VirtualQuery(rb + proffsets::renddx9::kRendBase_AppActiveOff, &mbi, sizeof(mbi)) &&
                mbi.State == MEM_COMMIT && rb[proffsets::renddx9::kRendBase_AppActiveOff] == 0) {
                rb[proffsets::renddx9::kRendBase_AppActiveOff] = 1;
            }
        }
    }
}

void clearEngineFullscreenFlag(HWND hwnd) {
    uint8_t* winObj = getValidatedMainWindow(hwnd, true);
    if (!winObj) return;
    HWND objHwnd = *reinterpret_cast<HWND*>(winObj + 0x10);
    // Verify Window::m_hwnd (+0x10) matches hwnd (when supplied) before clearing Window::m_fullscreen (+0x38).
    // Clearing m_fullscreen stops Window::wndProc from posting ECCore event 15 (CEActivateApp)
    // on Alt-Tab, which otherwise freezes BF2Engine::m_appActive / RendDX9Base::appActive and causes
    // DWM Independent-Flip black-screen flicker on Windows. Also restore both active flags in case
    // WM_ACTIVATEAPP(0) arrived during early startup or Alt+Enter before m_fullscreen was cleared.
    if (winObj[0x38] != 0) {
        winObj[0x38] = 0;
        if (g_logFn && !g_clearedEngineFullscreen.exchange(true, std::memory_order_acq_rel)) {
            g_logFn("borderless: cleared Window::m_fullscreen on mainWindow=%p (hwnd=%p) for flicker-free Alt-Tab",
                    winObj, objHwnd);
        }
    }
    ensureEngineAppActiveFlags();
}

std::atomic<uint32_t> g_borderlessRectRetries{0};

void enforceBorderlessIfDecorated(HWND hwnd, bool allowRaise = false) {
    if (!g_borderlessEnabled.load(std::memory_order_relaxed) || t_inBorderlessPos) return;
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd) || !IsWindowVisible(hwnd)) return;
    const DWORD style = static_cast<DWORD>(GetWindowLongA(hwnd, GWL_STYLE));
    const DWORD exStyle = static_cast<DWORD>(GetWindowLongA(hwnd, GWL_EXSTYLE));
    const bool styleBad = ((style & (WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZE)) != 0) ||
                          ((exStyle & WS_EX_TOPMOST) != 0);
    if (styleBad) {
        applyBorderlessWindow(hwnd, allowRaise);
        return;
    }
    RECT monRc{}, curRc{};
    if (getMonitorRectForWindow(hwnd, monRc) && GetWindowRect(hwnd, &curRc)) {
        if (curRc.left != monRc.left || curRc.top != monRc.top ||
            curRc.right != monRc.right || curRc.bottom != monRc.bottom) {
            if (g_borderlessRectRetries.fetch_add(1, std::memory_order_relaxed) < 4u) {
                applyBorderlessWindow(hwnd, allowRaise);
            }
        } else {
            g_borderlessRectRetries.store(0, std::memory_order_relaxed);
        }
    }
}

std::atomic<RawInputCallback> g_rawInputCb{nullptr};
std::atomic<SetCursorGuardCallback> g_setCursorGuardCb{nullptr};
std::atomic<MouseActivateCallback> g_mouseActivateCb{nullptr};
std::atomic<MainThreadTickCallback> g_mainThreadTickCb{nullptr};
constexpr int kMaxFocusCbs = 4;
std::atomic<FocusCallback> g_focusCbs[kMaxFocusCbs] = {};
std::atomic<int> g_focusCbCount{0};
constexpr int kMaxKeyCbs = 4;
std::atomic<KeyCallback> g_keyCbs[kMaxKeyCbs] = {};
std::atomic<int> g_keyCbCount{0};

bool isLikelyMainGameHwnd(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    return GetParent(hwnd) == nullptr;
}

bool isRawMouseOwnedByHwnd(HWND hwnd) {
    if (!hwnd) return false;
    RAWINPUTDEVICE stackBuf[32];
    std::vector<RAWINPUTDEVICE> heapBuf;
    RAWINPUTDEVICE* buf = stackBuf;
    UINT count = 32;
    UINT n = GetRegisteredRawInputDevices(buf, &count, sizeof(RAWINPUTDEVICE));
    if (n == static_cast<UINT>(-1)) {
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || count == 0) {
            return false;
        }
        heapBuf.resize(count);
        buf = heapBuf.data();
        n = GetRegisteredRawInputDevices(buf, &count, sizeof(RAWINPUTDEVICE));
        if (n == static_cast<UINT>(-1)) return false;
    }
    for (UINT i = 0; i < n; ++i) {
        if (buf[i].usUsagePage == 0x01 && buf[i].usUsage == 0x02 &&
            buf[i].hwndTarget == hwnd && (buf[i].dwFlags & RIDEV_REMOVE) == 0) {
            return true;
        }
    }
    return false;
}

bool ensureRawMouseRegisteredInternal(HWND hwnd, bool forceReRegister) {
    if (!hwnd || !IsWindow(hwnd) || !g_wantRawMouse.load(std::memory_order_acquire)) {
        return false;
    }
    if (!forceReRegister && isRawMouseOwnedByHwnd(hwnd)) {
        g_rawMouseRegistered.store(true, std::memory_order_release);
        return true;
    }

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
    rid.usUsage = 0x02;     // HID_USAGE_GENERIC_MOUSE
    rid.dwFlags = 0;        // foreground only (no background capture, safe for Alt-Tab)
    rid.hwndTarget = hwnd;

    if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        g_rawMouseRegistered.store(true, std::memory_order_release);
        if (!g_rawLoggedInitial.exchange(true, std::memory_order_acq_rel)) {
            if (g_logFn) g_logFn("raw_input: RegisterRawInputDevices succeeded for hwnd=%p", hwnd);
        } else {
            uint32_t n = g_rawReclaimCount.fetch_add(1, std::memory_order_relaxed) + 1;
            if (g_logFn && n <= 8) {
                g_logFn("raw_input: reclaimed mouse WM_INPUT for hwnd=%p (count=%u)", hwnd, n);
            }
        }
        return true;
    }

    if (g_logFn && !g_rawLoggedInitial.exchange(true, std::memory_order_acq_rel)) {
        g_logFn("raw_input: RegisterRawInputDevices failed (err=%lu); falling back to DirectInput",
                static_cast<unsigned long>(GetLastError()));
    }
    return false;
}

void updateFocusState(bool focused, HWND hwnd) {
    const bool prev = g_appFocused.exchange(focused, std::memory_order_acq_rel);
    if (prev == focused) return;
    const int n = g_focusCbCount.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        FocusCallback cb = g_focusCbs[i].load(std::memory_order_acquire);
        if (cb) cb(focused, hwnd);
    }
}

LRESULT CALLBACK hookWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    HWND cur = g_gameHwnd.load(std::memory_order_relaxed);
    if (hwnd && isLikelyMainGameHwnd(hwnd)) {
        if (!cur || cur != hwnd) {
            if (!cur || !IsWindow(cur) ||
                msg == WM_ACTIVATEAPP || msg == WM_SETFOCUS ||
                msg == WM_INPUT || msg == WM_MOUSEMOVE || msg == WM_KEYDOWN) {
                g_gameHwnd.store(hwnd, std::memory_order_release);
                cur = hwnd;
            }
        }
    }
    if (hwnd && isLikelyMainGameHwnd(hwnd) &&
        g_wantRawMouse.load(std::memory_order_relaxed) &&
        !g_rawLoggedInitial.load(std::memory_order_relaxed)) {
        ensureRawMouseRegisteredInternal(hwnd, false);
    }

    if (msg == WM_INPUT) {
        if (g_appFocused.load(std::memory_order_acquire) &&
            GET_RAWINPUT_CODE_WPARAM(wParam) == RIM_INPUT && lParam != 0) {
            RawInputCallback cb = g_rawInputCb.load(std::memory_order_acquire);
            if (cb) cb(reinterpret_cast<HRAWINPUT>(lParam));
        }
        // DefWindowProcA releases kernel HRAWINPUT resources directly without traversing PRBF2's
        // entire WndProc on every 4-8 kHz mouse packet.
        return DefWindowProcA(hwnd, msg, wParam, lParam);
    }

    const bool isGameWnd = (!cur || hwnd == cur);

    if (msg == WM_SYSKEYDOWN && wParam == VK_RETURN && (lParam & (1L << 29)) != 0 &&
        g_borderlessEnabled.load(std::memory_order_relaxed) && isGameWnd &&
        g_appFocused.load(std::memory_order_relaxed)) {
        // Suppress destructive Alt+Enter mode switch in Borderless so it doesn't trigger a
        // pointless 2-5s Device Lost/Reset cycle only to stay Borderless.
        return 0;
    }

    if (msg == WM_SYSCOMMAND) {
        const WPARAM cmd = (wParam & 0xFFF0u);
        if (cmd == SC_KEYMENU && g_appFocused.load(std::memory_order_relaxed)) {
            // Prevent tapping Alt (freelook / Mumble PTT / squad radio) in borderless windowed mode
            // from activating Win32's modal window-menu loop and stalling rendering/input.
            g_suppressedSysMenu.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        if (g_borderlessEnabled.load(std::memory_order_relaxed) &&
            (cmd == SC_MOVE || cmd == SC_SIZE || cmd == SC_MAXIMIZE)) {
            return 0;
        }
    }

    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) &&
        g_appFocused.load(std::memory_order_relaxed) &&
        ((lParam & (1L << 30)) == 0)) {
        const uint32_t vk = static_cast<uint32_t>(wParam & 0xFFu);
        const bool isSys = (msg == WM_SYSKEYDOWN);
        const int n = g_keyCbCount.load(std::memory_order_acquire);
        for (int i = 0; i < n; ++i) {
            KeyCallback cb = g_keyCbs[i].load(std::memory_order_acquire);
            if (cb) cb(vk, isSys, hwnd);
        }
    }

    if ((msg == WM_MOUSEMOVE || msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN) &&
        g_appFocused.load(std::memory_order_relaxed)) {
        g_legacyMouseActivity.fetch_add(1, std::memory_order_relaxed);
    }

    if (g_borderlessEnabled.load(std::memory_order_relaxed) && isGameWnd && g_exeBase != 0 &&
        (msg == WM_MOUSEMOVE ||
         msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK ||
         msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_RBUTTONDBLCLK ||
         msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP || msg == WM_MBUTTONDBLCLK)) {
        void* menuLogic = *reinterpret_cast<void* volatile*>(g_exeBase + proffsets::exe::kGlobal_MenuLogic);
        if (menuLogic) {
            uintptr_t rendBase = getRendBaseCached();
            if (rendBase) {
                const auto* rb = *reinterpret_cast<const uint8_t* volatile*>(
                    rendBase + proffsets::renddx9::kGlobal_RendererBase);
                if (rb) {
                    const uint16_t modeW = *reinterpret_cast<const uint16_t*>(
                        rb + proffsets::renddx9::kRendBase_ModeWidthOff);
                    const uint16_t modeH = *reinterpret_cast<const uint16_t*>(
                        rb + proffsets::renddx9::kRendBase_ModeHeightOff);
                    RECT cli{};
                    if (GetClientRect(hwnd, &cli)) {
                        const int cliW = cli.right - cli.left;
                        const int cliH = cli.bottom - cli.top;
                        if (cliW > 0 && cliH > 0 && modeW >= 320 && modeH >= 200 &&
                            (cliW != modeW || cliH != modeH)) {
                            const int x = static_cast<int>(static_cast<short>(LOWORD(lParam)));
                            const int y = static_cast<int>(static_cast<short>(HIWORD(lParam)));
                            int sx = MulDiv(x, static_cast<int>(modeW), cliW);
                            int sy = MulDiv(y, static_cast<int>(modeH), cliH);
                            if (sx < 0) sx = 0;
                            else if (sx >= modeW) sx = modeW - 1;
                            if (sy < 0) sy = 0;
                            else if (sy >= modeH) sy = modeH - 1;
                            lParam = MAKELPARAM(static_cast<WORD>(sx), static_cast<WORD>(sy));
                        }
                    }
                }
            }
        }
    }

    if (g_borderlessEnabled.load(std::memory_order_relaxed) && isGameWnd && !t_inBorderlessPos) {
        if (msg == WM_DISPLAYCHANGE || msg == kMsgDpiChanged) {
            LRESULT res = g_origWndProc(hwnd, msg, wParam, lParam);
            g_borderlessRectRetries.store(0, std::memory_order_relaxed);
            applyBorderlessWindow(hwnd, false);
            return res;
        }
        if (msg == WM_WINDOWPOSCHANGED) {
            LRESULT res = g_origWndProc(hwnd, msg, wParam, lParam);
            const auto* wp = reinterpret_cast<const WINDOWPOS*>(lParam);
            if (wp && !IsIconic(hwnd) && IsWindowVisible(hwnd)) {
                const bool hidingOrMinimizing =
                    ((wp->flags & SWP_HIDEWINDOW) != 0) ||
                    ((wp->flags & SWP_NOMOVE) == 0 && wp->x <= -30000 && wp->y <= -30000);
                // Ignore pure Z-order changes (e.g. Alt-Tab away) so we never fight the OS over focus.
                const bool geomOrStyleChanged =
                    ((wp->flags & SWP_NOMOVE) == 0) ||
                    ((wp->flags & SWP_NOSIZE) == 0) ||
                    ((wp->flags & (SWP_FRAMECHANGED | SWP_SHOWWINDOW)) != 0);
                if (!hidingOrMinimizing && geomOrStyleChanged) {
                    enforceBorderlessIfDecorated(hwnd, false);
                }
            }
            return res;
        } else if (msg == WM_WINDOWPOSCHANGING && lParam != 0 && !IsIconic(hwnd)) {
            auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
            const bool hidingOrMinimizing =
                ((wp->flags & SWP_HIDEWINDOW) != 0) ||
                ((wp->flags & SWP_NOMOVE) == 0 && wp->x <= -30000 && wp->y <= -30000);
            if (!hidingOrMinimizing) {
                if ((wp->flags & SWP_NOZORDER) == 0 && wp->hwndInsertAfter == HWND_TOPMOST) {
                    wp->hwndInsertAfter = HWND_NOTOPMOST;
                }
                const bool hasMove = ((wp->flags & SWP_NOMOVE) == 0);
                const bool hasSize = ((wp->flags & SWP_NOSIZE) == 0);
                if (hasMove || hasSize) {
                    RECT rc{};
                    if (getMonitorRectForWindowPos(hwnd, wp, rc)) {
                        const int monX = static_cast<int>(rc.left);
                        const int monY = static_cast<int>(rc.top);
                        const int monW = static_cast<int>(rc.right - rc.left);
                        const int monH = static_cast<int>(rc.bottom - rc.top);
                        bool clamped = false;
                        if (hasMove && (wp->x != monX || wp->y != monY)) {
                            wp->x = monX;
                            wp->y = monY;
                            clamped = true;
                        }
                        if (hasSize && (wp->cx != monW || wp->cy != monH)) {
                            wp->cx = monW;
                            wp->cy = monH;
                            clamped = true;
                        }
                        if (clamped) {
                            g_borderlessPosClamps.fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                }
            }
        } else if (msg == WM_STYLECHANGING && lParam != 0) {
            auto* ss = reinterpret_cast<STYLESTRUCT*>(lParam);
            if (wParam == static_cast<WPARAM>(GWL_STYLE)) {
                const DWORD cleaned = (ss->styleNew & ~kBorderlessStripStyle) | static_cast<DWORD>(WS_POPUP);
                if (cleaned != ss->styleNew) {
                    ss->styleNew = cleaned;
                    g_borderlessStyleStrips.fetch_add(1, std::memory_order_relaxed);
                }
            } else if (wParam == static_cast<WPARAM>(GWL_EXSTYLE)) {
                const DWORD cleaned = ss->styleNew & ~kBorderlessStripExStyle;
                if (cleaned != ss->styleNew) {
                    ss->styleNew = cleaned;
                    g_borderlessStyleStrips.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }

    if (isGameWnd &&
        (msg == WM_MOUSEMOVE || msg == WM_ACTIVATEAPP || msg == WM_ACTIVATE ||
         msg == WM_SETFOCUS || msg == WM_KEYDOWN)) {
        MainThreadTickCallback tickCb = g_mainThreadTickCb.load(std::memory_order_acquire);
        if (tickCb) tickCb();
    }

    if (msg == WM_MOUSEACTIVATE && isGameWnd && LOWORD(lParam) == HTCLIENT &&
        !g_appFocused.load(std::memory_order_acquire)) {
        MouseActivateCallback maCb = g_mouseActivateCb.load(std::memory_order_acquire);
        if (maCb && maCb(static_cast<UINT>(HIWORD(lParam)))) {
            return MA_ACTIVATEANDEAT;
        }
    }

    if (msg == WM_SETCURSOR && isGameWnd && LOWORD(lParam) == HTCLIENT) {
        if (!g_appFocused.load(std::memory_order_acquire)) {
            SetCursor(LoadCursorA(nullptr, IDC_ARROW));
            g_hwSetCursorGuards.fetch_add(1, std::memory_order_relaxed);
            return TRUE;
        }
        SetCursorGuardCallback guardCb = g_setCursorGuardCb.load(std::memory_order_acquire);
        if (guardCb) {
            switch (guardCb()) {
                case CursorPolicy::KeepCurrent:
                    g_hwSetCursorGuards.fetch_add(1, std::memory_order_relaxed);
                    return TRUE;
                case CursorPolicy::ForceArrow:
                    SetCursor(LoadCursorA(nullptr, IDC_ARROW));
                    g_hwSetCursorGuards.fetch_add(1, std::memory_order_relaxed);
                    return TRUE;
                case CursorPolicy::ForceHidden:
                    SetCursor(nullptr);
                    g_hwSetCursorGuards.fetch_add(1, std::memory_order_relaxed);
                    return TRUE;
                case CursorPolicy::PassThrough:
                    break;
            }
        }
    }

    if (msg == WM_ACTIVATEAPP && isGameWnd) {
        const bool focused = (wParam != 0);
        updateFocusState(focused, hwnd);
        // Ensure Window::m_fullscreen is cleared BEFORE PRBF2's WM_ACTIVATEAPP runs so
        // CEActivateApp(false) can never freeze BF2Engine::m_appActive / RendDX9Base::appActive
        // in borderless mode (even after startup or Alt+Enter toggleFullscreenStyle).
        if (g_borderlessEnabled.load(std::memory_order_relaxed) && hwnd) {
            clearEngineFullscreenFlag(hwnd);
        }
        // Run PRBF2's original WM_ACTIVATEAPP handler FIRST so DirectInput8 finishes any
        // Acquire() call, then reclaim WM_INPUT ownership for gameHwnd afterward.
        LRESULT res = g_origWndProc(hwnd, msg, wParam, lParam);
        if (focused && hwnd) {
            g_borderlessRectRetries.store(0, std::memory_order_relaxed);
            enforceBorderlessIfDecorated(hwnd, true);
            if (g_wantRawMouse.load(std::memory_order_relaxed)) {
                ensureRawMouseRegisteredInternal(hwnd, true);
                g_focusGainEpoch.fetch_add(1, std::memory_order_release);
            }
        }
        return res;
    }

    if (msg == WM_ACTIVATE && isGameWnd) {
        const bool minimized = (HIWORD(wParam) != 0);
        const bool active = (LOWORD(wParam) != WA_INACTIVE) && !minimized;
        updateFocusState(active, hwnd);
        if (active && LOWORD(wParam) == WA_CLICKACTIVE) {
            // Retail Window::wndProc at 0x0058DFC6 checks `cmp edi, 1; sete dl` (WA_ACTIVE only),
            // which mistakenly clears Window::m_hasFocus on click-to-focus (WA_CLICKACTIVE == 2).
            wParam = MAKEWPARAM(WA_ACTIVE, 0);
        }
        LRESULT res = g_origWndProc(hwnd, msg, wParam, lParam);
        if (active && hwnd) {
            setEngineMainWindowHasFocus(hwnd, 1);
            if (g_wantRawMouse.load(std::memory_order_relaxed)) {
                ensureRawMouseRegisteredInternal(hwnd, false);
                g_focusGainEpoch.fetch_add(1, std::memory_order_release);
            }
        }
        return res;
    }

    if (msg == WM_SETFOCUS && isGameWnd) {
        updateFocusState(true, hwnd);
        g_borderlessRectRetries.store(0, std::memory_order_relaxed);
        LRESULT res = g_origWndProc(hwnd, msg, wParam, lParam);
        if (hwnd) {
            enforceBorderlessIfDecorated(hwnd, true);
            if (g_wantRawMouse.load(std::memory_order_relaxed)) {
                ensureRawMouseRegisteredInternal(hwnd, false);
                g_focusGainEpoch.fetch_add(1, std::memory_order_release);
            }
        }
        return res;
    }

    if (msg == WM_SIZE && isGameWnd) {
        LRESULT res = g_origWndProc(hwnd, msg, wParam, lParam);
        if (!g_appFocused.load(std::memory_order_acquire) ||
            GetForegroundWindow() != hwnd || IsIconic(hwnd)) {
            setEngineMainWindowHasFocus(hwnd, 0);
        }
        return res;
    }

    if (msg == WM_SHOWWINDOW && isGameWnd && wParam != 0) {
        LRESULT res = g_origWndProc(hwnd, msg, wParam, lParam);
        enforceBorderlessIfDecorated(hwnd, false);
        return res;
    }

    if ((msg == WM_KILLFOCUS || msg == WM_DESTROY) && isGameWnd) {
        updateFocusState(false, hwnd);
        return g_origWndProc(hwnd, msg, wParam, lParam);
    }

    return g_origWndProc(hwnd, msg, wParam, lParam);
}

} // namespace

bool installWindowHook(uintptr_t exeBase, LogFn logFn) {
    g_exeBase = exeBase;
    g_logFn = logFn;
    if (g_origWndProc) return true;

    // 0x0058DF40: 55 8B EC 56 8B 75 08 (push ebp; mov ebp,esp; push esi; mov esi,[ebp+8])
    static const uint8_t kExpected[7] = {0x55, 0x8B, 0xEC, 0x56, 0x8B, 0x75, 0x08};
    void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_Window_WndProc);
    void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookWndProc),
                                kExpected, sizeof(kExpected),
                                reinterpret_cast<void**>(&g_origWndProc));
    if (!tramp) {
        if (logFn) logFn("window_hook: prologue mismatch at %p", target);
        return false;
    }
    if (logFn) logFn("window_hook: installed on Window::wndProc at %p", target);
    if (uint8_t* winObj = getValidatedMainWindow(nullptr, true)) {
        HWND hwnd = *reinterpret_cast<HWND*>(winObj + 0x10);
        if (hwnd && IsWindow(hwnd)) {
            g_gameHwnd.store(hwnd, std::memory_order_release);
            const bool focused = (GetForegroundWindow() == hwnd && !IsIconic(hwnd));
            g_appFocused.store(focused, std::memory_order_release);
            if (logFn) {
                logFn("window_hook: seeded hwnd=%p focused=%d", hwnd, focused ? 1 : 0);
            }
        }
    }
    return true;
}

void registerRawInputCallback(RawInputCallback cb) {
    g_rawInputCb.store(cb, std::memory_order_release);
}

void registerFocusCallback(FocusCallback cb) {
    if (!cb) return;
    int count = g_focusCbCount.load(std::memory_order_acquire);
    for (int i = 0; i < count; ++i) {
        if (g_focusCbs[i].load(std::memory_order_relaxed) == cb) return;
    }
    if (count < kMaxFocusCbs) {
        g_focusCbs[count].store(cb, std::memory_order_release);
        g_focusCbCount.store(count + 1, std::memory_order_release);
    }
}

void registerKeyCallback(KeyCallback cb) {
    if (!cb) return;
    int count = g_keyCbCount.load(std::memory_order_acquire);
    for (int i = 0; i < count; ++i) {
        if (g_keyCbs[i].load(std::memory_order_relaxed) == cb) return;
    }
    if (count < kMaxKeyCbs) {
        g_keyCbs[count].store(cb, std::memory_order_release);
        g_keyCbCount.store(count + 1, std::memory_order_release);
    }
}

void registerSetCursorGuardCallback(SetCursorGuardCallback cb) {
    g_setCursorGuardCb.store(cb, std::memory_order_release);
}

void registerMouseActivateCallback(MouseActivateCallback cb) {
    g_mouseActivateCb.store(cb, std::memory_order_release);
}

void registerMainThreadTickCallback(MainThreadTickCallback cb) {
    g_mainThreadTickCb.store(cb, std::memory_order_release);
}

HWND getGameHwnd() {
    return g_gameHwnd.load(std::memory_order_acquire);
}

bool isAppFocused() {
    return g_appFocused.load(std::memory_order_acquire);
}

void syncFocusFromForeground() {
    HWND hwnd = g_gameHwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd)) return;

    static DWORD s_nullFgFirstTick = 0;
    static uint32_t s_nullFgPolls = 0;

    if (!g_appFocused.load(std::memory_order_acquire)) {
        s_nullFgFirstTick = 0;
        s_nullFgPolls = 0;
        if (IsIconic(hwnd)) return;
        if (GetForegroundWindow() != hwnd) return;
        updateFocusState(true, hwnd);
        if (g_wantRawMouse.load(std::memory_order_relaxed)) {
            ensureRawMouseRegisteredInternal(hwnd, false);
            g_focusGainEpoch.fetch_add(1, std::memory_order_release);
        }
        return;
    }

    if (IsIconic(hwnd)) {
        s_nullFgFirstTick = 0;
        s_nullFgPolls = 0;
        updateFocusState(false, hwnd);
        return;
    }
    HWND fg = GetForegroundWindow();
    if (!fg) {
        // Transient NULL foreground can occur during Win32/Wine focus handoffs or notifications;
        // debounce across >= 2 polls / 100ms while GetActiveWindow() != hwnd before demoting.
        if (GetActiveWindow() == hwnd) {
            s_nullFgFirstTick = 0;
            s_nullFgPolls = 0;
            return;
        }
        const DWORD nowTick = GetTickCount();
        if (s_nullFgPolls == 0) {
            s_nullFgFirstTick = nowTick;
            s_nullFgPolls = 1;
            return;
        }
        ++s_nullFgPolls;
        if (s_nullFgPolls >= 2 && (nowTick - s_nullFgFirstTick) >= 100u) {
            s_nullFgFirstTick = 0;
            s_nullFgPolls = 0;
            updateFocusState(false, hwnd);
        }
        return;
    }
    s_nullFgFirstTick = 0;
    s_nullFgPolls = 0;
    if (fg != hwnd) {
        DWORD fgPid = 0;
        GetWindowThreadProcessId(fg, &fgPid);
        if (fgPid != GetCurrentProcessId()) {
            updateFocusState(false, hwnd);
        }
    }
}

bool isRawMouseRegistered() {
    return g_rawMouseRegistered.load(std::memory_order_acquire);
}

bool isRawMouseOwnedByGameWindow() {
    return isRawMouseOwnedByHwnd(getGameHwnd());
}

void requestRawMouseRegistration() {
    g_wantRawMouse.store(true, std::memory_order_release);
    HWND hwnd = g_gameHwnd.load(std::memory_order_acquire);
    if (hwnd) ensureRawMouseRegisteredInternal(hwnd, false);
}

bool ensureRawMouseRegistered(bool forceReRegister) {
    HWND hwnd = g_gameHwnd.load(std::memory_order_acquire);
    return ensureRawMouseRegisteredInternal(hwnd, forceReRegister);
}

uint32_t getFocusGainEpoch() {
    return g_focusGainEpoch.load(std::memory_order_acquire);
}

uint64_t getLegacyMouseActivity() {
    return g_legacyMouseActivity.load(std::memory_order_relaxed);
}

uint32_t drainPendingRawInputMessages() {
    if (!g_rawMouseRegistered.load(std::memory_order_acquire) ||
        !g_appFocused.load(std::memory_order_acquire)) {
        return 0;
    }
    HWND hwnd = g_gameHwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd) || GetForegroundWindow() != hwnd) return 0;

    RawInputCallback cb = g_rawInputCb.load(std::memory_order_acquire);
    if (!cb) return 0;

    // Drain strictly WM_INPUT targeted at gameHwnd (never GetRawInputBuffer, which swallows
    // thread-wide raw input across all HWNDs, ignores RIM_INPUT vs RIM_INPUTSINK, and has
    // fragile WOW64 header/alignment differences across Windows and Wine builds).
    uint32_t drained = 0;
    MSG msg{};
    while (drained < 2048 && PeekMessageA(&msg, hwnd, WM_INPUT, WM_INPUT, PM_REMOVE | PM_NOYIELD)) {
        if (msg.message == WM_QUIT) {
            PostQuitMessage(static_cast<int>(msg.wParam));
            break;
        }
        if (msg.message != WM_INPUT) {
            ++drained;
            continue;
        }
        if (GET_RAWINPUT_CODE_WPARAM(msg.wParam) == RIM_INPUT && msg.lParam != 0) {
            cb(reinterpret_cast<HRAWINPUT>(msg.lParam));
        }
        // DefWindowProcA releases kernel HRAWINPUT resources cleanly without re-entering hookWndProc.
        DefWindowProcA(msg.hwnd, msg.message, msg.wParam, msg.lParam);
        ++drained;
    }
    if (drained > 0) {
        g_drainedRawMsgs.fetch_add(drained, std::memory_order_relaxed);
    }
    return drained;
}

uint64_t getDrainedRawMsgCount() {
    return g_drainedRawMsgs.load(std::memory_order_relaxed);
}

uint64_t getSuppressedSysMenuCount() {
    return g_suppressedSysMenu.load(std::memory_order_relaxed);
}

uint64_t getHwSetCursorGuardCount() {
    return g_hwSetCursorGuards.load(std::memory_order_relaxed);
}

void setBorderlessMode(bool enabled) {
    g_borderlessEnabled.store(enabled, std::memory_order_release);
    if (enabled) {
        HWND hwnd = g_gameHwnd.load(std::memory_order_acquire);
        clearEngineFullscreenFlag(hwnd);
        if (hwnd && IsWindow(hwnd)) {
            applyBorderlessWindow(hwnd, true);
        }
    }
}

void applyBorderlessWindow(HWND hwnd, bool allowRaise) {
    if (!hwnd || !IsWindow(hwnd) || IsIconic(hwnd)) return;
    if (t_inBorderlessPos) return;

    clearEngineFullscreenFlag(hwnd);

    RECT rc{};
    if (!getMonitorRectForWindow(hwnd, rc)) return;

    const int monX = static_cast<int>(rc.left);
    const int monY = static_cast<int>(rc.top);
    const int monW = static_cast<int>(rc.right - rc.left);
    const int monH = static_cast<int>(rc.bottom - rc.top);

    const DWORD curStyle = static_cast<DWORD>(GetWindowLongA(hwnd, GWL_STYLE));
    const DWORD targetStyle = (curStyle & ~kBorderlessStripStyle) | static_cast<DWORD>(WS_POPUP);
    const DWORD curExStyle = static_cast<DWORD>(GetWindowLongA(hwnd, GWL_EXSTYLE));
    const DWORD targetExStyle = curExStyle & ~kBorderlessStripExStyle;

    RECT curRect{};
    const bool haveRect = (GetWindowRect(hwnd, &curRect) != FALSE);
    const bool styleDiff = (curStyle != targetStyle);
    const bool exStyleDiff = (curExStyle != targetExStyle);
    const bool rectDiff = !haveRect ||
                          curRect.left != rc.left || curRect.top != rc.top ||
                          curRect.right != rc.right || curRect.bottom != rc.bottom;
    if (!styleDiff && !exStyleDiff && !rectDiff) return;

    struct ReentrancyGuard {
        bool& flag;
        explicit ReentrancyGuard(bool& f) : flag(f) { flag = true; }
        ~ReentrancyGuard() { flag = false; }
    } guard(t_inBorderlessPos);

    const bool isForeground = (GetForegroundWindow() == hwnd);
    if (IsZoomed(hwnd) && isForeground && allowRaise) {
        ShowWindow(hwnd, SW_RESTORE);
    }
    if (styleDiff) {
        SetWindowLongA(hwnd, GWL_STYLE, static_cast<LONG>(targetStyle));
    }
    if (exStyleDiff) {
        SetWindowLongA(hwnd, GWL_EXSTYLE, static_cast<LONG>(targetExStyle));
    }
    const bool wasTopmost = ((curExStyle & WS_EX_TOPMOST) != 0);
    if (wasTopmost) {
        SetWindowPos(hwnd, HWND_NOTOPMOST, monX, monY, monW, monH,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
        if (allowRaise && isForeground) {
            SetWindowPos(hwnd, HWND_TOP, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
        }
    } else if (allowRaise && isForeground) {
        SetWindowPos(hwnd, HWND_TOP, monX, monY, monW, monH,
                     SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
    } else {
        SetWindowPos(hwnd, nullptr, monX, monY, monW, monH,
                     SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
    }
    g_borderlessApplies.fetch_add(1, std::memory_order_relaxed);
    if (g_logFn && !g_borderlessLogged.exchange(true, std::memory_order_acq_rel)) {
        RECT afterWin{}, afterCli{};
        GetWindowRect(hwnd, &afterWin);
        GetClientRect(hwnd, &afterCli);
        g_logFn("borderless: applied to hwnd=%p monitor=(%d,%d %dx%d) style=0x%08lX->0x%08lX ex=0x%08lX->0x%08lX win=(%ld,%ld %ldx%ld) cli=(%ldx%ld)",
                hwnd, monX, monY, monW, monH,
                static_cast<unsigned long>(curStyle), static_cast<unsigned long>(targetStyle),
                static_cast<unsigned long>(curExStyle), static_cast<unsigned long>(targetExStyle),
                afterWin.left, afterWin.top, afterWin.right - afterWin.left, afterWin.bottom - afterWin.top,
                afterCli.right - afterCli.left, afterCli.bottom - afterCli.top);
    }
}

void logWindowHookStats(LogFn logFn) {
    if (!logFn) return;
    if (g_borderlessEnabled.load(std::memory_order_relaxed)) {
        logFn("window_borderless_stats: applied=%llu pos_clamps=%llu style_strips=%llu",
              static_cast<unsigned long long>(g_borderlessApplies.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_borderlessPosClamps.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_borderlessStyleStrips.load(std::memory_order_relaxed)));
    }
}

} // namespace prqol
