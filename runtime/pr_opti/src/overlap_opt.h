#pragma once

#include <windows.h>

#include "config.h"
#include "pr_patch.h"

namespace propti {

// Install Phase 2C async overlap hooks:
//   - Stage 1: ParticleSystemManager::update(dt) overlapped with DecalMgr/HudPrep/ShadowMaps,
//              strictly joined before ObjectDrawer::enqueue (which shares ObjectManager+0x60
//              raycasts via height probes, WindManager::m_windAffectors, and LightManager)
//              and before ParticleMgr::onPathDraw.
//   - Stage 2: BfSound::update(...) deferred from GameClient::update and overlapped with
//              Terrain/OverGrowth/RenderQueues::flushWorld/ParticleMgr::draw/Hud/Present,
//              joined at GeomStreamTick (end of Renderer::renderFrame).
bool installOverlapHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LogFn logFn);

// Registers whether enqueue_opt's ObjectDrawer::enqueue hook will invoke
// onEnqueueBeginOverlapHook() so PSM async is strictly joined before height probes / WindManager.
void setEnqueueBarrierActive(bool active);

// Invoked at the start of ObjectDrawer::enqueue (strictly before captureFrameSnapshot & height probes).
void onEnqueueBeginOverlapHook();

// Invoked right after ObjectDrawer::enqueue classifies visibleSet/drawSet (before parallel batch dispatch)
// to launch pending Stage 2 BfSound::update earlier so it overlaps static/skinned batch prep too.
void onEnqueuePostClassifyOverlapHook();

// Invoked at the end of ObjectDrawer::enqueue (right before Terrain::worldBegin / OverGrowth / flushWorld).
void onEnqueueEndOverlapHook();

// Registers whether frame_opt's end-of-renderFrame hook (GeomStreamTick) will invoke
// onRenderFrameEndOverlapHook() so soundAsync can overlap ParticleMgr::draw + HudMgr::render + Present.
void setRenderEndBarrierActive(bool active);

// Invoked at the end of Renderer::renderFrame() (before returning to mainLoop / next Sim tick).
// Returns true if waiting on an async lane exceeded 500 us (anti-stacking signal for geomStreamTick).
bool onRenderFrameEndOverlapHook();

// Ensures any in-flight Stage 1 ParticleSystemManager::update() job has completed before
// main-thread code accesses ObjectManager spatial grids or ParticleSystemManager::getInstances().
void joinOverlapPsm();

// Ensures any in-flight Stage 2 BfSound::update() job has completed before main-thread code
// mutates shared FileManager / ZipArchive state (ISoundFileIO). Safe no-op on g_soundLane itself.
void joinOverlapSound();

// Reset per-level overlap caches/session state on level transitions.
void resetOverlapCaches();

// Stop background overlap worker threads cleanly (call only when safe outside loader lock).
void shutdownOverlapHooks();

// Emit Phase 2C telemetry summary to pr_opti.log.
void logOverlapStats(LogFn logFn);

} // namespace propti
