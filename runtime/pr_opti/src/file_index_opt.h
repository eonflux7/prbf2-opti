#pragma once

#include <windows.h>
#include <string>

#include "config.h"

namespace propti {

using FileIndexLogFn = void (*)(const char* fmt, ...);

// L5: Unified O(1) archive hash index + negative loose-file cache for FileManager.
void installFileIndexHooks(HMODULE exeMod, const Config& cfg, FileIndexLogFn logFn);
void logFileIndexStats(FileIndexLogFn logFn);

// Used by L7 parallel texture prefetch to resolve a normalized virtual path to its
// backing ZIP file path on disk and lowercase internal archive entry name.
bool lookupArchiveEntry(const std::string& normPath, std::string& outZipDiskPath, std::string& outEntryName);

} // namespace propti
