#pragma once

#include <windows.h>
#include <string>

#include "config.h"

namespace propti {

using TexPrefetchLogFn = void (*)(const char* fmt, ...);

// L7: Parallel ZIP DDS inflate prefetch during TextureManager::sweep(postLoad).
// Workers inflate DDS payloads from mounted ZIP archives in parallel (bounded <= 48 MB),
// while the main thread consumes them through a zero-copy INonlinearStream via FileManager::open.
bool installTexPrefetchHooks(HMODULE rendMod, const Config& cfg, TexPrefetchLogFn logFn);

// Called by L5 FileManager::hookOpen (fast atomic guard: ~0ns when sweep is not active).
void* tryTakePrefetchedTextureStream(const std::string& normPath);

void logTexPrefetchStats(TexPrefetchLogFn logFn);

} // namespace propti
