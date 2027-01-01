#pragma once

#include <cstdint>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

// Shared C-ABI status block exported by runtime/loader/d3d9.dll and consumed by
// pr_opti.dll and pr_qol.dll (no STL types so d3d9.dll stays libstdc++-free).
namespace prloader {

constexpr uint32_t kLoaderStatusAbiVersion = 1u;

enum ModuleId : int32_t {
    kModOpti = 0,
    kModQol  = 1,
};

enum ModuleState : int32_t {
    kModNotPresent = 0, // DLL file not present next to d3d9.dll
    kModDisabled   = 1, // Skipped by env var or enabled=0 in ini
    kModOk         = 2, // Loaded and initialized cleanly
    kModWarn       = 3, // Loaded and active, with non-fatal warning/degradation
    kModError      = 4, // LoadLibrary failed, missing export, or unsupported binary
};

enum UpdateState : int32_t {
    kUpdateIdle      = 0,
    kUpdateChecking  = 1,
    kUpdateUpToDate  = 2,
    kUpdateAvailable = 3,
    kUpdateFailed    = 4,
};

enum OverlayMode : int32_t {
    kOverlayOff    = 0,
    kOverlayMenu   = 1, // Main Menu + when ~ console is open (default)
    kOverlayAlways = 2, // Always visible (Main Menu + in-game)
};

struct ModuleStatus {
    volatile LONG state;  // ModuleState
    char version[32];     // e.g. "1.5.3"
    char detail[128];     // short warning/error note, e.g. "MT off: Memory.dll"
};

struct LoaderStatus {
    uint32_t structSize;
    uint32_t abiVersion;          // kLoaderStatusAbiVersion
    char loaderVersion[32];       // e.g. "1.5.3"
    ModuleStatus opti;
    ModuleStatus qol;

    // Async update check state (published by d3d9.dll background thread)
    volatile LONG updateState;    // UpdateState
    char latestOptiVersion[32];   // manifest "version" when newer than installed opti
    char latestQolVersion[32];    // manifest "qol_version" when newer than installed qol
    volatile LONG updateSeq;      // incremented after publishing latest* strings

    // Single-owner arbitration for the DebugTextWriter overlay:
    // 0 = unclaimed, 1 = pr_opti.dll, 2 = pr_qol.dll
    volatile LONG overlayOwner;

    // Merged UI / update preferences reported by loaded DLLs:
    // overlayMode: OverlayMode (default kOverlayMenu)
    // overlayOffRequested / overlayAlwaysRequested allow deterministic merge across both inis
    volatile LONG overlayMode;
    volatile LONG overlayOffRequested;
    volatile LONG overlayAlwaysRequested;
    volatile LONG checkUpdates;   // 1 = enabled (default), 0 = disabled by either ini
    volatile LONG statusSeq;      // incremented whenever module status or overlayMode changes

    // Active D3D9 backend and display mode (published by d3d9.dll loader & pr_qol.dll)
    char d3dBackend[32];          // e.g. "D3D9", "DXVK", "DXVK (Wine)", "D3D9 + ReShade"
    char displayMode[32];         // e.g. "Borderless", "Windowed", "Fullscreen"

    // Active release channel (published by d3d9.dll loader: "stable" or "beta")
    char releaseChannel[16];
};

#ifdef _WIN32
using FnGetLoaderStatus = LoaderStatus* (WINAPI*)();
using FnReportModuleStatus = void (WINAPI*)(int32_t moduleId, int32_t state, const char* version, const char* detail);
using FnReportOverlayPrefs = void (WINAPI*)(int32_t overlayMode, int32_t checkUpdates);
using FnReportDisplayMode = void (WINAPI*)(const char* mode);
#endif

} // namespace prloader
