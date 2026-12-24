#pragma once

#include <windows.h>

#include "config.h"

namespace propti {

using TerrainOptLogFn = void (*)(const char* fmt, ...);

// Wave 8B: Terrain::worldBegin/worldEnd & global Effect::setTechnique optimizations:
//   T1: Terrain::drawDetailPass empty-lights fast path (skips pass setup when dyn & static light vectors are empty)
//   T2: Global Effect::setTechnique 64-entry direct-mapped cache (skips redundant std::map lookup + ID3DXEffect::SetTechnique)
//   T3: Per-patch EffectParameter::setValue deduplication in Terrain::drawMain & Terrain::drawFinal
bool installTerrainOptHooks(HMODULE rendMod, const Config& cfg, TerrainOptLogFn logFn);
void resetTerrainCaches();
void logTerrainOptStats(TerrainOptLogFn logFn);

} // namespace propti
