#include "graphics_qol.h"

#include <windows.h>
#include <d3d9.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "pr_offsets.h"

namespace prqol {

namespace {

constexpr uint32_t kMaxSamplerStages = 8;

uintptr_t g_rendBase = 0;
void** g_rendererBasePtr = nullptr;
LogFn g_logFn = nullptr;
uint32_t g_requestedAniso = 0;

IDirect3DDevice9* g_probedDevice = nullptr;
uint32_t g_effectiveAniso = 0;

// Render-thread shadow state per sampler stage (StateManager only runs on main D3D9 thread)
uint32_t g_wantMin[kMaxSamplerStages]   = {};
uint32_t g_wantMip[kMaxSamplerStages]   = {};
uint32_t g_wantAddrU[kMaxSamplerStages] = {};
uint32_t g_wantAddrV[kMaxSamplerStages] = {};

std::atomic<uint64_t> g_anisoClampsLifted{0};
std::atomic<uint64_t> g_trilinearUpgrades{0};
std::atomic<uint64_t> g_anisoWrites{0};

// Shadow map scaling & world-space texel-grid stabilization state
using CreateShadowResFn = bool(__thiscall*)(void* self);
using CalcDirShadowMatFn = void(__cdecl*)();

CreateShadowResFn g_origCreateShadowRes = nullptr;
CalcDirShadowMatFn g_origCalcDirMat = nullptr;
int g_requestedShadowSize = 0;
int g_effectiveShadowSize = 0;
int g_loggedShadowRes = 0;
bool g_shadowStabilizeActive = false;
bool g_loggedShadowSnap = false;
std::atomic<uint64_t> g_shadowResCreates{0};
std::atomic<uint64_t> g_shadowSnapFrames{0};
std::atomic<uint64_t> g_shadowSnapFallbacks{0};

void resetShadowState() {
    for (uint32_t i = 0; i < kMaxSamplerStages; ++i) {
        g_wantMin[i]   = D3DTEXF_POINT;
        g_wantMip[i]   = D3DTEXF_NONE;
        g_wantAddrU[i] = D3DTADDRESS_WRAP;
        g_wantAddrV[i] = D3DTADDRESS_WRAP;
    }
}

bool shouldPromoteLinearToAniso(uint32_t stage) {
    // Only promote trilinear (MIN=LINEAR && MIP=LINEAR) world samplers that are not
    // CLAMP+CLAMP. Shadow maps (SampleShadowMap / SampleShadowOccluderMap in RaCommon.fxh
    // and BundledMesh.fx), LUTs, hemimaps, and 2D screen overlays use CLAMP+CLAMP + LINEAR;
    // tiled world textures (RaShaderLeaf, RaShaderTrunkOG, SkinnedMesh, BundledMesh diffuse,
    // StaticMesh, Terrain detail, Roads) use WRAP, while RaShaderBM/Terrain/STM/Road on High
    // already pass MINFILTER=ANISOTROPIC explicitly.
    return g_wantMin[stage] == D3DTEXF_LINEAR &&
           g_wantMip[stage] == D3DTEXF_LINEAR &&
           !(g_wantAddrU[stage] == D3DTADDRESS_CLAMP && g_wantAddrV[stage] == D3DTADDRESS_CLAMP);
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

    // IMPORTANT: Never skip SetSamplerState via a local hardware-state cache!
    // PRBF2.exe calls IDirect3DDevice9::Reset() on the SAME device pointer during
    // startup (switching boot X8R8G8B8 -> user Video.con A8R8G8B8) and on Alt-Tab /
    // resolution changes. Reset() wipes D3D9 device sampler states back to defaults
    // (MAXANISOTROPY=1) without changing `dev`. StateManager already deduplicates
    // redundant changes before calling SamplerBlock::issue and flushes defaults via
    // onResetDevice() (0x10026C20), so forwarding directly is both cheap and 100%
    // immune to Device::Reset().
    if (type == D3DSAMP_MAXANISOTROPY) {
        if (value < effAniso) {
            g_anisoClampsLifted.fetch_add(1, std::memory_order_relaxed);
        }
        dev->SetSamplerState(stage, D3DSAMP_MAXANISOTROPY, effAniso);
        g_anisoWrites.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    if (type == D3DSAMP_MINFILTER) {
        g_wantMin[stage] = value;
        uint32_t outMin = value;
        if (shouldPromoteLinearToAniso(stage)) {
            outMin = D3DTEXF_ANISOTROPIC;
            g_trilinearUpgrades.fetch_add(1, std::memory_order_relaxed);
        }
        if (outMin == D3DTEXF_ANISOTROPIC) {
            dev->SetSamplerState(stage, D3DSAMP_MAXANISOTROPY, effAniso);
            g_anisoWrites.fetch_add(1, std::memory_order_relaxed);
        }
        dev->SetSamplerState(stage, D3DSAMP_MINFILTER, outMin);
        return;
    }

    if (type == D3DSAMP_MIPFILTER) {
        g_wantMip[stage] = value;
        dev->SetSamplerState(stage, D3DSAMP_MIPFILTER, value);
        if (g_wantMin[stage] == D3DTEXF_LINEAR) {
            const uint32_t desiredMin = shouldPromoteLinearToAniso(stage)
                                            ? D3DTEXF_ANISOTROPIC
                                            : D3DTEXF_LINEAR;
            if (desiredMin == D3DTEXF_ANISOTROPIC) {
                dev->SetSamplerState(stage, D3DSAMP_MAXANISOTROPY, effAniso);
                g_anisoWrites.fetch_add(1, std::memory_order_relaxed);
                g_trilinearUpgrades.fetch_add(1, std::memory_order_relaxed);
            }
            dev->SetSamplerState(stage, D3DSAMP_MINFILTER, desiredMin);
        }
        return;
    }

    if (type == D3DSAMP_ADDRESSU || type == D3DSAMP_ADDRESSV) {
        if (type == D3DSAMP_ADDRESSU) {
            g_wantAddrU[stage] = value;
        } else {
            g_wantAddrV[stage] = value;
        }
        dev->SetSamplerState(stage, static_cast<D3DSAMPLERSTATETYPE>(type), value);
        if (g_wantMin[stage] == D3DTEXF_LINEAR && g_wantMip[stage] == D3DTEXF_LINEAR) {
            const uint32_t desiredMin = shouldPromoteLinearToAniso(stage)
                                            ? D3DTEXF_ANISOTROPIC
                                            : D3DTEXF_LINEAR;
            if (desiredMin == D3DTEXF_ANISOTROPIC) {
                dev->SetSamplerState(stage, D3DSAMP_MAXANISOTROPY, effAniso);
                g_anisoWrites.fetch_add(1, std::memory_order_relaxed);
            }
            dev->SetSamplerState(stage, D3DSAMP_MINFILTER, desiredMin);
        }
        return;
    }

    dev->SetSamplerState(stage, static_cast<D3DSAMPLERSTATETYPE>(type), value);
}

// ---------------------------------------------------------------------------
// LightManager::createShadowResourcesBody (RendDX9.dll 0x100F2AB0)
//   Retail PR defaults to 1024x1024 shadow maps (256px point/spot tiles) and
//   hard-clamps requested sizes to <= 2048 at 0x100F2AE9 / 0x100F2AF2.
//   PR's PCF shadow sampling (RDepth_GetShadowFactor in RealityDepth.fxh) uses
//   fwidth(ShadowCoords.xy), so scaling shadowMapSize to 2048/4096 sharpens
//   all dynamic sun/occluder/point/spot shadows with zero shader edits.
// ---------------------------------------------------------------------------
int selectClampedShadowSize(IDirect3DDevice9* dev, int requested) {
    uint32_t maxTex = 2048;
    if (dev) {
        D3DCAPS9 caps{};
        if (SUCCEEDED(dev->GetDeviceCaps(&caps))) {
            maxTex = std::min<uint32_t>(caps.MaxTextureWidth, caps.MaxTextureHeight);
        }
    }
    int clamped = std::min<int>(requested, static_cast<int>(maxTex));
    if (clamped >= 4096) return 4096;
    if (clamped >= 2048) return 2048;
    return 1024;
}

bool __fastcall hookCreateShadowResources(void* self, void* /*edx*/) {
    if (!g_origCreateShadowRes) return false;
    if (!self || g_requestedShadowSize <= 0) {
        return g_origCreateShadowRes(self);
    }

    auto* lm = static_cast<uint8_t*>(self);
    auto* dev = *reinterpret_cast<IDirect3DDevice9**>(lm + proffsets::renddx9::kLightMgr_DeviceOff);
    int& sizeField = *reinterpret_cast<int*>(lm + proffsets::renddx9::kLightMgr_ShadowMapSizeOff);
    int& tileField = *reinterpret_cast<int*>(lm + proffsets::renddx9::kLightMgr_ShadowTileSizeOff);

    const int target = selectClampedShadowSize(dev, g_requestedShadowSize);
    sizeField = target;
    tileField = target / 4; // preserves stock 4x4 (16-tile) point/spot atlas layout

    bool ok = g_origCreateShadowRes(self);
    if (!ok && target > 1024) {
        if (g_logFn) {
            g_logFn("shadows: allocation at %dx%d failed; falling back to 1024x1024", target, target);
        }
        sizeField = 1024;
        tileField = 256;
        ok = g_origCreateShadowRes(self);
    }

    g_shadowResCreates.fetch_add(1, std::memory_order_relaxed);
    if (ok) {
        g_effectiveShadowSize = sizeField;
        const uint32_t mode = *reinterpret_cast<const uint32_t*>(lm + proffsets::renddx9::kLightMgr_ShadowMapModeOff);
        if (g_logFn && g_loggedShadowRes != sizeField) {
            g_loggedShadowRes = sizeField;
            g_logFn("shadows: resources active size=%dx%d tile=%d mode=%u (requested=%d)",
                    sizeField, sizeField, tileField, mode, g_requestedShadowSize);
        }
    }
    return ok;
}

// ---------------------------------------------------------------------------
// World-space texel-grid snapped orthographic sun shadow projection
//   Replaces the single call to calculateDirectionalShadowMatrix (0x101628A0)
//   at RendDX9.dll 0x10165666 inside renderDirectionalShadowMaps.
//   Retail TSM + moving-caster cropMatrix rotates/warps/rescales the shadow
//   frustum every frame, causing crawling/shimmering edges on movement, turns,
//   and moving casters. Computing a deterministic world-space light basis from
//   sunDir alone + minimal bounding sphere of cameraFrustum (radius quantized
//   to 0.25m) and snapping light-space center to exact 2*R/N texel increments
//   in 64-bit double locks every static shadow texel in world space while
//   preserving retail linear depth (matrices[1]/matrices[4]) and bias.
// ---------------------------------------------------------------------------
void __cdecl hookCalcDirShadowMat() {
    auto fallback = []() {
        g_shadowSnapFallbacks.fetch_add(1, std::memory_order_relaxed);
        if (g_origCalcDirMat) g_origCalcDirMat();
    };

    if (!g_rendBase) {
        fallback();
        return;
    }

    auto** lmPtr = reinterpret_cast<uint8_t**>(g_rendBase + proffsets::renddx9::kGlobal_LightManager);
    uint8_t* lm = lmPtr ? *lmPtr : nullptr;
    if (!lm) {
        fallback();
        return;
    }

    const int shadowSize = *reinterpret_cast<const int*>(lm + proffsets::renddx9::kLightMgr_ShadowMapSizeOff);
    if (shadowSize < 64) {
        fallback();
        return;
    }

    const auto* sunDir = reinterpret_cast<const float*>(g_rendBase + proffsets::renddx9::kGlobal_TsmSunDir);
    double Fx = static_cast<double>(sunDir[0]);
    double Fy = static_cast<double>(sunDir[1]);
    double Fz = static_cast<double>(sunDir[2]);
    const double fLen = std::sqrt(Fx * Fx + Fy * Fy + Fz * Fz);
    if (!std::isfinite(fLen) || fLen < 1e-6) {
        fallback();
        return;
    }
    Fx /= fLen;
    Fy /= fLen;
    Fz /= fLen;

    // LH orthonormal basis matching D3DXMatrixLookAtLH handedness (det = +1)
    double upX = 0.0, upY = 1.0, upZ = 0.0;
    if (std::fabs(Fy) > 0.99) {
        upX = 1.0;
        upY = 0.0;
        upZ = 0.0;
    }
    double Rx = upY * Fz - upZ * Fy;
    double Ry = upZ * Fx - upX * Fz;
    double Rz = upX * Fy - upY * Fx;
    const double rLen = std::sqrt(Rx * Rx + Ry * Ry + Rz * Rz);
    if (!std::isfinite(rLen) || rLen < 1e-6) {
        fallback();
        return;
    }
    Rx /= rLen;
    Ry /= rLen;
    Rz /= rLen;

    const double Ux = Fy * Rz - Fz * Ry;
    const double Uy = Fz * Rx - Fx * Rz;
    const double Uz = Fx * Ry - Fy * Rx;

    // Camera shadow frustum (farDist already clamped to lm->shadowDistance)
    const uint8_t* frustum = lm + proffsets::renddx9::kLightMgr_CameraFrustumOff;
    const auto* camMat = reinterpret_cast<const float*>(frustum + 0x174);
    const float fovY = *reinterpret_cast<const float*>(frustum + 0x1CC);
    const float invAspect = *reinterpret_cast<const float*>(frustum + 0x1D0);
    const float nearDist = *reinterpret_cast<const float*>(frustum + 0x1DC);
    const float farDist = *reinterpret_cast<const float*>(frustum + 0x1E0);

    if (!std::isfinite(fovY) || !std::isfinite(invAspect) ||
        !std::isfinite(nearDist) || !std::isfinite(farDist) ||
        fovY <= 0.01f || fovY >= 3.05f ||
        invAspect <= 0.1f || invAspect >= 4.0f ||
        farDist <= nearDist || farDist < 0.5f || farDist > 20000.0f) {
        fallback();
        return;
    }

    double fwdX = static_cast<double>(camMat[8]);
    double fwdY = static_cast<double>(camMat[9]);
    double fwdZ = static_cast<double>(camMat[10]);
    const double fwdLen = std::sqrt(fwdX * fwdX + fwdY * fwdY + fwdZ * fwdZ);
    if (!std::isfinite(fwdLen) || fwdLen < 1e-6) {
        fallback();
        return;
    }
    fwdX /= fwdLen;
    fwdY /= fwdLen;
    fwdZ /= fwdLen;

    const double camX = static_cast<double>(camMat[12]);
    const double camY = static_cast<double>(camMat[13]);
    const double camZ = static_cast<double>(camMat[14]);
    if (!std::isfinite(camX) || !std::isfinite(camY) || !std::isfinite(camZ)) {
        fallback();
        return;
    }

    // Minimal bounding sphere of the LH perspective frustum (invariant under rotation)
    const double aspect = 1.0 / static_cast<double>(invAspect);
    const double tanY = std::tan(static_cast<double>(fovY) * 0.5);
    const double tanX = tanY * aspect;
    const double k2 = tanX * tanX + tanY * tanY;
    const double nD = static_cast<double>(nearDist);
    const double fD = static_cast<double>(farDist);

    double centerDist = 0.5 * (fD + nD) * (1.0 + k2);
    double radius = 0.0;
    if (centerDist >= fD) {
        centerDist = fD;
        radius = fD * std::sqrt(k2);
    } else {
        const double df = fD - centerDist;
        radius = std::sqrt(df * df + fD * fD * k2);
    }
    // Pad slightly for the 3px inset scissor border, then quantize upward to 0.25m steps
    const double nPix = static_cast<double>(shadowSize);
    if (nPix > 16.0) {
        radius *= nPix / (nPix - 6.0);
    }
    radius = std::ceil(radius * 4.0) * 0.25;
    if (!std::isfinite(radius) || radius < 1.0) {
        fallback();
        return;
    }

    const double cxW = camX + fwdX * centerDist;
    const double cyW = camY + fwdY * centerDist;
    const double czW = camZ + fwdZ * centerDist;

    const double lxRaw = cxW * Rx + cyW * Ry + czW * Rz;
    const double lyRaw = cxW * Ux + cyW * Uy + czW * Uz;
    const double lzRaw = cxW * Fx + cyW * Fy + czW * Fz;

    const double texelWorld = (2.0 * radius) / nPix;
    const double lx = std::floor(lxRaw / texelWorld + 0.5) * texelWorld;
    const double ly = std::floor(lyRaw / texelWorld + 0.5) * texelWorld;

    const double invR = 1.0 / radius;
    const double depthSpan = std::max(radius * 4.0, 500.0);
    const double invZ = 1.0 / depthSpan;

    auto* out = reinterpret_cast<float*>(g_rendBase + proffsets::renddx9::kGlobal_TsmShadowMatrix);
    out[0]  = static_cast<float>(Rx * invR);
    out[1]  = static_cast<float>(Ux * invR);
    out[2]  = static_cast<float>(Fx * invZ);
    out[3]  = 0.0f;

    out[4]  = static_cast<float>(Ry * invR);
    out[5]  = static_cast<float>(Uy * invR);
    out[6]  = static_cast<float>(Fy * invZ);
    out[7]  = 0.0f;

    out[8]  = static_cast<float>(Rz * invR);
    out[9]  = static_cast<float>(Uz * invR);
    out[10] = static_cast<float>(Fz * invZ);
    out[11] = 0.0f;

    out[12] = static_cast<float>(-lx * invR);
    out[13] = static_cast<float>(-ly * invR);
    out[14] = static_cast<float>(-lzRaw * invZ + 0.5);
    out[15] = 1.0f;

    g_shadowSnapFrames.fetch_add(1, std::memory_order_relaxed);
    if (g_logFn && !g_loggedShadowSnap) {
        g_loggedShadowSnap = true;
        g_logFn("shadows: stabilized ortho active size=%dx%d shadowDist=%.1fm fov=%.1fdeg aspect=%.2f radius=%.2fm texel=%.2fcm",
                shadowSize, shadowSize, fD, static_cast<double>(fovY) * (180.0 / 3.14159265358979323846),
                aspect, radius, texelWorld * 100.0);
    }
}

void installShadowQol(uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    if (cfg.shadowMapSize > 0) {
        g_requestedShadowSize = cfg.shadowMapSize;

        // 1) Lift the hardcoded 2048px clamp in createShadowResourcesBody (0x100F2AE9 & 0x100F2AF2) to 4096px
        if (cfg.shadowMapSize > 2048) {
            static const uint8_t kCap1Expected[5] = { 0x3D, 0x00, 0x08, 0x00, 0x00 }; // cmp eax, 0x800
            static const uint8_t kCap2Expected[5] = { 0xBF, 0x00, 0x08, 0x00, 0x00 }; // mov edi, 0x800
            static const uint8_t kCap1Patched[5]  = { 0x3D, 0x00, 0x10, 0x00, 0x00 }; // cmp eax, 0x1000
            static const uint8_t kCap2Patched[5]  = { 0xBF, 0x00, 0x10, 0x00, 0x00 }; // mov edi, 0x1000
            void* cap1 = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kPatch_LightMgr_ShadowCap1);
            void* cap2 = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kPatch_LightMgr_ShadowCap2);
            if (verifyBytes(cap1, kCap1Expected, sizeof(kCap1Expected)) &&
                verifyBytes(cap2, kCap2Expected, sizeof(kCap2Expected))) {
                writeBytes(cap1, kCap1Patched, sizeof(kCap1Patched));
                writeBytes(cap2, kCap2Patched, sizeof(kCap2Patched));
            } else {
                if (logFn) logFn("shadows: 2048px clamp bytes mismatch; capping requested size to 2048");
                g_requestedShadowSize = 2048;
            }
        }

        // 2) Detour LightManager::createShadowResourcesBody (0x100F2AB0)
        //    55 8b ec 83 ec 08 56 8b f1 (9 bytes)
        static const uint8_t kCreatePrologue[9] = {
            0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08, 0x56, 0x8B, 0xF1
        };
        void* createTarget = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_LightMgr_CreateShadowRes);
        void* tramp = installDetour(createTarget,
                                    reinterpret_cast<const void*>(&hookCreateShadowResources),
                                    kCreatePrologue, sizeof(kCreatePrologue));
        if (tramp) {
            g_origCreateShadowRes = reinterpret_cast<CreateShadowResFn>(tramp);
            if (logFn) {
                logFn("shadows: installed resolution override (%dpx) at %p", g_requestedShadowSize, createTarget);
            }
        } else if (logFn) {
            logFn("shadows: failed to hook createShadowResourcesBody at %p", createTarget);
        }
    }

