#include "recoil_showcase.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "pr_offsets.h"

namespace prbench {

namespace {

bool g_enabled = false;
bool g_checkedEnv = false;
bool g_initDone = false;
uintptr_t g_exeBase = 0;
uintptr_t g_rendBase = 0;
std::string g_outDir;

// Configurable burst parameters (env overrides)
int g_targetTeam = 2;
int g_targetSpawnGroup = 1;
int g_burstShots = 2;
int g_fireOnTicks = 2;
int g_fireOffTicks = 20;  // 22 ticks = 733ms between spaced single shots
int g_tailFrames = 120;   // ~1.0s @ 120fps after last shot
int32_t g_fireStartInputIndex = 270;
bool g_prerollFlagWritten = false;
float g_targetYaw = 90.0f;
float g_targetPitch = 0.0f;
DWORD g_spawnedAtMs = 0;

enum class Stage : int {
    WaitPlaying = 0,
    AutoSpawn = 1,
    AlignWaitPos = 2,
    AlignAim = 3,
    AdsToggle = 4,
    AdsSettle = 5,
    PreRoll = 6,
    Firing = 7,
    Tail = 8,
    Done = 9,
};

Stage g_stage = Stage::WaitPlaying;
DWORD g_stageStartMs = 0;
DWORD g_lastSpawnTryMs = 0;
bool g_spawnFlagWritten = false;
bool g_captureActive = false;
bool g_exitRequested = false;

// Sim-tick driven input script state (runs inside PlayerAction::set at 30 Hz)
int g_adsTicksLeft = 0;
bool g_burstDone = false;
int g_tailWritten = 0;
int g_videoFramesWritten = 0;

// Telemetry state
std::FILE* g_csvFp = nullptr;
int64_t g_qpcFreq = 0;
int64_t g_qpcStart = 0;

uint32_t g_shotCount = 0;
int32_t g_lastRecoilIdx = -1;
uint32_t g_lastRecoilTick = 0;

std::atomic<uint32_t> g_reconcileCount{0};
float g_pendingRecSnapDeg = 0.0f;
float g_pendingRecDPitch = 0.0f;
float g_pendingRecDYaw = 0.0f;
int g_pendingRecEvents = 0;

// Trampoline for PlayerAction::set (0x005BC890)
using FnPlayerActionSet = void(__thiscall*)(void* actionThis, void* playerInput);
FnPlayerActionSet g_origPlayerActionSet = nullptr;

// Original GhostManager::readControlObjectState (0x005B9860) called from 0x005B9F9B
using FnGhostReadCtrlState = bool(__thiscall*)(void* ghostMgr, void* stream);
FnGhostReadCtrlState g_fnGhostReadCtrlState = nullptr;

void logLine(const char* fmt, ...) {
    if (g_outDir.empty()) return;
    std::string p = g_outDir + "\\recoil_showcase.log";
    if (std::FILE* fp = std::fopen(p.c_str(), "ab")) {
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(fp, fmt, ap);
        va_end(ap);
        std::fputc('\n', fp);
        std::fclose(fp);
    }
}

void ensureEnv() {
    if (g_checkedEnv) return;
    g_checkedEnv = true;
    const char* v = std::getenv("PRBENCH_RECOIL_SHOWCASE");
    g_enabled = (v && v[0] == '1');
    const char* outEnv = std::getenv("PRBENCH_OUT_DIR");
    g_outDir = (outEnv && outEnv[0]) ? outEnv : "prbench_out";
    if (const char* s = std::getenv("PRBENCH_SHOWCASE_TEAM")) g_targetTeam = std::atoi(s);
    if (const char* s = std::getenv("PRBENCH_SHOWCASE_SPAWN_GROUP")) g_targetSpawnGroup = std::atoi(s);
    if (const char* s = std::getenv("PRBENCH_SHOWCASE_SHOTS")) g_burstShots = std::clamp(std::atoi(s), 1, 20);
    if (const char* s = std::getenv("PRBENCH_SHOWCASE_OFF_TICKS")) g_fireOffTicks = std::clamp(std::atoi(s), 1, 90);
    if (const char* s = std::getenv("PRBENCH_SHOWCASE_ON_TICKS")) g_fireOnTicks = std::clamp(std::atoi(s), 1, 30);
    if (const char* s = std::getenv("PRBENCH_SHOWCASE_FIRE_INPUT_IDX")) {
        g_fireStartInputIndex = std::clamp(std::atoi(s), 60, 2000);
    }
    if (const char* s = std::getenv("PRBENCH_SHOWCASE_TAIL")) g_tailFrames = std::clamp(std::atoi(s), 20, 600);
    if (const char* s = std::getenv("PRBENCH_SHOWCASE_YAW")) g_targetYaw = static_cast<float>(std::atof(s));
    if (const char* s = std::getenv("PRBENCH_SHOWCASE_PITCH")) g_targetPitch = static_cast<float>(std::atof(s));
}

bool patchBytes(void* addr, const uint8_t* expected, const uint8_t* replacement, size_t len) {
    if (!addr || !expected || !replacement || len == 0) return false;
    if (std::memcmp(addr, expected, len) != 0) return false;
    DWORD oldProt = 0;
    if (!VirtualProtect(addr, len, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    std::memcpy(addr, replacement, len);
    DWORD dummy = 0;
    VirtualProtect(addr, len, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), addr, len);
    return true;
}

void* installPrologueDetour(void* target, const void* hookFn, const uint8_t* expected, size_t len) {
    if (!target || !hookFn || !expected || len < 5) return nullptr;
    if (std::memcmp(target, expected, len) != 0) return nullptr;

    uint8_t* tramp = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, len + 5, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!tramp) return nullptr;

    std::memcpy(tramp, target, len);
    tramp[len] = 0xE9;
    const int32_t jmpBack = static_cast<int32_t>(
        (reinterpret_cast<uintptr_t>(target) + len) - (reinterpret_cast<uintptr_t>(tramp) + len + 5));
    std::memcpy(tramp + len + 1, &jmpBack, sizeof(jmpBack));
    FlushInstructionCache(GetCurrentProcess(), tramp, len + 5);

    uint8_t patch[16];
    patch[0] = 0xE9;
    const int32_t jmpToHook = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(hookFn) - (reinterpret_cast<uintptr_t>(target) + 5));
    std::memcpy(patch + 1, &jmpToHook, sizeof(jmpToHook));
    for (size_t i = 5; i < len; ++i) patch[i] = 0x90;

