#pragma once

#include <windows.h>

#include "config.h"

namespace propti {

using LogFn = void (*)(const char* fmt, ...);

// Installs per-frame client CPU optimizations outside ObjectDrawer/RaShader:
//  1. Player::handleGasClouds: replaces the O(players * particleSystems) scan with a once-per-frame
//     gas-cloud existence check (falls back to exact retail loop whenever any gas cloud exists).
//  2. Renderer::geometryStreamTick: cadence-gates the post-Present streaming prewarm scan
//     (every 4 frames or immediately on camera move >4m / turn >10 deg, well within the 10-frame
//     hysteresis window and 25m expanded frustum margin).
bool installFrameOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LogFn logFn);
void resetFrameCaches();
void logFrameOptStats(LogFn logFn);

} // namespace propti
