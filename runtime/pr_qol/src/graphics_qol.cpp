#include "graphics_qol.h"

#include <windows.h>
#include <d3d9.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>

#include "pr_offsets.h"

namespace prqol {

namespace {

constexpr uint32_t kMaxSamplerStages = 8;

void** g_rendererBasePtr = nullptr;
LogFn g_logFn = nullptr;
uint32_t g_requestedAniso = 0;

IDirect3DDevice9* g_probedDevice = nullptr;
uint32_t g_effectiveAniso = 0;

// Render-thread shadow state per sampler stage (StateManager only runs on main D3D9 thread)
uint32_t g_wantMin[kMaxSamplerStages] = {};
uint32_t g_wantMip[kMaxSamplerStages] = {};
uint32_t g_hwMin[kMaxSamplerStages]   = {};
uint32_t g_hwAniso[kMaxSamplerStages] = {};

std::atomic<uint64_t> g_anisoClampsLifted{0};
std::atomic<uint64_t> g_trilinearUpgrades{0};

void resetShadowState() {
    for (uint32_t i = 0; i < kMaxSamplerStages; ++i) {
        g_wantMin[i] = 0xFFFFFFFFu;
        g_wantMip[i] = 0xFFFFFFFFu;
        g_hwMin[i]   = 0xFFFFFFFFu;
        g_hwAniso[i] = 0xFFFFFFFFu;
    }
}

void ensureDeviceCaps(IDirect3DDevice9* dev) {
    if (dev == g_probedDevice) return;
    g_probedDevice = dev;
    resetShadowState();

    g_effectiveAniso = 0;
    if (!dev || g_requestedAniso < 2) return;

    D3DCAPS9 caps{};
    if (SUCCEEDED(dev->GetDeviceCaps(&caps))) {
        const bool canMinAniso = (caps.TextureFilterCaps & D3DPTFILTERCAPS_MINFANISOTROPIC) != 0;
        if (canMinAniso && caps.MaxAnisotropy >= 2) {
            g_effectiveAniso = std::min<uint32_t>(g_requestedAniso, caps.MaxAnisotropy);
        }
    }
    if (g_logFn) {
        g_logFn("anisotropy: device=%p requested=%ux effective=%ux",
                dev, g_requestedAniso, g_effectiveAniso);
    }
}

// ---------------------------------------------------------------------------
// StateManager::samplerIssue (RendDX9.dll 0x10027B70)
//   Retail EffectManager/ShaderManager hard-cap StaticMesh & Terrain to 2x AF
//   and BundledMesh & Road to 4x AF even on High Texture Filtering.
//   Upgrading here lifts those caps to 16x and promotes trilinear world samplers
//   (MINFILTER=LINEAR && MIPFILTER=LINEAR) to ANISOTROPIC without recompiling
//   shaders or touching 2D HUD / shadow / post-process samplers (MIP=NONE/POINT).
// ---------------------------------------------------------------------------
void __fastcall hookSamplerIssue(void* samplerBlock, void* /*edx*/, uint32_t type, uint32_t value) {
    if (!g_rendererBasePtr || !*g_rendererBasePtr || !samplerBlock) return;
    auto* rendBaseObj = static_cast<uint8_t*>(*g_rendererBasePtr);
    auto* dev = *reinterpret_cast<IDirect3DDevice9**>(rendBaseObj + 0x0C);
    if (!dev) return;

    const uint32_t stage = *reinterpret_cast<const uint32_t*>(
        static_cast<const uint8_t*>(samplerBlock) + 0x128);

    ensureDeviceCaps(dev);
    const uint32_t effAniso = g_effectiveAniso;
    if (effAniso < 2 || stage >= kMaxSamplerStages) {
        dev->SetSamplerState(stage, static_cast<D3DSAMPLERSTATETYPE>(type), value);
        return;
    }

    if (type == D3DSAMP_MAXANISOTROPY) {
        if (value < effAniso) {
            g_anisoClampsLifted.fetch_add(1, std::memory_order_relaxed);
        }
        if (g_hwAniso[stage] != effAniso) {
            dev->SetSamplerState(stage, D3DSAMP_MAXANISOTROPY, effAniso);
            g_hwAniso[stage] = effAniso;
        }
        return;
    }

    if (type == D3DSAMP_MINFILTER) {
        g_wantMin[stage] = value;
        uint32_t outMin = value;
        if (value == D3DTEXF_LINEAR && g_wantMip[stage] == D3DTEXF_LINEAR) {
            outMin = D3DTEXF_ANISOTROPIC;
            g_trilinearUpgrades.fetch_add(1, std::memory_order_relaxed);
        }
        if (outMin == D3DTEXF_ANISOTROPIC && g_hwAniso[stage] != effAniso) {
            dev->SetSamplerState(stage, D3DSAMP_MAXANISOTROPY, effAniso);
            g_hwAniso[stage] = effAniso;
        }
        dev->SetSamplerState(stage, D3DSAMP_MINFILTER, outMin);
        g_hwMin[stage] = outMin;
        return;
    }

    if (type == D3DSAMP_MIPFILTER) {
        g_wantMip[stage] = value;
        dev->SetSamplerState(stage, D3DSAMP_MIPFILTER, value);
        if (g_wantMin[stage] == D3DTEXF_LINEAR) {
            const uint32_t desiredMin = (value == D3DTEXF_LINEAR) ? D3DTEXF_ANISOTROPIC : D3DTEXF_LINEAR;
            if (g_hwMin[stage] != desiredMin) {
                if (desiredMin == D3DTEXF_ANISOTROPIC) {
                    if (g_hwAniso[stage] != effAniso) {
                        dev->SetSamplerState(stage, D3DSAMP_MAXANISOTROPY, effAniso);
                        g_hwAniso[stage] = effAniso;
                    }
                    g_trilinearUpgrades.fetch_add(1, std::memory_order_relaxed);
                }
                dev->SetSamplerState(stage, D3DSAMP_MINFILTER, desiredMin);
                g_hwMin[stage] = desiredMin;
            }
        }
        return;
    }

    dev->SetSamplerState(stage, static_cast<D3DSAMPLERSTATETYPE>(type), value);
}

} // namespace

void installGraphicsQol(uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    g_logFn = logFn;
    if (!rendBase || cfg.anisotropy < 2) return;

    g_requestedAniso = static_cast<uint32_t>(std::clamp(cfg.anisotropy, 2, 16));
    g_rendererBasePtr = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_RendererBase);
    resetShadowState();