    DWORD oldProt = 0;
    if (!VirtualProtect(target, len, PAGE_EXECUTE_READWRITE, &oldProt)) return nullptr;
    std::memcpy(target, patch, len);
    DWORD dummy = 0;
    VirtualProtect(target, len, oldProt, &dummy);
    FlushInstructionCache(GetCurrentProcess(), target, len);
    return tramp;
}

bool patchRel32Call(void* callSite, const uint8_t expected[5], const void* hookFn) {
    if (!callSite || !expected || !hookFn) return false;
    if (std::memcmp(callSite, expected, 5) != 0) return false;
    uint8_t patch[5];
    patch[0] = 0xE8;
    const int32_t rel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(hookFn) - (reinterpret_cast<uintptr_t>(callSite) + 5));
    std::memcpy(patch + 1, &rel, sizeof(rel));
    return patchBytes(callSite, expected, patch, 5);
}

int getGameStatus() {
    if (!g_exeBase) return -1;
    void* gl = *reinterpret_cast<void* const*>(g_exeBase + proffsets::exe::kGlobal_GameLogic);
    if (!gl) return 0;
    auto** vt = *reinterpret_cast<void***>(gl);
    using FnGetStatus = int32_t(__thiscall*)(void*);
    return reinterpret_cast<FnGetStatus>(vt[0x158 / 4])(gl);
}

int32_t getCurrentInputIndex() {
    if (!g_exeBase) return -1;
    void* game = *reinterpret_cast<void* const*>(g_exeBase + proffsets::exe::kGlobal_GameClient);
    if (!game) return -1;
    auto** vt = *reinterpret_cast<void***>(game);
    using FnGetIdx = int32_t(__thiscall*)(void*);
    return reinterpret_cast<FnGetIdx>(vt[0x68 / 4])(game);
}

