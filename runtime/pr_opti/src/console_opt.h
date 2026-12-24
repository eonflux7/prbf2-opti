#pragma once

#include <windows.h>

#include "config.h"

namespace propti {

using ConsoleOptLogFn = void (*)(const char* fmt, ...);

// L6: Zero-allocation OldConsole::executeLine fast path + O(1) ConsoleObjects cache.
void installConsoleOptHooks(HMODULE exeMod, const Config& cfg, ConsoleOptLogFn logFn);
void invalidateConsoleCache();
void logConsoleOptStats(ConsoleOptLogFn logFn);

} // namespace propti
