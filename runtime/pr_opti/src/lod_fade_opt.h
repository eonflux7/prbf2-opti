#pragma once

#include <d3d9.h>
#include <cstdint>

#include "config.h"

namespace propti {

using LodFadeLogFn = void (*)(const char* fmt, ...);

namespace lodfade {

constexpr uint32_t kCullFadeInLod = 0xFFFFFFFFu; // sentinel for 0% -> 100% cull-distance fade-in

struct DitherPsInfo {
    IDirect3DPixelShader9* ditherPs = nullptr;
    uint16_t paramReg = 0;
};

// Initialize from config (call once during pr_opti init).
void init(const Config& cfg, LodFadeLogFn logFn);

// True if smooth LOD transitions are enabled (requires optRaShader).
bool isEnabled() noexcept;

// True if newly appearing distant StaticMeshes should be checked for 0% -> 100% cull fade-in.
bool shouldCheckCullFadeIn() noexcept;

// Optional StaticMesh/BundledMesh LOD distance multiplier (1.0f = retail / disabled).
float getLodScale() noexcept;

// Begin a new frame on the main thread inside ObjectDrawer::enqueue.
// Clears the per-frame entry dither map, advances timing, and detects optic zoom snaps / fast turns.
void beginFrame(uint32_t frameOrdinal, float invZoom, float frameDtSec,
                float camFwdX, float camFwdY, float camFwdZ) noexcept;

// Fast O(1) check: true if any mesh has an active transition tracked right now.
// Used in classifySet to avoid hashing when no transitions are active.
bool hasActiveMeshTransitions() noexcept;

// True if this specific mesh pointer is currently in an active transition.
bool isMeshTransitionActive(const void* mesh) noexcept;

// Update / advance transition state for a mesh (StaticMesh or BundledMesh).
// Returns true iff the mesh should be cross-faded (or faded in from nothing when
// outFromLod == kCullFadeInLod) this frame, outputting outFromLod, outToLod, and outProgress in (0, 1).
// If returning false, caller should draw normally with single LOD (no dither).
bool evaluateTransition(void* mesh,
                        const void* tmpl,
                        uint32_t geomIdx,
                        uint32_t lodCount,
                        uint32_t curLod,
                        uint32_t desiredLod,
                        uint32_t lastFrameDrawn,
                        bool isBundledMesh,
                        float distance,
                        const float worldPos[3],
                        const float viewProj[16],
                        uint32_t& outFromLod,
                        uint32_t& outToLod,
                        float& outProgress) noexcept;

// Compute desired StaticMesh LOD (applies gentle +/-2.5% hysteresis only when useHysteresis is true).
// Returns false if template data is invalid/unloaded.
bool computeStaticMeshDesiredLod(const uint8_t* sm,
                                 const uint8_t* tmpl,
                                 float lodDistance,
                                 float lodScale,
                                 uint32_t geomIdx,
                                 uint32_t curLod,
                                 bool useHysteresis,
                                 uint32_t& outDesiredLod) noexcept;

// Compute desired BundledMesh LOD (applies gentle +/-2.5% hysteresis only when useHysteresis is true).
// Returns false if template data is invalid/unloaded.
bool computeBundledMeshDesiredLod(const uint8_t* bm,
                                  const uint8_t* tmpl,
                                  float distance,
                                  float invZoom,
                                  float lodScale,
                                  uint32_t geomIdx,
                                  uint32_t curLod,
                                  bool useHysteresis,
                                  uint32_t& outDesiredLod) noexcept;

// Allocate a per-frame copy of BundledMesh RaObjectParameters (0x224 bytes) for Pass 1
// so Pass 2 overwriting geomBones.b (partCount) does not corrupt Pass 1 entries.
// Returns nullptr if arena is exhausted for this frame.
void* allocBundledObjParamCopy(const void* srcObjParams) noexcept;

// Tag a RenderQueueEntryRaw* with signed dither factor for this frame:
//   signedFade < 0: outgoing LOD (keep d >= -signedFade, i.e., sign=+1, bias=signedFade)
//   signedFade > 0: incoming LOD (keep d <= +signedFade, i.e., sign=-1, bias=signedFade)
void tagEntryFade(const void* entry, float signedFade) noexcept;

// Fast branch check for RaShader / Instancing draw loops.
bool hasTaggedEntriesThisFrame() noexcept;

// O(1) lookup of signed fade for a RenderQueueEntryRaw* (0.0f if not fading).
float lookupEntryFade(const void* entry) noexcept;

// Obtain (or lazily compile & cache) a ps_3_0 IGN screen-door dither variant of origPs.
// Returns true with valid ditherPs + paramReg on success.
bool getOrCreateDitherPs(IDirect3DDevice9* dev,
                         IDirect3DPixelShader9* origPs,
                         DitherPsInfo& out) noexcept;

// Lifecycle & diagnostics
void resetLevelCaches() noexcept;
void resetDeviceCaches() noexcept;
void logStats(LodFadeLogFn logFn);

} // namespace lodfade
} // namespace propti