void* getLocalPlayer() {
    if (!g_exeBase) return nullptr;
    void* pm = *reinterpret_cast<void* const*>(g_exeBase + proffsets::exe::kGlobal_PlayerManager);
    if (!pm) return nullptr;
    auto** vt = *reinterpret_cast<void***>(pm);
    using FnGetLocal = void*(__thiscall*)(void*);
    return reinterpret_cast<FnGetLocal>(vt[0x30 / 4])(pm);
}

bool isPlayerAlive(void* player) {
    if (!player) return false;
    auto** vt = *reinterpret_cast<void***>(player);
    using FnBool = bool(__thiscall*)(void*);
    return reinterpret_cast<FnBool>(vt[0x68 / 4])(player);
}

void* getPlayerVehicle(void* player) {
    if (!player) return nullptr;
    auto** vt = *reinterpret_cast<void***>(player);
    using FnPtr = void*(__thiscall*)(void*);
    return reinterpret_cast<FnPtr>(vt[0x44 / 4])(player);
}

void* getPlayerDefaultVehicle(void* player) {
    if (!player) return nullptr;
    auto** vt = *reinterpret_cast<void***>(player);
    using FnPtr = void*(__thiscall*)(void*);
    return reinterpret_cast<FnPtr>(vt[0xA0 / 4])(player);
}

void* getLocalOnFootSoldier() {
    void* lp = getLocalPlayer();
    if (!lp || !isPlayerAlive(lp)) return nullptr;
    void* v = getPlayerVehicle(lp);
    void* dv = getPlayerDefaultVehicle(lp);
    if (!v || v != dv) return nullptr;
    const auto* sb = static_cast<const uint8_t*>(v);
    if (*reinterpret_cast<void* const*>(sb + 0x28) != nullptr) return nullptr;
    if (*reinterpret_cast<void* const*>(sb + 0x254) != nullptr) return nullptr;
    return v;
}

void* getSoldierActiveRecoilFace(void* soldier) {
    if (!soldier || !g_exeBase) return nullptr;
    const auto* sb = static_cast<const uint8_t*>(soldier);
    void* tmpl = *reinterpret_cast<void* const*>(sb + 0x14);
    if (!tmpl) return nullptr;
    auto** tVt = *reinterpret_cast<void***>(tmpl);
    using FnGetCid = uint32_t(__thiscall*)(void*);
    const uint32_t cidSoldier = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_CID_SoldierTemplate);
    if (reinterpret_cast<FnGetCid>(tVt[0x10 / 4])(tmpl) != cidSoldier) return nullptr;

    const int32_t activeIdx = *reinterpret_cast<const int32_t*>(sb + 0x1E0);
    if (activeIdx < 0 || activeIdx > 32) return nullptr;
    void* itemCont = const_cast<uint8_t*>(sb + 0x158);
    auto** contVt = *reinterpret_cast<void***>(itemCont);
    using FnGetItem = void*(__thiscall*)(void*, int32_t);
    void* item = reinterpret_cast<FnGetItem>(contVt[0x14 / 4])(itemCont, activeIdx);
    if (!item) return nullptr;
    const uint32_t iidWeapon = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_IID_IWeaponObject);
    auto** itemVt = *reinterpret_cast<void***>(item);
    using FnQI = void*(__thiscall*)(void*, uint32_t);
    void* weaponFace = reinterpret_cast<FnQI>(itemVt[0x0C / 4])(item, iidWeapon);
    if (!weaponFace) return nullptr;
    return *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(weaponFace) + 0x28);
}

void pollShotCount(void* soldier) {
    void* rf = getSoldierActiveRecoilFace(soldier);
    if (!rf) return;
    const auto* b = static_cast<const uint8_t*>(rf);
    const int32_t idx = *reinterpret_cast<const int32_t*>(b + 0x78);
    if (idx < 0 || idx >= 10) return;
    const uint32_t tick = *reinterpret_cast<const uint32_t*>(b + 0x50 + static_cast<size_t>(idx) * 4u);
    if (g_lastRecoilIdx == -1) {
        g_lastRecoilIdx = idx;
        g_lastRecoilTick = tick;
        return;
    }
    if (idx != g_lastRecoilIdx || tick != g_lastRecoilTick) {
        g_lastRecoilIdx = idx;
        g_lastRecoilTick = tick;
        if (tick != 0) {
            ++g_shotCount;
        }
    }
}

