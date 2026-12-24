#include "window_hook.h"

#include <atomic>

#include "pr_offsets.h"

namespace prqol {

namespace {

using FnWndProc = LRESULT(CALLBACK*)(HWND, UINT, WPARAM, LPARAM);
FnWndProc g_origWndProc = nullptr;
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

RawInputCallback g_rawInputCb = nullptr;
constexpr int kMaxFocusCbs = 4;
FocusCallback g_focusCbs[kMaxFocusCbs] = {};
int g_focusCbCount = 0;
constexpr int kMaxKeyCbs = 4;
KeyCallback g_keyCbs[kMaxKeyCbs] = {};
int g_keyCbCount = 0;

bool isRawMouseOwnedByHwnd(HWND hwnd) {
    if (!hwnd) return false;
    UINT count = 0;
    if (GetRegisteredRawInputDevices(nullptr, &count, sizeof(RAWINPUTDEVICE)) != 0 || count == 0) {
        return false;
    }
    RAWINPUTDEVICE buf[16];
    if (count > 16) count = 16;
    UINT n = GetRegisteredRawInputDevices(buf, &count, sizeof(RAWINPUTDEVICE));
    if (n == static_cast<UINT>(-1)) return false;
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

LRESULT CALLBACK hookWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (hwnd) {
        HWND cur = g_gameHwnd.load(std::memory_order_relaxed);
        if (!cur || cur != hwnd) {
            if (!cur || !IsWindow(cur) ||
                msg == WM_ACTIVATEAPP || msg == WM_SETFOCUS ||
                msg == WM_INPUT || msg == WM_MOUSEMOVE || msg == WM_KEYDOWN) {
                g_gameHwnd.store(hwnd, std::memory_order_release);
            }
        }
    }
    if (hwnd && g_wantRawMouse.load(std::memory_order_relaxed) &&
        !g_rawLoggedInitial.load(std::memory_order_relaxed)) {
        ensureRawMouseRegisteredInternal(hwnd, false);
    }

    if (msg == WM_INPUT) {
        if (g_rawInputCb && lParam != 0) {
            g_rawInputCb(reinterpret_cast<HRAWINPUT>(lParam));
        }
        // DefWindowProc cleans up WM_INPUT; pass through to original wndProc
        return g_origWndProc(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_SYSCOMMAND && ((wParam & 0xFFF0u) == SC_KEYMENU) &&
        g_appFocused.load(std::memory_order_relaxed)) {
        // Prevent tapping Alt (freelook / Mumble PTT / squad radio) in borderless windowed mode
        // from activating Win32's modal window-menu loop and stalling rendering/input.
        g_suppressedSysMenu.fetch_add(1, std::memory_order_relaxed);
        return 0;
    }

    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) &&
        g_appFocused.load(std::memory_order_relaxed) &&
        ((lParam & (1L << 30)) == 0)) {
        const uint32_t vk = static_cast<uint32_t>(wParam & 0xFFu);
        const bool isSys = (msg == WM_SYSKEYDOWN);
        for (int i = 0; i < g_keyCbCount; ++i) {
            if (g_keyCbs[i]) g_keyCbs[i](vk, isSys, hwnd);
        }
    }

    if (msg == WM_MOUSEMOVE || msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN) {
        g_legacyMouseActivity.fetch_add(1, std::memory_order_relaxed);
    }

    if (msg == WM_ACTIVATEAPP) {
        bool focused = (wParam != 0);
        g_appFocused.store(focused, std::memory_order_release);
        for (int i = 0; i < g_focusCbCount; ++i) {
            if (g_focusCbs[i]) g_focusCbs[i](focused, hwnd);
        }
        // Run PRBF2's original WM_ACTIVATEAPP handler FIRST so DirectInput8 finishes any
        // Acquire() call, then reclaim WM_INPUT ownership for gameHwnd afterward.
        LRESULT res = g_origWndProc(hwnd, msg, wParam, lParam);
        if (focused && hwnd && g_wantRawMouse.load(std::memory_order_relaxed)) {
            ensureRawMouseRegisteredInternal(hwnd, true);
            g_focusGainEpoch.fetch_add(1, std::memory_order_release);
        }
        return res;
    }

    if (msg == WM_SETFOCUS || (msg == WM_ACTIVATE && LOWORD(wParam) != WA_INACTIVE)) {
        g_appFocused.store(true, std::memory_order_release);
        LRESULT res = g_origWndProc(hwnd, msg, wParam, lParam);
        if (hwnd && g_wantRawMouse.load(std::memory_order_relaxed)) {
            ensureRawMouseRegisteredInternal(hwnd, false);
            g_focusGainEpoch.fetch_add(1, std::memory_order_release);
        }
        return res;
    }

    return g_origWndProc(hwnd, msg, wParam, lParam);
}

} // namespace

bool installWindowHook(uintptr_t exeBase, LogFn logFn) {
    g_logFn = logFn;
    if (g_origWndProc) return true;

    // 0x0058DF40: 55 8B EC 56 8B 75 08 (push ebp; mov ebp,esp; push esi; mov esi,[ebp+8])
    static const uint8_t kExpected[7] = {0x55, 0x8B, 0xEC, 0x56, 0x8B, 0x75, 0x08};
    void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_Window_WndProc);
    void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookWndProc), kExpected, sizeof(kExpected));
    if (!tramp) {
        if (logFn) logFn("window_hook: prologue mismatch at %p", target);
        return false;
    }
    g_origWndProc = reinterpret_cast<FnWndProc>(tramp);
    if (logFn) logFn("window_hook: installed on Window::wndProc at %p", target);
    return true;
}

void registerRawInputCallback(RawInputCallback cb) {
    g_rawInputCb = cb;
}

void registerFocusCallback(FocusCallback cb) {
    if (cb && g_focusCbCount < kMaxFocusCbs) {
        g_focusCbs[g_focusCbCount++] = cb;
    }
}

void registerKeyCallback(KeyCallback cb) {
    if (cb && g_keyCbCount < kMaxKeyCbs) {
        g_keyCbs[g_keyCbCount++] = cb;
    }
}

HWND getGameHwnd() {
    return g_gameHwnd.load(std::memory_order_acquire);
}

bool isAppFocused() {
    return g_appFocused.load(std::memory_order_acquire);
}

bool isRawMouseRegistered() {
    return g_rawMouseRegistered.load(std::memory_order_acquire);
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
    if (!g_rawInputCb || !g_rawMouseRegistered.load(std::memory_order_acquire) ||
        !g_appFocused.load(std::memory_order_acquire)) {
        return 0;
    }
    HWND hwnd = g_gameHwnd.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd)) return 0;

    uint32_t drained = 0;
    MSG msg{};
    while (drained < 256 && PeekMessageA(&msg, hwnd, WM_INPUT, WM_INPUT, PM_REMOVE | PM_NOYIELD)) {
        if (msg.lParam != 0) {
            g_rawInputCb(reinterpret_cast<HRAWINPUT>(msg.lParam));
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

uint64_t getSuppressedSysMenuCount() {
    return g_suppressedSysMenu.load(std::memory_order_relaxed);
}

} // namespace prqol
