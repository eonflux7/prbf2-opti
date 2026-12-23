#pragma once

#include <cstdint>

#include "patch_util.h"
#include "qol_config.h"

namespace prqol {

void installPrecisionQol(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn);
void logPrecisionQolStats(LogFn logFn);

} // namespace prqol
