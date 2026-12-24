#pragma once

#include <windows.h>

#include "config.h"

namespace propti {

using SimOptLogFn = void (*)(const char* fmt, ...);

bool installSimOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, SimOptLogFn logFn);
void resetSimCaches();
void logSimOptStats(SimOptLogFn logFn);

} // namespace propti