float wrap180(float deg) {
    float r = std::remainder(deg, 360.0f);
    if (r > 180.0f) r -= 360.0f;
    if (r < -180.0f) r += 360.0f;
    return r;
}

bool readSimAngles(void* soldier, float& outPitch, float& outYaw) {
    if (!soldier) return false;
    const auto* sb = static_cast<const uint8_t*>(soldier);
    const float facing = *reinterpret_cast<const float*>(sb + 0x224);
    const float lookUD = *reinterpret_cast<const float*>(sb + 0x238);
    const float lookLR = *reinterpret_cast<const float*>(sb + 0x240);
    if (!std::isfinite(facing) || !std::isfinite(lookUD) || !std::isfinite(lookLR)) return false;
    outPitch = lookUD;
    outYaw = facing + lookLR;
    return true;
}

bool readRenderedCameraAngles(float& outPitch, float& outYaw) {
    if (!g_rendBase) {
        g_rendBase = reinterpret_cast<uintptr_t>(GetModuleHandleA("RendDX9.dll"));
    }
    if (!g_rendBase) return false;
    void* raConst = *reinterpret_cast<void* const*>(g_rendBase + 0x23DDBC);
    if (!raConst) return false;
    const float* m = reinterpret_cast<const float*>(static_cast<const uint8_t*>(raConst) + 0x1C);
    const float fx = m[8];
    const float fy = m[9];
    const float fz = m[10];
    if (!std::isfinite(fx) || !std::isfinite(fy) || !std::isfinite(fz)) return false;
    constexpr float kRadToDeg = 57.29577951308232f;
    const float clampedY = std::clamp(fy, -1.0f, 1.0f);
    outPitch = -std::asin(clampedY) * kRadToDeg;
    outYaw = std::atan2(fx, fz) * kRadToDeg;
    return true;
}

// Call-site wrapper at 0x005B9F9B around GhostManager::readControlObjectState (0x005B9860)
bool __fastcall hookShowcaseReadCtrlObjState(void* ghostMgr, void* /*edx*/, void* stream) {
    void* solPre = getLocalOnFootSoldier();
    float preP = 0.0f, preY = 0.0f;
    const bool hadPre = readSimAngles(solPre, preP, preY);

    const bool ok = g_fnGhostReadCtrlState(ghostMgr, stream);

    if (hadPre) {
        void* solPost = getLocalOnFootSoldier();
        float postP = 0.0f, postY = 0.0f;
        if (solPost == solPre && readSimAngles(solPost, postP, postY)) {
            const float dP = preP - postP;
            const float dY = wrap180(preY - postY);
            const float mag = std::hypot(dP, dY);
            if (std::isfinite(mag) && mag >= 0.02f && mag <= 20.0f) {
                g_reconcileCount.fetch_add(1, std::memory_order_relaxed);
                ++g_pendingRecEvents;
                if (mag > g_pendingRecSnapDeg) {
                    g_pendingRecSnapDeg = mag;
                    g_pendingRecDPitch = dP;
                    g_pendingRecDYaw = dY;
                }
            }
        }
    }
    return ok;
}