    // Verify 10027b70: 55 8b ec a1 <rendBase+0x23b970> 8b 89 28 01 00 00
    const uint32_t expectedBaseGlobal = static_cast<uint32_t>(rendBase + proffsets::renddx9::kGlobal_RendererBase);
    uint8_t kExpected[14] = {
        0x55, 0x8B, 0xEC, 0xA1, 0, 0, 0, 0, 0x8B, 0x89, 0x28, 0x01, 0x00, 0x00
    };
    std::memcpy(kExpected + 4, &expectedBaseGlobal, 4);

    void* target = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_StateMgr_SamplerIssue);
    if (!verifyBytes(target, kExpected, sizeof(kExpected))) {
        if (logFn) logFn("anisotropy: prologue mismatch at %p", target);
        return;
    }

    if (!patchJump(target, reinterpret_cast<const void*>(&hookSamplerIssue), 8)) {
        if (logFn) logFn("anisotropy: failed to patch %p", target);
        return;
    }
    if (logFn) {
        logFn("anisotropy: installed %ux sampler override at %p", g_requestedAniso, target);
    }
}

void logGraphicsQolStats(LogFn logFn) {
    if (!logFn || g_requestedAniso < 2) return;
    logFn("graphics_stats: aniso_effective=%ux aniso_clamps_lifted=%llu trilinear_upgrades=%llu",
          g_effectiveAniso,
          static_cast<unsigned long long>(g_anisoClampsLifted.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_trilinearUpgrades.load(std::memory_order_relaxed)));
}

} // namespace prqol
