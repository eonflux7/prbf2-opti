#pragma once

#include <windows.h>

#include "config.h"

namespace propti {

using HudOptLogFn = void (*)(const char* fmt, ...);

// L8: Accelerate BFMeme::NameTreeContainer (O(N^2) recursive singly-linked list -> O(1) hash)
// and Ref2System::loadTexture (O(N) linked-list _stricmp -> O(1) hash).
// Cuts HudManager::init startup black-screen time dramatically while staying 100% client-side.
// H1-H4 (Wave 8C): Per-frame Ref2System/BF2HudManager/SplitNode/CullNode HUD optimizations.
bool installHudOptHooks(HMODULE exeMod, const Config& cfg, HudOptLogFn logFn);

void logHudOptStats(HudOptLogFn logFn);

} // namespace propti
