#pragma once

#include <windows.h>
#include <cstdint>

#include "patch_util.h"

namespace prqol {

enum class CursorPolicy {
    PassThrough,
    KeepCurrent,
    ForceArrow,
    ForceHidden,
};

using RawInputCallback = void (*)(HRAWINPUT hRawInput);
using FocusCallback = void (*)(bool focused, HWND hwnd);
using KeyCallback = void (*)(uint32_t vkCode, bool isSysKey, HWND hwnd);
using SetCursorGuardCallback = CursorPolicy (*)();
using MouseActivateCallback = bool (*)(UINT mouseMsg);
using MainThreadTickCallback = void (*)();

bool installWindowHook(uintptr_t exeBase, LogFn logFn);
void registerRawInputCallback(RawInputCallback cb);
void registerFocusCallback(FocusCallback cb);
void registerKeyCallback(KeyCallback cb);
void registerSetCursorGuardCallback(SetCursorGuardCallback cb);
void registerMouseActivateCallback(MouseActivateCallback cb);
void registerMainThreadTickCallback(MainThreadTickCallback cb);

HWND getGameHwnd();
bool isAppFocused();
void syncFocusFromForeground();
bool isRawMouseRegistered();
bool isRawMouseOwnedByGameWindow();
void requestRawMouseRegistration();
bool ensureRawMouseRegistered(bool forceReRegister = false);
uint32_t getFocusGainEpoch();
uint64_t getLegacyMouseActivity();
uint32_t drainPendingRawInputMessages();
uint64_t getDrainedRawMsgCount();
uint64_t getSuppressedSysMenuCount();
uint64_t getHwSetCursorGuardCount();

void setBorderlessMode(bool enabled);
void applyBorderlessWindow(HWND hwnd, bool allowRaise = false);
void logWindowHookStats(LogFn logFn);

} // namespace prqol
