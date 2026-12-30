#pragma once

#include <windows.h>

#include "config.h"
#include "pr_patch.h"

namespace propti {

// 32-bit VA Elimination Pass:
//   - VA1b: Guard ResourceManager::preLoadLevel -> psmPreLoadLevel against overwriting live pools
//   - VA2:  Selective D3DPOOL_DEFAULT upload for static 2D .dds textures via reusable staging + UpdateTexture
void installTexVaOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LogFn logFn);

// Releases the reusable D3DPOOL_SYSTEMMEM staging texture (called on level reset & device lost).
void resetTexVaOptCaches();

void logTexVaOptStats(LogFn logFn);

} // namespace propti
