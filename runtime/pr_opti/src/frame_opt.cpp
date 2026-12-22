#include "frame_opt.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "pr_offsets.h"

namespace propti {

namespace {

template <typename T>
struct VC71Vector {
    uint32_t alval;
    T* first;
    T* last;
    T* end;
};

struct Vec3 {
    float x, y, z;
};

struct Mat4 {
    float m[16];
};

inline void** vtblOf(void* obj) {
    return *reinterpret_cast<void***>(obj);
}

bool patchRel32Call(uint8_t* base, uintptr_t callSiteRva, uintptr_t expectedTargetRva,
                    void* replacement, const char* label, LogFn logFn) {
    uint8_t* site = base + callSiteRva;
    if (site[0] != 0xE8) {
        logFn("frame_opt skip %s @ +0x%X: opcode 0x%02X != 0xE8", label, static_cast<unsigned>(callSiteRva), site[0]);
        return false;
    }
    int32_t origRel = 0;
    std::memcpy(&origRel, site + 1, 4);
    uint8_t* actualTarget = site + 5 + origRel;
    uint8_t* expectedTarget = base + expectedTargetRva;
    if (actualTarget != expectedTarget) {
        logFn("frame_opt skip %s @ +0x%X: target %p != expected %p", label, static_cast<unsigned>(callSiteRva),
              actualTarget, expectedTarget);
        return false;
    }

    DWORD oldProt = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
        logFn("frame_opt skip %s @ +0x%X: VirtualProtect failed", label, static_cast<unsigned>(callSiteRva));
        return false;
    }
    int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(replacement) -
                                          reinterpret_cast<uintptr_t>(site + 5));
    std::memcpy(site + 1, &newRel, 4);
    VirtualProtect(site, 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return true;
}

// ---------------------------------------------------------------------------
// 1. Player::handleGasClouds once-per-frame active-cloud cache
// ---------------------------------------------------------------------------
using FnPlayerFloat = void (__attribute__((thiscall)) *)(void*, float);
using FnPlayerBool = uint8_t (__attribute__((thiscall)) *)(void*);

struct GasCloudCached {
    void* tmpl;
    int gasType;
    Vec3 pos;
    float radSq;
    float radSq5;
};

FnPlayerFloat g_origHandleGasClouds = nullptr;
FnPlayerFloat g_fnHandleBlurryVision = nullptr;
FnPlayerBool g_fnHasGasCloudImmunity = nullptr;
void** g_psmGlobalPtr = nullptr;
void** g_rendererGlobalPtr = nullptr;

uint32_t g_lastGasScanFrame = 0xFFFFFFFFu;
void* g_lastGasVecFirst = nullptr;
void* g_lastGasVecLast = nullptr;
std::vector<GasCloudCached> g_gasClouds;

uint64_t g_statGasCalls = 0;
uint64_t g_statGasScans = 0;
uint64_t g_statGasEmptySkips = 0;
uint64_t g_statGasCachedRuns = 0;
uint64_t g_statGasBlursTriggered = 0;

void __attribute__((thiscall)) hookPlayerHandleGasClouds(void* player, float dt) {
    ++g_statGasCalls;
    void* psm = g_psmGlobalPtr ? *g_psmGlobalPtr : nullptr;
    void* renderer = g_rendererGlobalPtr ? *g_rendererGlobalPtr : nullptr;
    if (!psm || !renderer || !g_fnHandleBlurryVision || !g_fnHasGasCloudImmunity) {
        g_origHandleGasClouds(player, dt);
        return;
    }

    // 1. Always run handleBlurryVision(dt) verbatim (matches retail 0x00501DB0).
    g_fnHandleBlurryVision(player, dt);

    // 2. Refresh the compact list of active gas-cloud instances once per frame.
    using FnGetInstances = const VC71Vector<void*>* (__attribute__((thiscall)) *)(void*);
    const VC71Vector<void*>* systems = reinterpret_cast<FnGetInstances>(vtblOf(psm)[0x38 / 4])(psm);
    if (!systems) {
        ++g_statGasEmptySkips;
        return;
    }

    const uint32_t frame = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(renderer) + 0x104);
    void* const first = systems->first;
    void* const last = systems->last;