    if (cfg.shadowStabilize) {
        // Verify call site at 0x10165666: E8 35 D2 FF FF (call 0x101628A0)
        static const uint8_t kCallExpected[5] = { 0xE8, 0x35, 0xD2, 0xFF, 0xFF };
        void* callSite = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kCallSite_LightMgr_CalcDirMat);
        g_origCalcDirMat = reinterpret_cast<CalcDirShadowMatFn>(rendBase + proffsets::renddx9::kFn_LightMgr_CalcDirMat);
        if (!verifyBytes(callSite, kCallExpected, sizeof(kCallExpected))) {
            if (logFn) logFn("shadows: CalcDirMat call site mismatch at %p", callSite);
        } else if (!patchCall(callSite, reinterpret_cast<const void*>(&hookCalcDirShadowMat))) {
            if (logFn) logFn("shadows: failed to patch CalcDirMat call at %p", callSite);
        } else {
            g_shadowStabilizeActive = true;
            if (logFn) logFn("shadows: installed texel-grid sun shadow stabilization at %p", callSite);
        }
    }
}

} // namespace

void installGraphicsQol(uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    g_logFn = logFn;
    g_rendBase = rendBase;
    if (!rendBase) return;

    if (cfg.anisotropy >= 2) {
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
        } else if (!patchJump(target, reinterpret_cast<const void*>(&hookSamplerIssue), 8)) {
            if (logFn) logFn("anisotropy: failed to patch %p", target);
        } else if (logFn) {
            logFn("anisotropy: installed %ux sampler override at %p", g_requestedAniso, target);
        }
    }

    installShadowQol(rendBase, cfg, logFn);
}

void logGraphicsQolStats(LogFn logFn) {
    if (!logFn) return;
    if (g_requestedAniso >= 2) {
        logFn("graphics_stats: aniso_effective=%ux aniso_writes=%llu aniso_clamps_lifted=%llu trilinear_upgrades=%llu",
              g_effectiveAniso,
              static_cast<unsigned long long>(g_anisoWrites.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_anisoClampsLifted.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_trilinearUpgrades.load(std::memory_order_relaxed)));
    }
    if (g_requestedShadowSize > 0 || g_shadowStabilizeActive) {
        logFn("shadow_stats: effective_size=%d res_creates=%llu stabilized_frames=%llu fallbacks=%llu",
              g_effectiveShadowSize,
              static_cast<unsigned long long>(g_shadowResCreates.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_shadowSnapFrames.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(g_shadowSnapFallbacks.load(std::memory_order_relaxed)));
    }
}

} // namespace prqol
