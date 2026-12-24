#pragma once

#include <cstdint>

#include "patch_util.h"
#include "qol_config.h"

namespace prqol {

void installGraphicsQol(uintptr_t rendBase, const QolConfig& cfg, LogFn logFn);
void logGraphicsQolStats(LogFn logFn);

} // namespace prqol
