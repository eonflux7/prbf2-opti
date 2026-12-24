#pragma once

#include <windows.h>
#include <cstdint>

#include "patch_util.h"

namespace prqol {

using RawInputCallback = void (*)(HRAWINPUT hRawInput);
using FocusCallback = void (*)(bool focused, HWND hwnd);

bool installWindowHook(uintptr_t exeBase, LogFn logFn);
void registerRawInputCallback(RawInputCallback cb);
void registerFocusCallback(FocusCallback cb);

HWND getGameHwnd();
bool isAppFocused();
bool isRawMouseRegistered();
void requestRawMouseRegistration();
bool ensureRawMouseRegistered(bool forceReRegister = false);
uint32_t getFocusGainEpoch();
uint64_t getLegacyMouseActivity();
uint32_t drainPendingRawInputMessages();
uint64_t getSuppressedSysMenuCount();

} // namespace prqol
