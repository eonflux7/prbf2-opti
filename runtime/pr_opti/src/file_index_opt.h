#pragma once

#include <windows.h>

#include "config.h"

namespace propti {

using FileIndexLogFn = void (*)(const char* fmt, ...);

// L5: Unified O(1) archive hash index + negative loose-file cache for FileManager.
void installFileIndexHooks(HMODULE exeMod, const Config& cfg, FileIndexLogFn logFn);
void logFileIndexStats(FileIndexLogFn logFn);

} // namespace propti