// Detour on PlayerAction::set (0x005BC890) for 100% tick-exact aim alignment, ADS & burst fire
void __fastcall hookShowcasePlayerActionSet(void* actionThis, void* /*edx*/, void* playerInput) {
    if (playerInput && g_stage >= Stage::AlignWaitPos && g_stage <= Stage::Tail) {
        auto* inputs = static_cast<float*>(playerInput);
        auto* mapFlags = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(playerInput) + 0x100);

        // Lock mouse axes to 0 so accidental host mouse jitter never perturbs the angle
        inputs[4] = 0.0f; // PIMouseLookX
        inputs[5] = 0.0f; // PIMouseLookY
        inputs[8] = 0.0f; // PIFire
        inputs[31] = 0.0f; // PIAltFire
        *mapFlags |= (1ULL << 4) | (1ULL << 5) | (1ULL << 8) | (1ULL << 31);

        if (g_stage == Stage::AlignAim) {
            void* sol = getLocalOnFootSoldier();
            float curP = 0.0f, curY = 0.0f;
            if (readSimAngles(sol, curP, curY)) {
                // Closed-loop P-controller driving both client and server to exact (g_targetYaw, g_targetPitch)
                const float errY = wrap180(g_targetYaw - curY);
                const float errP = g_targetPitch - curP;
                if (std::fabs(errY) > 0.02f) {
                    inputs[4] = std::clamp(errY * 0.055f, -0.75f, 0.75f);
                }
                if (std::fabs(errP) > 0.02f) {
                    inputs[5] = std::clamp(errP * 0.055f, -0.75f, 0.75f);
                }
            }
        } else if (g_stage == Stage::AdsToggle) {
            if (g_adsTicksLeft > 0) {
                inputs[31] = 1.0f; // PIAltFire (toggle ADS ON)
                --g_adsTicksLeft;
            }
        } else if (g_stage == Stage::Firing && !g_burstDone) {
            const int32_t curIdx = getCurrentInputIndex();
            if (curIdx >= g_fireStartInputIndex) {
                const int32_t rel = curIdx - g_fireStartInputIndex;
                const int cycle = g_fireOnTicks + g_fireOffTicks;
                const int shotIdx = rel / cycle;
                const int inCycle = rel % cycle;
                if (shotIdx < g_burstShots) {
                    if (inCycle < g_fireOnTicks) {
                        inputs[8] = 1.0f; // PIFire (exact deterministic inputIndex!)
                    }
                } else {
                    g_burstDone = true;
                }
            }
        }
    }
    g_origPlayerActionSet(actionThis, playerInput);
}

void triggerAutoSpawn() {
    void* gameLogic = *reinterpret_cast<void* const*>(g_exeBase + proffsets::exe::kGlobal_GameLogic);
    void* lp = getLocalPlayer();
    if (!gameLogic || !lp) return;

    using FnSelInt = bool(__thiscall*)(void*, void*, int);
    using FnSelKit = bool(__thiscall*)(void*, void*, int, int);
    auto fnSelGroup = reinterpret_cast<FnSelInt>(g_exeBase + 0x0E1C30); // 0x004E1C30 ClientGameLogic::selectSpawnGroup
    auto fnSelTeam  = reinterpret_cast<FnSelInt>(g_exeBase + 0x0E1CA0); // 0x004E1CA0 ClientGameLogic::selectTeam
    auto fnSelKit   = reinterpret_cast<FnSelKit>(g_exeBase + 0x0E1D10); // 0x004E1D10 ClientGameLogic::selectKitAndUnlockLevel

    static int s_tryIdx = 0;
    static const int kCandidateGroups[4] = {1, 2, 3, 4};
    const int grp = (s_tryIdx == 0) ? g_targetSpawnGroup : kCandidateGroups[s_tryIdx % 4];
    ++s_tryIdx;

    if (s_tryIdx == 1) {
        fnSelTeam(gameLogic, lp, g_targetTeam);
    }
    fnSelKit(gameLogic, lp, 2, 0); // kit 2 unlock 0 = usa_rifleman (M4A1 ACOG on test_bootcamp!)
    fnSelGroup(gameLogic, lp, grp);

    logLine("[showcase] triggerAutoSpawn(try=%d): team=%d kit=2 unlock=0 group=%d",
            s_tryIdx, g_targetTeam, grp);
}

void writeSpawnedFlag() {
    if (g_spawnFlagWritten || g_outDir.empty()) return;
    g_spawnFlagWritten = true;
    std::string p = g_outDir + "\\spawned.flag";
    if (std::FILE* fp = std::fopen(p.c_str(), "wb")) {
        std::fprintf(fp, "spawned\n");
        std::fclose(fp);
    }
}

void writePrerollFlag() {
    if (g_prerollFlagWritten || g_outDir.empty()) return;
    g_prerollFlagWritten = true;
    std::string p = g_outDir + "\\preroll.flag";
    if (std::FILE* fp = std::fopen(p.c_str(), "wb")) {
        std::fprintf(fp, "preroll\n");
        std::fclose(fp);
    }
}

