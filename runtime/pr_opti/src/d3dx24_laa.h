#pragma once

#include <windows.h>

#include <cstdint>

#include "pr_patch.h"

namespace propti {

// Install the d3dx9_24.dll Large-Address-Aware (>2GB) low-2GB heap/VA/IAT compatibility layer.
// Pre-reserves a low-2GB private Win32 heap + 16 MiB VirtualAlloc reserve pool and redirects
// d3dx9_24.dll's allocator IAT entries on first use so bitwise-NOT (~ptr) D3DXHANDLEs remain < 2GB.
bool installD3dx24LaaHooks(uintptr_t rendBase, LogFn logFn);

// Log d3dx9_24_laa allocation statistics.
void logD3dx24LaaStats(LogFn logFn);

} // namespace propti
