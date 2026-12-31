#pragma once

#include <cstdint>

#include "patch_util.h"
#include "qol_config.h"

namespace prqol {

void installNetQol(uintptr_t exeBase, const QolConfig& cfg, LogFn logFn);
void applyRecoilSnapSmoothing(void* frameInterpThis, void* pushEntryFn);
void applyPosSnapSmoothing(void* frameInterpThis, void* pushEntryFn);
void shutdownNetQol(bool underLoaderLock = false);
void logNetQolStats(LogFn logFn);

} // namespace prqol
