#pragma once

#include <cstdint>

#include "patch_util.h"
#include "qol_config.h"

namespace prqol {

void installErgonomicsQol(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn);
void notifyAudioEndpointChanged();
void shutdownErgonomicsQol();
void logErgonomicsQolStats(LogFn logFn);

} // namespace prqol
