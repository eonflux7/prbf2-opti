#include "mouse_showcase.h"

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
#include <vector>

#include "pr_offsets.h"

namespace prbench {

namespace {

bool g_enabled = false;
bool g_checkedEnv = false;
bool g_initDone = false;
uintptr_t g_exeBase = 0;
uintptr_t g_rendBase = 0;
std::string g_outDir;

// Configurable test parameters (env overrides)
int g_targetTeam = 2;
int g_targetSpawnGroup = 1;
int g_pollHz = 1000;
uint64_t g_seed = 0x50524D53514F4C31ULL; // "PRMSQOL1"
float g_targetYaw = 90.0f;
float g_targetPitch = 0.0f;
DWORD g_spawnedAtMs = 0;

enum class Stage : int {
    WaitPlaying = 0,
    AutoSpawn = 1,
    AlignWaitPos = 2,
    AlignAim = 3,
    PreRoll = 4,
    Running = 5,
    Done = 6,
};

// 11 continuous phases covering both Hipfire and 4x ACOG ADS
enum class PhaseId : uint8_t {
    None = 0,
    HipMicro = 1,
    HipConst = 2,
    HipJitter = 3,
    HipSwipe = 4,
    HipRecoil = 5,
    AdsEnter = 6,
    AdsMicro = 7,
    AdsConst = 8,
    AdsJitter = 9,
    AdsSwipe = 10,
    AdsRecoil = 11,
};

const char* phaseName(uint8_t p) {
    switch (static_cast<PhaseId>(p)) {
        case PhaseId::HipMicro:  return "hip_micro";
        case PhaseId::HipConst:  return "hip_const";
        case PhaseId::HipJitter: return "hip_jitter";
        case PhaseId::HipSwipe:  return "hip_swipe";
        case PhaseId::HipRecoil: return "hip_recoil";
        case PhaseId::AdsEnter:  return "ads_enter";
        case PhaseId::AdsMicro:  return "ads_micro";
        case PhaseId::AdsConst:  return "ads_const";
        case PhaseId::AdsJitter: return "ads_jitter";
        case PhaseId::AdsSwipe:  return "ads_swipe";
        case PhaseId::AdsRecoil: return "ads_recoil";
        default:                 return "none";
    }
}

// Button bitmask stored per pre-synthesized packet
constexpr uint8_t kBtnLmbDown = 1u << 0;
constexpr uint8_t kBtnLmbUp   = 1u << 1;
constexpr uint8_t kBtnRmbDown = 1u << 2;
constexpr uint8_t kBtnRmbUp   = 1u << 3;

struct MousePacket {
    double timeMs;
    int32_t dx;
    int32_t dy;
    uint8_t btnFlags;
    uint8_t phaseId;
    uint8_t isHold;
    uint8_t holdId;
};

Stage g_stage = Stage::WaitPlaying;
DWORD g_stageStartMs = 0;
DWORD g_lastSpawnTryMs = 0;
bool g_spawnFlagWritten = false;
bool g_prerollFlagWritten = false;
bool g_exitRequested = false;

// Pre-synthesized deterministic humanoid mouse trajectory
std::vector<MousePacket> g_packets;
HANDLE g_injThread = nullptr;
std::atomic<bool> g_injStop{false};
std::atomic<bool> g_injDone{false};
std::atomic<bool> g_lmbHeld{false};
std::atomic<bool> g_rmbHeld{false};

// Live atomic counters updated by injector thread and snapshotted per rendered frame
std::atomic<int64_t> g_injTotalDx{0};
std::atomic<int64_t> g_injTotalDy{0};
std::atomic<uint64_t> g_injPacketsSent{0};
std::atomic<uint32_t> g_injCurPhase{0};
std::atomic<uint32_t> g_injIsHold{0};
std::atomic<uint32_t> g_injHoldId{0};
std::atomic<uint32_t> g_injBtnClicks{0};
std::atomic<uint32_t> g_injSendFailures{0};

// Calibration captured right before starting the trajectory
double g_calHipDegPerCountX = 0.03409;
double g_calHipDegPerCountY = 0.03409;
float g_calInitYaw = 90.0f;
float g_calInitPitch = 0.0f;

// Per-frame telemetry CSV
std::FILE* g_csvFp = nullptr;
int64_t g_qpcFreq = 0;
int64_t g_qpcStart = 0;
int g_loggedFrames = 0;

uint32_t g_shotCount = 0;
int32_t g_lastRecoilIdx = -1;
uint32_t g_lastRecoilTick = 0;

std::atomic<uint32_t> g_reconcileCount{0};
float g_pendingRecSnapDeg = 0.0f;
float g_pendingRecDPitch = 0.0f;
float g_pendingRecDYaw = 0.0f;
int g_pendingRecEvents = 0;

using FnPlayerActionSet = void(__thiscall*)(void* actionThis, void* playerInput);
FnPlayerActionSet g_origPlayerActionSet = nullptr;

using FnGhostReadCtrlState = bool(__thiscall*)(void* ghostMgr, void* stream);
FnGhostReadCtrlState g_fnGhostReadCtrlState = nullptr;

using FnSoldierGetMouseMod = float(__thiscall*)(void* soldier);
FnSoldierGetMouseMod g_fnSoldierMouseMod = nullptr;

void logLine(const char* fmt, ...) {
    if (g_outDir.empty()) return;
    std::string p = g_outDir + "\\mouse_showcase.log";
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
    const char* v = std::getenv("PRBENCH_MOUSE_SHOWCASE");
    g_enabled = (v && v[0] == '1');
    const char* outEnv = std::getenv("PRBENCH_OUT_DIR");
    g_outDir = (outEnv && outEnv[0]) ? outEnv : "prbench_out";
    if (const char* s = std::getenv("PRBENCH_SHOWCASE_TEAM")) g_targetTeam = std::atoi(s);
    if (const char* s = std::getenv("PRBENCH_SHOWCASE_SPAWN_GROUP")) g_targetSpawnGroup = std::atoi(s);
    if (const char* s = std::getenv("PRBENCH_MOUSE_POLL_HZ")) {
        g_pollHz = std::clamp(std::atoi(s), 125, 8000);
    }
    if (const char* s = std::getenv("PRBENCH_MOUSE_SEED")) {
        uint64_t parsed = std::strtoull(s, nullptr, 0);
        if (parsed != 0) g_seed = parsed;
    }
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

HWND getEngineHwnd() {
    if (!g_exeBase) return nullptr;
    uint8_t* winObj = *reinterpret_cast<uint8_t* const*>(g_exeBase + proffsets::exe::kGlobal_MainWindow);
    if (!winObj) return nullptr;
    return *reinterpret_cast<HWND*>(winObj + 0x10);
}

void* getActiveControlMap() {
    if (!g_exeBase) return nullptr;
    void* mgr = *reinterpret_cast<void**>(g_exeBase + 0x5FFCB4);
    if (!mgr) return nullptr;
    auto** vt = *reinterpret_cast<void***>(mgr);
    using FnGetActive = void*(__thiscall*)(void*);
    return reinterpret_cast<FnGetActive>(vt[0x34 / 4])(mgr);
}

void readSensitivityParams(void* soldier, float& outPlayerFov, float& outActiveFov,
                           float& outRetailMod, double& outDegPerCountX, double& outDegPerCountY) {
    outPlayerFov = 1.1f;
    outActiveFov = 1.1f;
    outRetailMod = 0.90909f;
    outDegPerCountX = g_calHipDegPerCountX;
    outDegPerCountY = g_calHipDegPerCountY;

    void* lp = getLocalPlayer();
    if (lp) {
        auto** plVt = *reinterpret_cast<void***>(lp);
        using FnGetFloat = float(__thiscall*)(void*);
        using FnGetPtr = void*(__thiscall*)(void*);
        outPlayerFov = reinterpret_cast<FnGetFloat>(plVt[0x8C / 4])(lp);
        void* cam = reinterpret_cast<FnGetPtr>(plVt[0x17C / 4])(lp);
        if (cam) {
            auto** camVt = *reinterpret_cast<void***>(cam);
            outActiveFov = reinterpret_cast<FnGetFloat>(camVt[0x58 / 4])(cam);
        }
    }
    if (soldier && g_fnSoldierMouseMod) {
        const float rm = g_fnSoldierMouseMod(soldier);
        if (std::isfinite(rm) && rm > 0.0f) outRetailMod = rm;
    }
    void* map = getActiveControlMap();
    if (map) {
        auto** vt = *reinterpret_cast<void***>(map);
        using FnAxisScale = float(__thiscall*)(void*, int);
        using FnFloat = float(__thiscall*)(void*);
        using FnBool = bool(__thiscall*)(void*);
        const float sx = reinterpret_cast<FnAxisScale>(vt[0x9C / 4])(map, 0);
        const float sy = reinterpret_cast<FnAxisScale>(vt[0x9C / 4])(map, 1);
        const float sens = reinterpret_cast<FnFloat>(vt[0x8C / 4])(map);
        const float yawF = reinterpret_cast<FnFloat>(vt[0xA8 / 4])(map);
        const float pitchF = reinterpret_cast<FnFloat>(vt[0xAC / 4])(map);
        const bool inv = reinterpret_cast<FnBool>(vt[0x84 / 4])(map);
        double ex = static_cast<double>(sx) * static_cast<double>(sens);
        double ey = static_cast<double>(sy) * static_cast<double>(sens);
        if (yawF > pitchF && pitchF > 0.0f) ex *= static_cast<double>(yawF / pitchF);
        if (pitchF > yawF && yawF > 0.0f) ey *= static_cast<double>(pitchF / yawF);
        if (inv) ey = -ey;
        // Soldier::handlePlayerInput & increaseSoldierCameraTransformation multiply by 5.0 * mouseSpeedMod
        outDegPerCountX = ex * 5.0 * static_cast<double>(outRetailMod);
        outDegPerCountY = ey * 5.0 * static_cast<double>(outRetailMod);
    }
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
        if (tick != 0) {
            ++g_shotCount;
        }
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

// ---------------------------------------------------------------------------
// Deterministic Humanoid Mouse Trajectory Synthesizer
// ---------------------------------------------------------------------------
struct XorShift64 {
    uint64_t s;
    explicit XorShift64(uint64_t seed) : s(seed ? seed : 0x9E3779B97F4A7C15ULL) {}
    uint64_t nextU64() {
        uint64_t x = s;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        s = x;
        return x * 0x2545F4914F6CDD1DULL;
    }
    // Uniform [-1, 1]
    double nextSigned() {
        const double u = static_cast<double>(nextU64() >> 11) * (1.0 / 9007199254740992.0);
        return u * 2.0 - 1.0;
    }
};

// Flash & Hogan minimum-jerk ease: 0 velocity & 0 acceleration at u=0 and u=1
double minJerk(double u) {
    u = std::clamp(u, 0.0, 1.0);
    const double u2 = u * u;
    const double u3 = u2 * u;
    return u3 * (10.0 - 15.0 * u + 6.0 * u2);
}

struct TrajectoryBuilder {
    double dtMs;
    double curMs = 0.0;
    double degPerCountX;
    double degPerCountY;
    double remX = 0.0;
    double remY = 0.0;
    double pinkX = 0.0;
    double pinkY = 0.0;
    uint8_t nextHoldId = 1;
    XorShift64 rng;
    std::vector<MousePacket> pkts;

    TrajectoryBuilder(int pollHz, double dpcX, double dpcY, uint64_t seed)
        : dtMs(1000.0 / static_cast<double>(pollHz)),
          degPerCountX(std::fabs(dpcX) > 1e-6 ? dpcX : 0.03409),
          degPerCountY(std::fabs(dpcY) > 1e-6 ? dpcY : 0.03409),
          rng(seed) {
        pkts.reserve(static_cast<size_t>(pollHz) * 26u);
    }

    void stepCounts(double fx, double fy, uint8_t btnFlags, PhaseId phase, bool isHold, uint8_t holdId) {
        remX += fx;
        remY += fy;
        const int32_t ix = static_cast<int32_t>(std::llround(remX));
        const int32_t iy = static_cast<int32_t>(std::llround(remY));
        remX -= static_cast<double>(ix);
        remY -= static_cast<double>(iy);
        pkts.push_back(MousePacket{curMs, ix, iy, btnFlags, static_cast<uint8_t>(phase),
                                   static_cast<uint8_t>(isHold ? 1 : 0), holdId});
        curMs += dtMs;
    }

    // Hard dead-stop hold: zero counts, zero residual drift (exposes post-stop coasting!)
    void addHold(double durationMs, PhaseId phase, bool recordHold) {
        const uint8_t hid = recordHold ? nextHoldId++ : 0;
        const int steps = std::max(1, static_cast<int>(std::llround(durationMs / dtMs)));
        remX = 0.0;
        remY = 0.0;
        for (int i = 0; i < steps; ++i) {
            pkts.push_back(MousePacket{curMs, 0, 0, 0, static_cast<uint8_t>(phase),
                                       static_cast<uint8_t>(recordHold ? 1 : 0), hid});
            curMs += dtMs;
        }
    }

    // Humanoid minimum-jerk movement with subtle curved wrist arc & physiological tremor
    void addHumanoidMove(double dYawDeg, double dPitchDeg, double durationMs, PhaseId phase,
                         double arcPitchDeg = 0.0, double tremorDeg = 0.0) {
        const int steps = std::max(1, static_cast<int>(std::llround(durationMs / dtMs)));
        const double totalCx = dYawDeg / degPerCountX;
        const double totalCy = dPitchDeg / degPerCountY;
        const double arcCy = arcPitchDeg / degPerCountY;
        const double tremCx = tremorDeg / degPerCountX;
        const double tremCy = tremorDeg / degPerCountY;
        const double phaseOff1 = rng.nextSigned() * 3.14159;
        const double phaseOff2 = rng.nextSigned() * 3.14159;

        double prevX = 0.0;
        double prevY = 0.0;
        for (int i = 1; i <= steps; ++i) {
            const double u = static_cast<double>(i) / static_cast<double>(steps);
            const double s = minJerk(u);
            const double env = std::sin(3.141592653589793 * u); // zero at start & end
            const double tSec = (curMs) * 0.001;
            const double trX = tremCx * env * (0.65 * std::sin(2.0 * 3.14159265 * 9.3 * tSec + phaseOff1) +
                                               0.35 * std::sin(2.0 * 3.14159265 * 13.7 * tSec + phaseOff2));
            const double trY = tremCy * env * (0.60 * std::sin(2.0 * 3.14159265 * 10.9 * tSec + phaseOff2) +
                                               0.40 * std::sin(2.0 * 3.14159265 * 8.1 * tSec + phaseOff1));
            const double bowY = arcCy * 4.0 * u * (1.0 - u);

            const double curX = totalCx * s + trX;
            const double curY = totalCy * s + bowY + trY;
            stepCounts(curX - prevX, curY - prevY, 0, phase, false, 0);
            prevX = curX;
            prevY = curY;
        }
    }

    // Constant smooth humanoid tracking: soft 80ms ramp-in, steady cruise with ~3% human modulation, soft 80ms ramp-out
    void addSmoothTrack(double yawRateDegPerSec, double pitchRateDegPerSec, double durationMs, PhaseId phase) {
        const int steps = std::max(1, static_cast<int>(std::llround(durationMs / dtMs)));
        const double rampMs = std::min(80.0, durationMs * 0.25);
        const double p1 = rng.nextSigned() * 3.14159;
        const double p2 = rng.nextSigned() * 3.14159;
        const double dtSec = dtMs * 0.001;
        for (int i = 0; i < steps; ++i) {
            const double tMs = static_cast<double>(i) * dtMs;
            double env = 1.0;
            if (tMs < rampMs) {
                env = minJerk(tMs / rampMs);
            } else if (durationMs - tMs < rampMs) {
                env = minJerk((durationMs - tMs) / rampMs);
            }
            const double mod = 1.0 + 0.035 * std::sin(2.0 * 3.14159265 * 2.7 * (tMs * 0.001) + p1) +
                                     0.020 * std::sin(2.0 * 3.14159265 * 6.1 * (tMs * 0.001) + p2);
            const double dYaw = yawRateDegPerSec * dtSec * env * mod;
            const double dPitch = pitchRateDegPerSec * dtSec * env * mod;
            stepCounts(dYaw / degPerCountX, dPitch / degPerCountY, 0, phase, false, 0);
        }
    }

    // Jittered / hand-tremor scanning: high-frequency micro-reversals around origin, returning to exact 0
    void addJitterScan(double ampYawDeg, double ampPitchDeg, double durationMs, PhaseId phase) {
        const int steps = std::max(1, static_cast<int>(std::llround(durationMs / dtMs)));
        const double alpha = dtMs / (16.0 + dtMs); // ~16ms 1-pole filter (~10Hz human tremor band)
        double prevX = 0.0;
        double prevY = 0.0;
        for (int i = 1; i <= steps; ++i) {
            const double u = static_cast<double>(i) / static_cast<double>(steps);
            const double env = std::sin(3.141592653589793 * u);
            const double tSec = static_cast<double>(i) * dtMs * 0.001;
            pinkX += alpha * (rng.nextSigned() - pinkX);
            pinkY += alpha * (rng.nextSigned() - pinkY);
            const double sigX = (0.45 * std::sin(2.0 * 3.14159265 * 11.4 * tSec) +
                                 0.30 * std::sin(2.0 * 3.14159265 * 17.8 * tSec + 0.9) +
                                 0.65 * pinkX) * (ampYawDeg / degPerCountX) * env;
            const double sigY = (0.45 * std::sin(2.0 * 3.14159265 * 9.7 * tSec + 0.5) +
                                 0.30 * std::sin(2.0 * 3.14159265 * 15.2 * tSec + 1.7) +
                                 0.65 * pinkY) * (ampPitchDeg / degPerCountY) * env;
            stepCounts(sigX - prevX, sigY - prevY, 0, phase, false, 0);
            prevX = sigX;
            prevY = sigY;
        }
    }

    // Fitts's-Law fast ballistic swipe: primary minimum-jerk flick (slight overshoot) + natural wrist arc + micro-correction
    void addBallisticSwipe(double targetYawDeg, double targetPitchDeg, double flickMs, PhaseId phase) {
        const double overshoot = (targetYawDeg >= 0.0 ? 1.0 : -1.0) * std::min(2.2, std::fabs(targetYawDeg) * 0.035);
        const double primaryYaw = targetYawDeg + overshoot;
        const double arcPitch = (targetYawDeg >= 0.0 ? -1.0 : 1.0) * std::min(2.4, std::fabs(targetYawDeg) * 0.03);
        // Primary ballistic flick
        addHumanoidMove(primaryYaw, targetPitchDeg, flickMs, phase, arcPitch, 0.04);
        // Brief human visual confirmation pause (~35ms)
        addHold(35.0, phase, false);
        // Corrective sub-movement back onto exact target
        addHumanoidMove(-overshoot, 0.0, 95.0, phase, 0.0, 0.015);
    }

    // Humanoid recoil-compensated firing burst using real SendInput LMB clicks + reactive pull-down
    void addRecoilCompBurst(int shots, double cadenceMs, double compPitchDegPerShot,
                            double compYawJitterDeg, PhaseId phase) {
        const double lmbHoldMs = 45.0;
        const double reactionDelayMs = 65.0;
        const double pullDurMs = std::max(100.0, cadenceMs - reactionDelayMs - 25.0);

        for (int s = 0; s < shots; ++s) {
            const int cadenceSteps = std::max(1, static_cast<int>(std::llround(cadenceMs / dtMs)));
            const int lmbHoldSteps = std::max(1, static_cast<int>(std::llround(lmbHoldMs / dtMs)));
            const int reactSteps = std::max(1, static_cast<int>(std::llround(reactionDelayMs / dtMs)));
            const int pullSteps = std::max(1, static_cast<int>(std::llround(pullDurMs / dtMs)));

            // Slight human variation per shot (~+-8% pull, mild horizontal counter-drift)
            const double pullPitchDeg = compPitchDegPerShot * (1.0 + 0.08 * rng.nextSigned());
            const double pullYawDeg = compYawJitterDeg * rng.nextSigned();
            const double pullCx = pullYawDeg / degPerCountX;
            const double pullCy = pullPitchDeg / degPerCountY; // +dy pulls crosshair DOWN against upward kick

            double prevX = 0.0;
            double prevY = 0.0;
            for (int i = 0; i < cadenceSteps; ++i) {
                uint8_t btn = 0;
                if (i == 0) btn |= kBtnLmbDown;
                if (i == lmbHoldSteps) btn |= kBtnLmbUp;

                double fx = 0.0;
                double fy = 0.0;
                if (i >= reactSteps && i < reactSteps + pullSteps) {
                    const double u = static_cast<double>(i - reactSteps + 1) / static_cast<double>(pullSteps);
                    const double m = minJerk(u);
                    const double curX = pullCx * m;
                    const double curY = pullCy * m;
                    fx = curX - prevX;
                    fy = curY - prevY;
                    prevX = curX;
                    prevY = curY;
                }
                stepCounts(fx, fy, btn, phase, false, 0);
            }
        }
    }

    // Real SendInput RMB click to enter ADS
    void addAdsToggle(PhaseId phase) {
        const int downSteps = std::max(1, static_cast<int>(std::llround(70.0 / dtMs)));
        for (int i = 0; i < downSteps; ++i) {
            uint8_t btn = (i == 0) ? kBtnRmbDown : 0;
            stepCounts(0.0, 0.0, btn, phase, false, 0);
        }
        stepCounts(0.0, 0.0, kBtnRmbUp, phase, false, 0);
        // Wait 750ms for 4x ACOG ADS transition & deviation settle
        addHold(750.0, phase, false);
    }
};

void buildHumanoidTrajectory() {
    TrajectoryBuilder tb(g_pollHz, g_calHipDegPerCountX, g_calHipDegPerCountY, g_seed);

    // -----------------------------------------------------------------------
    // BLOCK A: HIPFIRE
    // -----------------------------------------------------------------------
    // 1. Hipfire fine micro-adjustments + dead-stop holds
    tb.addHold(200.0, PhaseId::HipMicro, true);
    tb.addHumanoidMove(+0.45, +0.00, 260.0, PhaseId::HipMicro, 0.0, 0.015);
    tb.addHold(300.0, PhaseId::HipMicro, true);
    tb.addHumanoidMove(-0.30, +0.20, 240.0, PhaseId::HipMicro, 0.0, 0.012);
    tb.addHold(300.0, PhaseId::HipMicro, true);
    tb.addHumanoidMove(+0.22, -0.20, 220.0, PhaseId::HipMicro, 0.0, 0.010);
    tb.addHold(300.0, PhaseId::HipMicro, true);
    tb.addHumanoidMove(-0.37, +0.00, 240.0, PhaseId::HipMicro, 0.0, 0.012);
    tb.addHold(300.0, PhaseId::HipMicro, true);

    // 2. Hipfire constant smooth tracking + dead-stop holds
    tb.addSmoothTrack(+11.0, +0.8, 850.0, PhaseId::HipConst);
    tb.addHold(300.0, PhaseId::HipConst, true);
    tb.addSmoothTrack(-11.0, -0.8, 850.0, PhaseId::HipConst);
    tb.addHold(300.0, PhaseId::HipConst, true);

    // 3. Hipfire jittered / hand-tremor scanning + dead-stop hold
    tb.addJitterScan(1.2, 0.7, 1750.0, PhaseId::HipJitter);
    tb.addHold(300.0, PhaseId::HipJitter, true);

    // 4. Hipfire fast ballistic swipes + sudden hard stops
    tb.addBallisticSwipe(+70.0, -1.5, 220.0, PhaseId::HipSwipe);
    tb.addHold(350.0, PhaseId::HipSwipe, true);
    tb.addBallisticSwipe(-70.0, +1.5, 220.0, PhaseId::HipSwipe);
    tb.addHold(350.0, PhaseId::HipSwipe, true);

    // 5. Hipfire humanoid recoil compensation (5-shot controlled burst)
    tb.addHold(60.0, PhaseId::HipRecoil, false);
    tb.addRecoilCompBurst(5, 260.0, 1.45, 0.35, PhaseId::HipRecoil);
    tb.addHold(450.0, PhaseId::HipRecoil, true);

    // -----------------------------------------------------------------------
    // TRANSITION: Real RMB click into 4x ACOG ADS
    // -----------------------------------------------------------------------
    tb.addAdsToggle(PhaseId::AdsEnter);

    // -----------------------------------------------------------------------
    // BLOCK B: 4x ACOG ADS
    // -----------------------------------------------------------------------
    // 6. ADS ultra-fine micro-adjustments (sub-0.15 deg slow nudges) + dead-stop holds
    tb.addHold(200.0, PhaseId::AdsMicro, true);
    tb.addHumanoidMove(+0.32, +0.00, 320.0, PhaseId::AdsMicro, 0.0, 0.008);
    tb.addHold(300.0, PhaseId::AdsMicro, true);
    tb.addHumanoidMove(-0.22, +0.16, 300.0, PhaseId::AdsMicro, 0.0, 0.008);
    tb.addHold(300.0, PhaseId::AdsMicro, true);
    tb.addHumanoidMove(+0.16, -0.16, 280.0, PhaseId::AdsMicro, 0.0, 0.006);
    tb.addHold(300.0, PhaseId::AdsMicro, true);
    tb.addHumanoidMove(-0.26, +0.00, 300.0, PhaseId::AdsMicro, 0.0, 0.008);
    tb.addHold(300.0, PhaseId::AdsMicro, true);

    // 7. ADS constant smooth tracking + dead-stop holds
    tb.addSmoothTrack(+4.5, +0.35, 850.0, PhaseId::AdsConst);
    tb.addHold(300.0, PhaseId::AdsConst, true);
    tb.addSmoothTrack(-4.5, -0.35, 850.0, PhaseId::AdsConst);
    tb.addHold(300.0, PhaseId::AdsConst, true);

    // 8. ADS fine hand-tremor / jittered scanning + dead-stop hold
    tb.addJitterScan(0.55, 0.35, 1750.0, PhaseId::AdsJitter);
    tb.addHold(300.0, PhaseId::AdsJitter, true);

    // 9. ADS fast target-to-target ballistic swipes + sudden hard stops
    tb.addBallisticSwipe(+28.0, -0.8, 210.0, PhaseId::AdsSwipe);
    tb.addHold(350.0, PhaseId::AdsSwipe, true);
    tb.addBallisticSwipe(-28.0, +0.8, 210.0, PhaseId::AdsSwipe);
    tb.addHold(350.0, PhaseId::AdsSwipe, true);

    // 10. ADS humanoid recoil compensation (5-shot 4x ACOG burst under MP RTT/jitter)
    tb.addHold(60.0, PhaseId::AdsRecoil, false);
    tb.addRecoilCompBurst(5, 360.0, 1.35, 0.25, PhaseId::AdsRecoil);
    tb.addHold(550.0, PhaseId::AdsRecoil, true);

    g_packets = std::move(tb.pkts);
}

void releaseHeldButtons() {
    if (g_lmbHeld.exchange(false, std::memory_order_acq_rel)) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_LEFTUP;
        SendInput(1, &in, sizeof(in));
    }
    if (g_rmbHeld.exchange(false, std::memory_order_acq_rel)) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = MOUSEEVENTF_RIGHTUP;
        SendInput(1, &in, sizeof(in));
    }
}

DWORD WINAPI mouseInjectorThread(LPVOID) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    // Disable Win32/Wine Enhance Pointer Precision (MouseSpeed=0) while SendInput runs so
    // relative (dx, dy) counts reach both DirectInput8 and WM_INPUT 1:1 unaccelerated (matching
    // real hardware USB HID mice), and restore the previous setting cleanly before exiting.
    int savedMouseParams[3] = {0, 0, 0};
    const bool haveSavedSpi = (SystemParametersInfoA(SPI_GETMOUSE, 0, savedMouseParams, 0) != FALSE);
    int linearMouseParams[3] = {0, 0, 0};
    SystemParametersInfoA(SPI_SETMOUSE, 0, linearMouseParams, 0);

