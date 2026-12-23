#pragma once

#include <cstdint>

#include "patch_util.h"
#include "qol_config.h"

namespace prqol {

void installInputQol(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn);
void logInputQolStats(LogFn logFn);

} // namespace prqol