void openTraceCsv() {
    if (g_csvFp || g_outDir.empty()) return;
    std::string p = g_outDir + "\\recoil_trace.csv";
    g_csvFp = std::fopen(p.c_str(), "wb");
    if (g_csvFp) {
        std::fprintf(g_csvFp,
            "video_frame,time_ms,sim_tick,input_idx,render_pitch,render_yaw,sim_pitch,sim_yaw,"
            "shot_count,reconcile_count,rec_events,rec_snap_deg,rec_dpitch,rec_dyaw,stage\n");
    }
    LARGE_INTEGER fq{}, now{};
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&now);
    g_qpcFreq = fq.QuadPart > 0 ? fq.QuadPart : 1;
    g_qpcStart = now.QuadPart;
}

} // namespace

bool recoilShowcaseEnabled() {
    ensureEnv();
    return g_enabled;
}

void initRecoilShowcaseAtDirect3DCreate9() {
    ensureEnv();
    if (!g_enabled || g_initDone) return;
    g_initDone = true;

    g_exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (!g_exeBase) return;

    // 1. BF2Engine::startGame (0x00404B1B): bypass Flash menuFlow branch
    static const uint8_t kExpected[6] = {0x80, 0x7D, 0x0C, 0x00, 0x74, 0x3B};
    static const uint8_t kPatched[6]  = {0x80, 0x7D, 0x0C, 0x00, 0xEB, 0x3B};
    void* site = reinterpret_cast<void*>(g_exeBase + 0x004B1B);
    const bool ok = patchBytes(site, kExpected, kPatched, sizeof(kExpected));
    logLine("[showcase] direct_join patch at %p: %s", site, ok ? "APPLIED" : "FAILED");

    // 2. BuildNrUtil::getNetVersionNumber (0x004320B0): match retail PRBF2_w32ded.exe (0x150C5101)
    static const uint8_t kVerExpected[6] = {0xB8, 0x00, 0x51, 0x0C, 0x15, 0xC3};
    static const uint8_t kVerPatched[6]  = {0xB8, 0x01, 0x51, 0x0C, 0x15, 0xC3};
    void* verSite = reinterpret_cast<void*>(g_exeBase + 0x0320B0);
    const bool verOk = patchBytes(verSite, kVerExpected, kVerPatched, sizeof(kVerExpected));
    logLine("[showcase] net_version patch at %p: %s", verSite, verOk ? "APPLIED" : "FAILED");

    // 3. Call-site wrapper at 0x005B9F9B -> GhostManager::readControlObjectState (0x005B9860)
    g_fnGhostReadCtrlState = reinterpret_cast<FnGhostReadCtrlState>(
        g_exeBase + proffsets::exe::kFn_GhostMgr_ReadCtrlObjState);
    static const uint8_t kCallExpected[5] = {0xE8, 0xC0, 0xF8, 0xFF, 0xFF};
    void* callSite = reinterpret_cast<void*>(g_exeBase + 0x1B9F9B);
    const bool recOk = patchRel32Call(callSite, kCallExpected,
                                      reinterpret_cast<const void*>(&hookShowcaseReadCtrlObjState));
    logLine("[showcase] reconcile_observer call patch at %p: %s", callSite, recOk ? "APPLIED" : "FAILED");

    // 4. Prologue detour on PlayerAction::set (0x005BC890) for tick-exact ADS + burst input
    static const uint8_t kPaExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00};
    void* paTarget = reinterpret_cast<void*>(g_exeBase + 0x1BC890);
    g_origPlayerActionSet = reinterpret_cast<FnPlayerActionSet>(
        installPrologueDetour(paTarget, reinterpret_cast<const void*>(&hookShowcasePlayerActionSet),
                              kPaExpected, sizeof(kPaExpected)));
    logLine("[showcase] player_action_set detour at %p: %s",
            paTarget, g_origPlayerActionSet ? "APPLIED" : "FAILED");
}

