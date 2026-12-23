#pragma once

#include <cstdint>

#include "patch_util.h"
#include "qol_config.h"

namespace prqol {

void installFramePacer(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn);
void shutdownFramePacer();
void logFramePacerStats(LogFn logFn);

} // namespace prqol
