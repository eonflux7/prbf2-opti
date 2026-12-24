#pragma once

#include <cstdint>

#include "patch_util.h"
#include "qol_config.h"

namespace prqol {

void installAudioQol(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn);
void shutdownAudioQol();
void logAudioQolStats(LogFn logFn);

} // namespace prqol