void recoilShowcaseTickFrame(void* /*realDev*/, int /*frameIdx*/) {
    if (!g_enabled || !g_exeBase || g_exitRequested) return;

    const DWORD now = GetTickCount();
    if (g_stageStartMs == 0) g_stageStartMs = now;

    void* soldier = getLocalOnFootSoldier();
    if (soldier) {
        pollShotCount(soldier);
    }

    switch (g_stage) {
        case Stage::WaitPlaying: {
            if (getGameStatus() == 1 && getLocalPlayer() != nullptr) {
                g_stage = Stage::AutoSpawn;
                g_stageStartMs = now;
                g_lastSpawnTryMs = 0;
                logLine("[showcase] stage -> AutoSpawn (GameStatus==1 && localPlayer ready)");
            }
            break;
        }
        case Stage::AutoSpawn: {
            if (soldier) {
                g_stage = Stage::AlignWaitPos;
                g_stageStartMs = now;
                g_spawnedAtMs = now;
                float sp = 0.0f, sy = 0.0f;
                readSimAngles(soldier, sp, sy);
                logLine("[showcase] stage -> AlignWaitPos (soldier=%p pitch=%.2f yaw=%.2f)",
                        soldier, sp, sy);
                break;
            }
            if (now - g_stageStartMs >= 300 && (g_lastSpawnTryMs == 0 || now - g_lastSpawnTryMs >= 1400)) {
                g_lastSpawnTryMs = now;
                triggerAutoSpawn();
            }
            break;
        }
        case Stage::AlignWaitPos: {
            if (!soldier) {
                g_stage = Stage::AutoSpawn;
                g_stageStartMs = now;
                g_lastSpawnTryMs = 0;
                break;
            }
            // Wait 550ms for server PlayerSpawn placement onto exact firing lane before aiming
            if (now - g_stageStartMs >= 550) {
                g_stage = Stage::AlignAim;
                g_stageStartMs = now;
                float sp = 0.0f, sy = 0.0f;
                readSimAngles(soldier, sp, sy);
                logLine("[showcase] stage -> AlignAim (cur pitch=%.2f yaw=%.2f -> target pitch=%.2f yaw=%.2f)",
                        sp, sy, g_targetPitch, g_targetYaw);
            }
            break;
        }
        case Stage::AlignAim: {
            if (!soldier) {
                g_stage = Stage::AutoSpawn;
                g_stageStartMs = now;
                g_lastSpawnTryMs = 0;
                break;
            }
            float sp = 0.0f, sy = 0.0f;
            readSimAngles(soldier, sp, sy);
            const bool aligned = std::fabs(wrap180(g_targetYaw - sy)) < 0.06f &&
                                 std::fabs(g_targetPitch - sp) < 0.06f;
            // Ensure weapon draw animation (~2.5s post-spawn in PR) finishes before toggling ADS
            const bool drawDone = (now - g_spawnedAtMs >= 2750);
            if ((aligned && drawDone) || (now - g_stageStartMs >= 2600)) {
                writeSpawnedFlag(); // Start deterministic RTT + jitter at exact phase t=0 now!
                g_adsTicksLeft = 2;
                g_stage = Stage::AdsToggle;
                g_stageStartMs = now;
                logLine("[showcase] stage -> AdsToggle (aligned=%d pitch=%.3f yaw=%.3f drawMs=%u)",
                        aligned ? 1 : 0, sp, sy, static_cast<unsigned>(now - g_spawnedAtMs));
            }
            break;
        }
        case Stage::AdsToggle: {
            if (g_adsTicksLeft <= 0 && now - g_stageStartMs >= 150) {
                g_stage = Stage::AdsSettle;
                g_stageStartMs = now;
                logLine("[showcase] stage -> AdsSettle (waiting 1.2s for deviation + RTT settle)");
            }
            break;
        }
        case Stage::AdsSettle: {
            if (now - g_stageStartMs >= 900) {
                const int32_t curIdx = getCurrentInputIndex();
                // Wait until exact deterministic inputIndex window (10 ticks = 333ms before Shot #1)
                // so SoldierBasedRecoilComp::calcRecoil() uses the identical inputIndex RNG seed!
                if (curIdx > g_fireStartInputIndex - 8) {
                    const int32_t nextIdx = ((curIdx + 39) / 30) * 30;
                    logLine("[showcase] WARN: curIdx=%d already near target %d; bumping fireStartInputIndex -> %d",
                            curIdx, g_fireStartInputIndex, nextIdx);
                    g_fireStartInputIndex = nextIdx;
                }
                if (curIdx >= g_fireStartInputIndex - 10) {
                    writePrerollFlag();
                    openTraceCsv();
                    g_captureActive = true;
                    g_stage = Stage::PreRoll;
                    g_stageStartMs = now;
                    logLine("[showcase] stage -> PreRoll (curIdx=%d -> fireStartInputIndex=%d)",
                            curIdx, g_fireStartInputIndex);
                }
            }
            break;
        }
        case Stage::PreRoll: {
            const int32_t curIdx = getCurrentInputIndex();
            if (curIdx >= g_fireStartInputIndex - 2) {
                g_burstDone = false;
                g_stage = Stage::Firing;
                g_stageStartMs = now;
                logLine("[showcase] stage -> Firing (%d shots, on=%d off=%d ticks, startIdx=%d curIdx=%d)",
                        g_burstShots, g_fireOnTicks, g_fireOffTicks, g_fireStartInputIndex, curIdx);
            }
            break;
        }
        case Stage::Firing: {
            if (g_burstDone) {
                g_tailWritten = 0;
                g_stage = Stage::Tail;
                g_stageStartMs = now;
                logLine("[showcase] stage -> Tail (shots=%u, reconciles=%u, capturing %d tail frames)",
                        g_shotCount, g_reconcileCount.load(std::memory_order_relaxed), g_tailFrames);
            }
            break;
        }
        case Stage::Tail: {
            if (g_tailWritten >= g_tailFrames) {
                g_captureActive = false;
                g_stage = Stage::Done;
                g_exitRequested = true;
                logLine("[showcase] stage -> Done (video_frames=%d shots=%u reconciles=%u); requesting clean exit",
                        g_videoFramesWritten, g_shotCount, g_reconcileCount.load(std::memory_order_relaxed));
                shutdownRecoilShowcase();
                // Flush pr_qol stats cleanly before Overlay closes video FIFO and exits
                if (HMODULE qol = GetModuleHandleA("pr_qol.dll")) {
                    using FnVoid = void(WINAPI*)();
                    if (auto fn = reinterpret_cast<FnVoid>(reinterpret_cast<void*>(GetProcAddress(qol, "PrQol_FlushStats")))) {
                        fn();
                    }
                }
            }
            break;
        }
        case Stage::Done:
            break;
    }
}

