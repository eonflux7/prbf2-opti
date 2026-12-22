#pragma once

#include <windows.h>

#include "config.h"

namespace propti {

using LoadOptLogFn = void (*)(const char* fmt, ...);

// Install load-time optimization hooks (L1 GameSpy fast-check, etc.)
void installLoadOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LoadOptLogFn logFn);
void logLoadOptStats(LoadOptLogFn logFn);

} // namespace propti
