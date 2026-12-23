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
std::atomic<bool> g_rawRegAttempted{false};

RawInputCallback g_rawInputCb = nullptr;
constexpr int kMaxFocusCbs = 4;
FocusCallback g_focusCbs[kMaxFocusCbs] = {};
int g_focusCbCount = 0;

void tryRegisterRawMouse(HWND hwnd) {
    if (!hwnd || !g_wantRawMouse.load(std::memory_order_acquire)) return;
    if (g_rawRegAttempted.exchange(true, std::memory_order_acq_rel)) return;

    RAWINPUTDEVICE rid{};
    rid.usUsagePage = 0x01; // HID_USAGE_PAGE_GENERIC
    rid.usUsage = 0x02;     // HID_USAGE_GENERIC_MOUSE
    rid.dwFlags = 0;        // foreground only (no background capture, safe for Alt-Tab)
    rid.hwndTarget = hwnd;

    if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) {
        g_rawMouseRegistered.store(true, std::memory_order_release);
        if (g_logFn) g_logFn("raw_input: RegisterRawInputDevices succeeded for hwnd=%p", hwnd);
    } else {
        if (g_logFn) {
            g_logFn("raw_input: RegisterRawInputDevices failed (err=%lu); falling back to DirectInput",
                    static_cast<unsigned long>(GetLastError()));
        }
    }
}

LRESULT CALLBACK hookWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (hwnd && !g_gameHwnd.load(std::memory_order_relaxed)) {
        g_gameHwnd.store(hwnd, std::memory_order_release);
    }
    if (hwnd && g_wantRawMouse.load(std::memory_order_relaxed) &&
        !g_rawRegAttempted.load(std::memory_order_relaxed)) {
        tryRegisterRawMouse(hwnd);
    }

    if (msg == WM_INPUT) {
        if (g_rawInputCb && lParam != 0) {
            g_rawInputCb(reinterpret_cast<HRAWINPUT>(lParam));
        }
        // DefWindowProc cleans up WM_INPUT; pass through to original wndProc
    } else if (msg == WM_ACTIVATEAPP) {
        bool focused = (wParam != 0);
        g_appFocused.store(focused, std::memory_order_release);
        for (int i = 0; i < g_focusCbCount; ++i) {
            if (g_focusCbs[i]) g_focusCbs[i](focused, hwnd);
        }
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
    if (hwnd) tryRegisterRawMouse(hwnd);
}

} // namespace prqol
