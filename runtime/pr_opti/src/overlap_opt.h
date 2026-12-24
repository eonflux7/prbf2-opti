#pragma once

#include <windows.h>

#include "config.h"

namespace propti {

using LogFn = void (*)(const char* fmt, ...);

// Install Phase 2C async overlap hooks:
//   - Stage 1: ParticleSystemManager::update(dt) overlapped with DecalMgr/HudPrep/ShadowMaps/Enqueue,
//              joined before OverGrowth::render (at enqueue end / Terrain::worldBegin) and ParticleMgr::onPathDraw.
//   - Stage 2: BfSound::update(...) deferred from GameClient::update and overlapped with
//              Terrain/OverGrowth/RenderQueues::flushWorld, joined before ParticleMgr::onPathDraw.
bool installOverlapHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LogFn logFn);

// Invoked at the end of ObjectDrawer::enqueue (right before Terrain::worldBegin / OverGrowth / flushWorld).
void onEnqueueEndOverlapHook();

// Registers whether frame_opt's end-of-renderFrame hook (GeomStreamTick) will invoke
// onRenderFrameEndOverlapHook() so soundAsync can overlap ParticleMgr::draw + HudMgr::render + Present.
void setRenderEndBarrierActive(bool active);

// Invoked at the end of Renderer::renderFrame() (before returning to mainLoop / next Sim tick).
void onRenderFrameEndOverlapHook();

// Stop background overlap worker threads cleanly (call only when safe outside loader lock).
void shutdownOverlapHooks();

// Emit Phase 2C telemetry summary to pr_opti.log.
void logOverlapStats(LogFn logFn);

} // namespace propti