    LARGE_INTEGER fq{}, t0{};
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&t0);
    const double qpcPerMs = (fq.QuadPart > 0) ? (static_cast<double>(fq.QuadPart) / 1000.0) : 1.0;

    for (size_t i = 0; i < g_packets.size(); ++i) {
        if (g_injStop.load(std::memory_order_acquire)) break;
        const MousePacket& p = g_packets[i];
        const int64_t targetTick = t0.QuadPart + static_cast<int64_t>(p.timeMs * qpcPerMs);

        for (;;) {
            if (g_injStop.load(std::memory_order_acquire)) break;
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            const int64_t rem = targetTick - now.QuadPart;
            if (rem <= 0) break;
            const double remMs = static_cast<double>(rem) / qpcPerMs;
            if (remMs > 1.5) {
                Sleep(1);
            } else if (remMs > 0.25) {
                SwitchToThread();
            } else {
#if defined(__i386__) || defined(__x86_64__)
                __builtin_ia32_pause();
#endif
            }
        }
        if (g_injStop.load(std::memory_order_acquire)) break;

        g_injCurPhase.store(p.phaseId, std::memory_order_release);
        g_injIsHold.store(p.isHold, std::memory_order_release);
        g_injHoldId.store(p.holdId, std::memory_order_release);

        DWORD flags = 0;
        if (p.dx != 0 || p.dy != 0) flags |= MOUSEEVENTF_MOVE;
        if (p.btnFlags & kBtnLmbDown) {
            flags |= MOUSEEVENTF_LEFTDOWN;
            g_lmbHeld.store(true, std::memory_order_release);
            g_injBtnClicks.fetch_add(1, std::memory_order_relaxed);
        }
        if (p.btnFlags & kBtnLmbUp) {
            flags |= MOUSEEVENTF_LEFTUP;
            g_lmbHeld.store(false, std::memory_order_release);
        }
        if (p.btnFlags & kBtnRmbDown) {
            flags |= MOUSEEVENTF_RIGHTDOWN;
            g_rmbHeld.store(true, std::memory_order_release);
            g_injBtnClicks.fetch_add(1, std::memory_order_relaxed);
        }
        if (p.btnFlags & kBtnRmbUp) {
            flags |= MOUSEEVENTF_RIGHTUP;
            g_rmbHeld.store(false, std::memory_order_release);
        }

        if (flags != 0) {
            INPUT in{};
            in.type = INPUT_MOUSE;
            in.mi.dx = p.dx;
            in.mi.dy = p.dy;
            in.mi.dwFlags = flags;
            const UINT sent = SendInput(1, &in, sizeof(in));
            if (sent == 1) {
                g_injTotalDx.fetch_add(p.dx, std::memory_order_relaxed);
                g_injTotalDy.fetch_add(p.dy, std::memory_order_relaxed);
                g_injPacketsSent.fetch_add(1, std::memory_order_relaxed);
            } else {
                g_injSendFailures.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    releaseHeldButtons();
    if (haveSavedSpi) {
        SystemParametersInfoA(SPI_SETMOUSE, 0, savedMouseParams, 0);
    }
    g_injDone.store(true, std::memory_order_release);
    return 0;
}

void stopInjectorThread() {
    g_injStop.store(true, std::memory_order_release);
    if (g_injThread) {
        WaitForSingleObject(g_injThread, 2000);
        CloseHandle(g_injThread);
        g_injThread = nullptr;
    }
    releaseHeldButtons();
}

// ---------------------------------------------------------------------------
// Passive Reconcile Observer + Setup-Only Alignment Hook
// ---------------------------------------------------------------------------
bool __fastcall hookMouseShowcaseReadCtrlObjState(void* ghostMgr, void* /*edx*/, void* stream) {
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
            if (std::isfinite(mag) && mag >= 0.02f && mag <= 30.0f) {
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

// Only active during setup alignment (AlignWaitPos / AlignAim). Once PreRoll / Running begins,
// this hook is a 100% passive pass-through so real SendInput -> WM_INPUT / DirectInput flows untouched!
void __fastcall hookMouseShowcasePlayerActionSet(void* actionThis, void* /*edx*/, void* playerInput) {
    if (playerInput && (g_stage == Stage::AlignWaitPos || g_stage == Stage::AlignAim)) {
        auto* inputs = static_cast<float*>(playerInput);
        auto* mapFlags = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(playerInput) + 0x100);
        inputs[4] = 0.0f;
        inputs[5] = 0.0f;
        inputs[8] = 0.0f;
        inputs[31] = 0.0f;
        *mapFlags |= (1ULL << 4) | (1ULL << 5) | (1ULL << 8) | (1ULL << 31);

        if (g_stage == Stage::AlignAim) {
            void* sol = getLocalOnFootSoldier();
            float curP = 0.0f, curY = 0.0f;
            if (readSimAngles(sol, curP, curY)) {
                const float errY = wrap180(g_targetYaw - curY);
                const float errP = g_targetPitch - curP;
                if (std::fabs(errY) > 0.02f) {
                    inputs[4] = std::clamp(errY * 0.055f, -0.75f, 0.75f);
                }
                if (std::fabs(errP) > 0.02f) {
                    inputs[5] = std::clamp(errP * 0.055f, -0.75f, 0.75f);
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
    auto fnSelGroup = reinterpret_cast<FnSelInt>(g_exeBase + 0x0E1C30);
    auto fnSelTeam  = reinterpret_cast<FnSelInt>(g_exeBase + 0x0E1CA0);
    auto fnSelKit   = reinterpret_cast<FnSelKit>(g_exeBase + 0x0E1D10);

    static int s_tryIdx = 0;
    static const int kCandidateGroups[4] = {1, 2, 3, 4};
    const int grp = (s_tryIdx == 0) ? g_targetSpawnGroup : kCandidateGroups[s_tryIdx % 4];
    ++s_tryIdx;

    if (s_tryIdx == 1) {
        fnSelTeam(gameLogic, lp, g_targetTeam);
    }
    fnSelKit(gameLogic, lp, 2, 0); // usa_rifleman (M4A1 ACOG 4x)
    fnSelGroup(gameLogic, lp, grp);

    logLine("[mouse_showcase] triggerAutoSpawn(try=%d): team=%d kit=2 unlock=0 group=%d",
            s_tryIdx, g_targetTeam, grp);
}

void writeFlag(const char* name, bool& guard) {
    if (guard || g_outDir.empty()) return;
    guard = true;
    std::string p = g_outDir + "\\" + name;
    if (std::FILE* fp = std::fopen(p.c_str(), "wb")) {
        std::fprintf(fp, "%s\n", name);
        std::fclose(fp);
    }
}

void openTraceCsv() {
    if (g_csvFp || g_outDir.empty()) return;
    std::string p = g_outDir + "\\mouse_trace.csv";
    g_csvFp = std::fopen(p.c_str(), "wb");
    if (g_csvFp) {
        std::fprintf(g_csvFp,
            "frame_idx,time_ms,sim_tick,input_idx,phase,is_hold,hold_id,"
            "inj_packets,inj_dx,inj_dy,"
            "render_pitch,render_yaw,sim_pitch,sim_yaw,"
            "player_fov,active_fov,retail_mod,deg_per_count_x,deg_per_count_y,"
            "shot_count,reconcile_count,rec_events,rec_snap_deg,rec_dpitch,rec_dyaw,is_focused\n");
    }
    LARGE_INTEGER fq{}, now{};
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&now);
    g_qpcFreq = fq.QuadPart > 0 ? fq.QuadPart : 1;
    g_qpcStart = now.QuadPart;
}

void logFrameRow(void* soldier) {
    if (!g_csvFp) return;

    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double tMs = static_cast<double>(now.QuadPart - g_qpcStart) * 1000.0 / static_cast<double>(g_qpcFreq);

    const uint32_t simTick = g_exeBase
        ? *reinterpret_cast<const uint32_t*>(g_exeBase + proffsets::exe::kGlobal_WorldPrefTickCount)
        : 0u;
    const int32_t inputIdx = getCurrentInputIndex();

    float simP = 0.0f, simY = 0.0f;
    readSimAngles(soldier, simP, simY);
    float renP = simP, renY = simY;
    readRenderedCameraAngles(renP, renY);

    float pFov = 1.1f, aFov = 1.1f, rMod = 0.90909f;
    double dpcX = g_calHipDegPerCountX, dpcY = g_calHipDegPerCountY;
    readSensitivityParams(soldier, pFov, aFov, rMod, dpcX, dpcY);

    HWND hwnd = getEngineHwnd();
    const int focused = (hwnd && GetForegroundWindow() == hwnd) ? 1 : 0;

    std::fprintf(g_csvFp,
        "%d,%.3f,%u,%d,%s,%u,%u,%llu,%lld,%lld,"
        "%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,%.7f,%.7f,"
        "%u,%u,%d,%.5f,%.5f,%.5f,%d\n",
        g_loggedFrames++,
        tMs,
        simTick,
        inputIdx,
        phaseName(static_cast<uint8_t>(g_injCurPhase.load(std::memory_order_acquire))),
        static_cast<unsigned>(g_injIsHold.load(std::memory_order_acquire)),
        static_cast<unsigned>(g_injHoldId.load(std::memory_order_acquire)),
        static_cast<unsigned long long>(g_injPacketsSent.load(std::memory_order_relaxed)),
        static_cast<long long>(g_injTotalDx.load(std::memory_order_relaxed)),
        static_cast<long long>(g_injTotalDy.load(std::memory_order_relaxed)),
        renP, renY, simP, simY,
        pFov, aFov, rMod, dpcX, dpcY,
        g_shotCount,
        g_reconcileCount.load(std::memory_order_relaxed),
        g_pendingRecEvents,
        g_pendingRecSnapDeg,
        g_pendingRecDPitch,
        g_pendingRecDYaw,
        focused);

    g_pendingRecEvents = 0;
    g_pendingRecSnapDeg = 0.0f;
    g_pendingRecDPitch = 0.0f;
    g_pendingRecDYaw = 0.0f;
}

} // namespace

bool mouseShowcaseEnabled() {
    ensureEnv();
    return g_enabled;
}

void initMouseShowcaseAtDirect3DCreate9() {
    ensureEnv();
    if (!g_enabled || g_initDone) return;
    g_initDone = true;

    g_exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (!g_exeBase) return;

    g_fnSoldierMouseMod = reinterpret_cast<FnSoldierGetMouseMod>(
        g_exeBase + proffsets::exe::kFn_Soldier_GetMouseSpeedMod);

    // 1. BF2Engine::startGame (0x00404B1B): bypass Flash menuFlow branch for direct +joinServer
    static const uint8_t kExpected[6] = {0x80, 0x7D, 0x0C, 0x00, 0x74, 0x3B};
    static const uint8_t kPatched[6]  = {0x80, 0x7D, 0x0C, 0x00, 0xEB, 0x3B};
    void* site = reinterpret_cast<void*>(g_exeBase + 0x004B1B);
    const bool ok = patchBytes(site, kExpected, kPatched, sizeof(kExpected));
    logLine("[mouse_showcase] direct_join patch at %p: %s", site, ok ? "APPLIED" : "FAILED");

    // 2. BuildNrUtil::getNetVersionNumber (0x004320B0): match retail PRBF2_w32ded.exe
    static const uint8_t kVerExpected[6] = {0xB8, 0x00, 0x51, 0x0C, 0x15, 0xC3};
    static const uint8_t kVerPatched[6]  = {0xB8, 0x01, 0x51, 0x0C, 0x15, 0xC3};
    void* verSite = reinterpret_cast<void*>(g_exeBase + 0x0320B0);
    const bool verOk = patchBytes(verSite, kVerExpected, kVerPatched, sizeof(kVerExpected));
    logLine("[mouse_showcase] net_version patch at %p: %s", verSite, verOk ? "APPLIED" : "FAILED");

    // 3. Call-site wrapper at 0x005B9F9B -> GhostManager::readControlObjectState (0x005B9860)
    g_fnGhostReadCtrlState = reinterpret_cast<FnGhostReadCtrlState>(
        g_exeBase + proffsets::exe::kFn_GhostMgr_ReadCtrlObjState);
    static const uint8_t kCallExpected[5] = {0xE8, 0xC0, 0xF8, 0xFF, 0xFF};
    void* callSite = reinterpret_cast<void*>(g_exeBase + 0x1B9F9B);
    const bool recOk = patchRel32Call(callSite, kCallExpected,
                                      reinterpret_cast<const void*>(&hookMouseShowcaseReadCtrlObjState));
    logLine("[mouse_showcase] reconcile_observer call patch at %p: %s", callSite, recOk ? "APPLIED" : "FAILED");

    // 4. Prologue detour on PlayerAction::set (0x005BC890) for setup-only alignment
    static const uint8_t kPaExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00};
    void* paTarget = reinterpret_cast<void*>(g_exeBase + 0x1BC890);
    g_origPlayerActionSet = reinterpret_cast<FnPlayerActionSet>(
        installPrologueDetour(paTarget, reinterpret_cast<const void*>(&hookMouseShowcasePlayerActionSet),
                              kPaExpected, sizeof(kPaExpected)));
    logLine("[mouse_showcase] player_action_set detour at %p: %s (poll_hz=%d seed=0x%llx)",
            paTarget, g_origPlayerActionSet ? "APPLIED" : "FAILED",
            g_pollHz, static_cast<unsigned long long>(g_seed));
}

void mouseShowcaseTickFrame(void* /*realDev*/, int /*frameIdx*/) {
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
                logLine("[mouse_showcase] stage -> AutoSpawn");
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
                logLine("[mouse_showcase] stage -> AlignWaitPos (soldier=%p pitch=%.2f yaw=%.2f)",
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
            if (now - g_stageStartMs >= 550) {
                g_stage = Stage::AlignAim;
                g_stageStartMs = now;
                logLine("[mouse_showcase] stage -> AlignAim");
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
            const bool drawDone = (now - g_spawnedAtMs >= 2850);
            if ((aligned && drawDone) || (now - g_stageStartMs >= 3200)) {
                writeFlag("spawned.flag", g_spawnFlagWritten);
                HWND hwnd = getEngineHwnd();
                if (hwnd && IsWindow(hwnd)) {
                    SetForegroundWindow(hwnd);
                }
                g_stage = Stage::PreRoll;
                g_stageStartMs = now;
                logLine("[mouse_showcase] stage -> PreRoll (aligned=%d pitch=%.3f yaw=%.3f hwnd=%p fg=%d)",
                        aligned ? 1 : 0, sp, sy, hwnd, (hwnd && GetForegroundWindow() == hwnd) ? 1 : 0);
            }
            break;
        }
        case Stage::PreRoll: {
            // Wait 800ms after RTT proxy activation so client clock settles before real SendInput starts
            if (now - g_stageStartMs >= 800) {
                writeFlag("preroll.flag", g_prerollFlagWritten);
                float pFov = 1.1f, aFov = 1.1f, rMod = 0.90909f;
                readSensitivityParams(soldier, pFov, aFov, rMod, g_calHipDegPerCountX, g_calHipDegPerCountY);
                readSimAngles(soldier, g_calInitPitch, g_calInitYaw);
                buildHumanoidTrajectory();
                openTraceCsv();

                // Clear any setup-phase reconcile telemetry from AlignAim/PreRoll before starting Running
                g_reconcileCount.store(0, std::memory_order_relaxed);
                g_pendingRecEvents = 0;
                g_pendingRecSnapDeg = 0.0f;
                g_pendingRecDPitch = 0.0f;
                g_pendingRecDYaw = 0.0f;

                g_injStop.store(false, std::memory_order_release);
                g_injDone.store(false, std::memory_order_release);
                g_injThread = CreateThread(nullptr, 0, mouseInjectorThread, nullptr, 0, nullptr);
                g_stage = Stage::Running;
                g_stageStartMs = now;

                HWND hwnd = getEngineHwnd();
                logLine("[mouse_showcase] stage -> Running (packets=%zu poll_hz=%d hip_dpc=(%.6f,%.6f) fov=%.3f/%.3f rmod=%.5f init=(%.3f,%.3f) fg=%d)",
                        g_packets.size(), g_pollHz, g_calHipDegPerCountX, g_calHipDegPerCountY,
                        pFov, aFov, rMod, g_calInitPitch, g_calInitYaw,
                        (hwnd && GetForegroundWindow() == hwnd) ? 1 : 0);
            }
            break;
        }
        case Stage::Running: {
            logFrameRow(soldier);
            if (g_injDone.load(std::memory_order_acquire)) {
                stopInjectorThread();
                g_stage = Stage::Done;
                g_exitRequested = true;
                logLine("[mouse_showcase] stage -> Done (frames=%d sent_pkts=%llu total_d=(%lld,%lld) clicks=%u send_fail=%u shots=%u reconciles=%u)",
                        g_loggedFrames,
                        static_cast<unsigned long long>(g_injPacketsSent.load(std::memory_order_relaxed)),
                        static_cast<long long>(g_injTotalDx.load(std::memory_order_relaxed)),
                        static_cast<long long>(g_injTotalDy.load(std::memory_order_relaxed)),
                        static_cast<unsigned>(g_injBtnClicks.load(std::memory_order_relaxed)),
                        static_cast<unsigned>(g_injSendFailures.load(std::memory_order_relaxed)),
                        g_shotCount,
                        g_reconcileCount.load(std::memory_order_relaxed));
                shutdownMouseShowcase();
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

bool mouseShowcaseWantsExit() {
    return g_enabled && g_exitRequested;
}

void shutdownMouseShowcase() {
    stopInjectorThread();
    if (g_csvFp) {
        std::fflush(g_csvFp);
        std::fclose(g_csvFp);
        g_csvFp = nullptr;
    }
}

} // namespace prbench
