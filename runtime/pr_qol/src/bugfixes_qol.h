#pragma once

#include <cstdint>

#include "patch_util.h"
#include "qol_config.h"

namespace prqol {

void installBugfixQol(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn);
void logBugfixQolStats(LogFn logFn);

} // namespace prqol
