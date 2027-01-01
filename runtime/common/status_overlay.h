#pragma once

#include <cstdint>

#include "diag.h"
#include "loader_status.h"

namespace prstatus {

// Reports this module's load state + overlay/update preferences to sibling d3d9.dll
// (safe no-op if d3d9.dll is absent or doesn't export PrLoader_*).
void reportToLoader(prloader::ModuleId moduleId,
                    prloader::ModuleState state,
                    const char* version,
                    const char* detail,
                    prloader::OverlayMode overlayMode,
                    bool checkUpdates);

// Installs the lightweight RendDX9 DebugTextWriter main-menu status/update banner.
// - Single-owner arbitration across pr_opti.dll and pr_qol.dll (never double-draws).
// - Automatically suppressed when PRBENCH_OUT_DIR is set or rendVerified is false.
// - Safe when exeVerified is false (skips PRBF2.exe GameClient reads and shows the red error).
void installStatusOverlay(prloader::ModuleId moduleId,
                          HMODULE exeMod,
                          HMODULE rendMod,
                          bool exeVerified,
                          bool rendVerified,
                          prloader::OverlayMode fallbackOverlayMode,
                          prloader::ModuleState fallbackState,
                          const char* fallbackVersion,
                          const char* fallbackDetail,
                          prdiag::LogFn logFn,
                          bool manageDeviceHooks = true);

// Explicit device lifecycle notifications (idempotent; safe alongside vtable hooks).
void onDeviceLost();
void onDeviceReset();
void onDeviceDestroy();

// Restores the DebugTextWriterManager vtable slot on clean unload.
void shutdownStatusOverlay();

} // namespace prstatus