    if (frame != g_lastGasScanFrame || first != g_lastGasVecFirst || last != g_lastGasVecLast) {
        g_lastGasScanFrame = frame;
        g_lastGasVecFirst = first;
        g_lastGasVecLast = last;
        ++g_statGasScans;
        g_gasClouds.clear();

        if (first && last > first) {
            using FnGetTmpl = void* (__attribute__((thiscall)) *)(void*);
            using FnGetGasType = int (__attribute__((thiscall)) *)(void*);
            using FnGetPos = const Vec3& (__attribute__((thiscall)) *)(void*);
            using FnGetRadius = float (__attribute__((thiscall)) *)(void*);
            void* const* cur = static_cast<void* const*>(first);
            void* const* end = static_cast<void* const*>(last);
            for (; cur != end; ++cur) {
                void* sys = *cur;
                if (!sys) continue;
                void* tmpl = reinterpret_cast<FnGetTmpl>(vtblOf(sys)[0x8C / 4])(sys);
                if (!tmpl) continue;
                const int gasType = reinterpret_cast<FnGetGasType>(vtblOf(tmpl)[0x130 / 4])(tmpl);
                if (gasType != 0) {
                    const Vec3& pos = reinterpret_cast<FnGetPos>(vtblOf(sys)[0xA0 / 4])(sys);
                    const float r = reinterpret_cast<FnGetRadius>(vtblOf(sys)[0xAC / 4])(sys);
                    const float rSq = r * r;
                    g_gasClouds.push_back(GasCloudCached{tmpl, gasType, pos, rSq, rSq * 5.0f});
                }
            }
        }
    }

    if (g_gasClouds.empty()) {
        ++g_statGasEmptySkips;
        return;
    }

    if (g_fnHasGasCloudImmunity(player)) {
        return;
    }

    // 3. Evaluate only the cached gas-cloud instances (typically 1-3 vs ~800 total particle systems).
    ++g_statGasCachedRuns;
    auto* pb = static_cast<uint8_t*>(player);
    void* const weak = *reinterpret_cast<void**>(pb + 0xCC);
    if (!weak) return;
    void* const veh = *reinterpret_cast<void**>(static_cast<uint8_t*>(weak) + 0x04);
    if (!veh) return;

    using FnGetAbsPos = const Vec3& (__attribute__((thiscall)) *)(void*);
    const Vec3& here = reinterpret_cast<FnGetAbsPos>(vtblOf(veh)[0x68 / 4])(veh);

    for (const GasCloudCached& gc : g_gasClouds) {
        const float dx = gc.pos.x - here.x;
        const float dy = gc.pos.y - here.y;
        const float dz = gc.pos.z - here.z;
        const float distSq = dx * dx + dy * dy + dz * dz;
        if (distSq < gc.radSq5) {
            pb[0x34D] = 1u; // m_isNearGasCloud
        }
        if (distSq >= gc.radSq) continue;
        if (gc.gasType != 1) continue;

        // Exact retail parameter fetch & call: setBlurryVision(blurTime, holdTime, damage) (+0x2B0)
        using FnGetFloat = float (__attribute__((thiscall)) *)(void*);
        using FnSetBlurry = void (__attribute__((thiscall)) *)(void*, float, float, float);
        void** tv = vtblOf(gc.tmpl);
        const float damage = reinterpret_cast<FnGetFloat>(tv[0x160 / 4])(gc.tmpl);
        const float holdTime = reinterpret_cast<FnGetFloat>(tv[0x140 / 4])(gc.tmpl);
        const float blurTime = reinterpret_cast<FnGetFloat>(tv[0x138 / 4])(gc.tmpl);
        reinterpret_cast<FnSetBlurry>(vtblOf(player)[0x2B0 / 4])(player, blurTime, holdTime, damage);
        ++g_statGasBlursTriggered;
    }
}

// ---------------------------------------------------------------------------
// 2. Renderer::geometryStreamTick cadence gate
// ---------------------------------------------------------------------------
using FnGeomStreamTick = void (__attribute__((thiscall)) *)(void*);
FnGeomStreamTick g_origGeomStreamTick = nullptr;

bool g_streamHasLast = false;
uint32_t g_lastStreamFrame = 0;
float g_lastCamPos[3] = {0.0f, 0.0f, 0.0f};
float g_lastCamFwd[3] = {0.0f, 0.0f, 1.0f};

uint64_t g_statStreamRun = 0;
uint64_t g_statStreamSkip = 0;