bool recoilShowcaseWantsExit() {
    return g_enabled && g_exitRequested;
}

bool recoilShowcaseShouldCaptureFrame() {
    return g_enabled && g_captureActive;
}

void recoilShowcaseOnVideoFrameWritten() {
    if (!g_enabled || !g_captureActive) return;

    const int fIdx = g_videoFramesWritten++;
    if (g_stage == Stage::Tail) ++g_tailWritten;

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double tMs = static_cast<double>(now.QuadPart - g_qpcStart) * 1000.0 / static_cast<double>(g_qpcFreq);

    const uint32_t simTick = g_exeBase
        ? *reinterpret_cast<const uint32_t*>(g_exeBase + proffsets::exe::kGlobal_WorldPrefTickCount)
        : 0u;
    const int32_t inputIdx = getCurrentInputIndex();

    float simP = 0.0f, simY = 0.0f;
    readSimAngles(getLocalOnFootSoldier(), simP, simY);
    float renP = simP, renY = simY;
    readRenderedCameraAngles(renP, renY);

    if (g_csvFp) {
        std::fprintf(g_csvFp,
            "%d,%.3f,%u,%d,%.5f,%.5f,%.5f,%.5f,%u,%u,%d,%.5f,%.5f,%.5f,%d\n",
            fIdx, tMs, simTick, inputIdx,
            renP, renY, simP, simY,
            g_shotCount,
            g_reconcileCount.load(std::memory_order_relaxed),
            g_pendingRecEvents,
            g_pendingRecSnapDeg,
            g_pendingRecDPitch,
            g_pendingRecDYaw,
            static_cast<int>(g_stage));
    }

    g_pendingRecEvents = 0;
    g_pendingRecSnapDeg = 0.0f;
    g_pendingRecDPitch = 0.0f;
    g_pendingRecDYaw = 0.0f;
}

void shutdownRecoilShowcase() {
    if (g_csvFp) {
        std::fflush(g_csvFp);
        std::fclose(g_csvFp);
        g_csvFp = nullptr;
    }
}

} // namespace prbench
