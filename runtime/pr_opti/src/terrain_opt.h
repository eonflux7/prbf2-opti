#pragma once

#include <windows.h>

#include "config.h"
#include "pr_patch.h"

namespace propti {

using TerrainOptLogFn = LogFn;

// Wave 8B: Terrain::worldBegin/worldEnd & global Effect::setTechnique optimizations:
//   T2: Global Effect::setTechnique 128-entry 2-way set-associative cache (skips redundant std::map lookup & ID3DXEffect::SetTechnique)
//   T3: Per-patch EffectParameter::setValue deduplication in Terrain::drawMain & Terrain::drawFinal
bool installTerrainOptHooks(HMODULE rendMod, const Config& cfg, TerrainOptLogFn logFn);
void resetTerrainCaches();
void logTerrainOptStats(TerrainOptLogFn logFn);

} // namespace propti