void __attribute__((thiscall)) hookGeomStreamTick(void* renderer) {
    if (!renderer) return;

    const uint32_t frame = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(renderer) + 0x104);

    // Fetch camera transform via Renderer::getRenderViewDup (+0x50) -> getViewMatrixPtr (+0x64)
    using FnGetView = void* (__attribute__((thiscall)) *)(void*);
    using FnGetMat = const Mat4* (__attribute__((thiscall)) *)(void*);
    void* view = reinterpret_cast<FnGetView>(vtblOf(renderer)[0x50 / 4])(renderer);
    const Mat4* vm = view ? reinterpret_cast<FnGetMat>(vtblOf(view)[0x64 / 4])(view) : nullptr;

    bool shouldRun = !g_streamHasLast || frame < g_lastStreamFrame || (frame - g_lastStreamFrame) >= 4u || !vm;
    if (!shouldRun && vm) {
        const float dx = vm->m[12] - g_lastCamPos[0];
        const float dy = vm->m[13] - g_lastCamPos[1];
        const float dz = vm->m[14] - g_lastCamPos[2];
        const float moveSq = dx * dx + dy * dy + dz * dz;
        const float fwdDot = vm->m[8] * g_lastCamFwd[0] + vm->m[9] * g_lastCamFwd[1] + vm->m[10] * g_lastCamFwd[2];
        if (moveSq > 16.0f || fwdDot < 0.985f) {
            shouldRun = true;
        }
    }

    if (!shouldRun) {
        ++g_statStreamSkip;
        return;
    }

    g_streamHasLast = true;
    g_lastStreamFrame = frame;
    if (vm) {
        g_lastCamPos[0] = vm->m[12];
        g_lastCamPos[1] = vm->m[13];
        g_lastCamPos[2] = vm->m[14];
        g_lastCamFwd[0] = vm->m[8];
        g_lastCamFwd[1] = vm->m[9];
        g_lastCamFwd[2] = vm->m[10];
    }
    ++g_statStreamRun;
    g_origGeomStreamTick(renderer);
}

} // namespace

bool installFrameOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LogFn logFn) {
    if (!cfg.optCullPrep || !exeMod || !rendMod) return false;

    uint8_t* exeBase = reinterpret_cast<uint8_t*>(exeMod);
    uint8_t* rendBase = reinterpret_cast<uint8_t*>(rendMod);

    g_psmGlobalPtr = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_ParticleManager);
    g_rendererGlobalPtr = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_Renderer);
    g_origHandleGasClouds = reinterpret_cast<FnPlayerFloat>(exeBase + proffsets::exe::kFn_Player_HandleGasClouds);
    g_fnHandleBlurryVision = reinterpret_cast<FnPlayerFloat>(exeBase + proffsets::exe::kFn_Player_HandleBlurryVis);
    g_fnHasGasCloudImmunity = reinterpret_cast<FnPlayerBool>(exeBase + proffsets::exe::kFn_Player_HasGasImmunity);
    g_origGeomStreamTick = reinterpret_cast<FnGeomStreamTick>(rendBase + proffsets::renddx9::kFn_GeomStreamTick);
    g_gasClouds.reserve(16);

    int ok = 0;
    ok += patchRel32Call(exeBase,
                         proffsets::exe::kCallSite_PlayerGasClouds,
                         proffsets::exe::kFn_Player_HandleGasClouds,
                         reinterpret_cast<void*>(&hookPlayerHandleGasClouds),
                         "Player::handleGasClouds",
                         logFn);
    ok += patchRel32Call(rendBase,
                         proffsets::renddx9::kCallSite_GeomStreamTick,
                         proffsets::renddx9::kFn_GeomStreamTick,
                         reinterpret_cast<void*>(&hookGeomStreamTick),
                         "Renderer::geomStreamTick",
                         logFn);

    logFn("frame_opt hooks installed: %d/2 (gasClouds + geomStreamTick)", ok);
    return ok > 0;
}

void logFrameOptStats(LogFn logFn) {
    if (!logFn || (g_statGasCalls == 0 && g_statStreamRun == 0)) return;
    logFn("frame_opt stats: gasClouds(calls=%llu scans=%llu empty=%llu cached=%llu blurs=%llu) "
          "geomStream(run=%llu skip=%llu)",
          static_cast<unsigned long long>(g_statGasCalls),
          static_cast<unsigned long long>(g_statGasScans),
          static_cast<unsigned long long>(g_statGasEmptySkips),
          static_cast<unsigned long long>(g_statGasCachedRuns),
          static_cast<unsigned long long>(g_statGasBlursTriggered),
          static_cast<unsigned long long>(g_statStreamRun),
          static_cast<unsigned long long>(g_statStreamSkip));
}

} // namespace propti
