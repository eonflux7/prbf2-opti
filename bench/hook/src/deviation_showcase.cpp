#include "deviation_showcase.h"

#include <d3d9.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "imgui.h"
#include "pr_offsets.h"

namespace prbench {

namespace {

bool g_enabled = false;
bool g_checkedEnv = false;
bool g_initDone = false;
uintptr_t g_exeBase = 0;
uintptr_t g_rendBase = 0;
std::string g_outDir;
std::string g_scriptPath;

int g_targetTeam = 2;
int g_targetKit = 2;
int g_targetUnlock = 0;
int g_targetSpawnGroup = 1;
int g_initWeaponSlot = 0;   // optional weapon slot select right after spawn (1..9; 0 = keep default)
float g_targetYaw = 90.0f;
float g_targetPitch = 0.85f;
float g_targetPos[3] = {-283.846f, 26.05f, 24.676f}; // Exact 40.2m fixed target chest bullseye
bool g_use3dTargetAim = true;
float g_targetDistM = 40.2f;
bool g_drawOverlay = true;
int g_totalTicks = 300;     // 10s default @ 30 Hz sim ticks
DWORD g_drawWaitMs = 3000;  // minimum ms after spawn before Active (raise to 4300+ for M240B delayToUse=3.8s)

enum class Stage : int {
    WaitPlaying = 0,
    AutoSpawn = 1,
    AlignWaitPos = 2,
    WeaponPrep = 3,
    AlignAim = 4,
    Active = 5,
    Done = 6,
};

Stage g_stage = Stage::WaitPlaying;
DWORD g_stageStartMs = 0;
DWORD g_lastSpawnTryMs = 0;
DWORD g_spawnedAtMs = 0;
bool g_captureActive = false;
bool g_exitRequested = false;

bool g_activeTickBaseSet = false;
uint32_t g_activeStartTick = 0;
int32_t g_lastRelTick = -1;
int g_weaponPrepSlotTicks = 0;
int g_videoFramesWritten = 0;

// Scripted tick commands loaded from PRBENCH_DEV_SCRIPT
struct ScriptCmd {
    int startTick = 0;
    int endTick = 0;
    std::string action;
    float arg1 = 0.0f;
    float arg2 = 0.0f;
    int phaseId = 0;
};

std::vector<ScriptCmd> g_script;
int g_currentPhaseId = 0;

// Live SoldierDeviationComp + template snapshot
struct DevState {
    bool valid = false;
    float deviation = 0.0f;
    float minDev = 0.0f;
    float fireDev = 0.0f;
    float speedDev = 0.0f;
    float turnDev = 0.0f;
    float miscDev = 0.0f;
    float fireDevMax = 1.0f;
    float speedDevMax = 2.0f;
    float turnDevMax = 5.0f;
    float miscDevMax = 10.56f;
    float poseMod = 1.0f;
    float zoomMod = 1.0f;
    int zoomed = 0;
    int pose = 0;
    int firing = 0;
    int ammoInMag = 0;
};

DevState g_dev{};

// 3D bullet impact pips pinned onto the 40m target plane for visual feedback
struct BulletPip {
    float worldPos[3];
    float devAtShot;
    float fireDevPre;
    float miscDevPre;
    uint8_t dummyProj;
    int phaseId;
    int frameBorn;
};

std::vector<BulletPip> g_pips;
CRITICAL_SECTION g_pipCs;
bool g_pipCsInit = false;

// Telemetry CSV handles
std::FILE* g_traceCsv = nullptr;
std::FILE* g_shotsCsv = nullptr;
int64_t g_qpcFreq = 1;
int64_t g_qpcStart = 0;
std::atomic<uint32_t> g_shotSeq{0};

// Baseline aim reference recorded at start of Active stage (for recoil + deviation 40m plot)
bool g_refAimValid = false;
float g_refOrigin[3] = {};
float g_refFwd[3] = {};
float g_refRight[3] = {};
float g_refUp[3] = {};

// Cached camera projection for overlay
struct CamProj {
    bool valid = false;
    float vp[16] = {};
    float pos[3] = {};
    float right[3] = {};
    float up[3] = {};
    float fwd[3] = {};
    float screenW = 1280.0f;
    float screenH = 720.0f;
};
CamProj g_cam{};

// Detour trampolines
using FnPlayerActionSet = void(__thiscall*)(void* actionThis, void* playerInput);
FnPlayerActionSet g_origPlayerActionSet = nullptr;

using FnDeviationPostFire = void(__thiscall*)(void* devCompIface, void* event);
FnDeviationPostFire g_origDeviationPostFire = nullptr;

void logLine(const char* fmt, ...) {
    if (g_outDir.empty()) return;
    std::string p = g_outDir + "\\deviation_showcase.log";
    if (std::FILE* fp = std::fopen(p.c_str(), "ab")) {
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(fp, fmt, ap);
        va_end(ap);
        std::fputc('\n', fp);
        std::fclose(fp);
    }
}

bool isReadable(const void* ptr, size_t len) {
    if (!ptr || len == 0) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    const DWORD p = mbi.Protect & 0xFF;
    return p == PAGE_READONLY || p == PAGE_READWRITE || p == PAGE_WRITECOPY ||
           p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE || p == PAGE_EXECUTE_WRITECOPY;
}

void loadScriptFile() {
    g_script.clear();
    if (g_scriptPath.empty()) return;
    std::ifstream in(g_scriptPath);
    if (!in.is_open()) {
        logLine("[dev_showcase] WARN: failed to open script %s", g_scriptPath.c_str());
        return;
    }
    std::string line;
    int maxEnd = 0;
    while (std::getline(in, line)) {
        auto hash = line.find('#');
        if (hash != std::string::npos) line = line.substr(0, hash);
        std::istringstream iss(line);
        ScriptCmd c{};
        if (!(iss >> c.startTick >> c.endTick >> c.action)) continue;
        iss >> c.arg1 >> c.arg2 >> c.phaseId;
        if (c.endTick > maxEnd) maxEnd = c.endTick;
        g_script.push_back(c);
    }
    if (maxEnd > 0 && std::getenv("PRBENCH_DEV_TOTAL_TICKS") == nullptr) {
        g_totalTicks = maxEnd + 15;
    }
    logLine("[dev_showcase] Loaded %zu script commands (totalTicks=%d) from %s",
            g_script.size(), g_totalTicks, g_scriptPath.c_str());
}

void ensureEnv() {
    if (g_checkedEnv) return;
    g_checkedEnv = true;
    const char* v = std::getenv("PRBENCH_DEVIATION_SHOWCASE");
    g_enabled = (v && v[0] == '1');
    if (!g_enabled) return;

    if (const char* s = std::getenv("PRBENCH_OUT_DIR"); s && s[0]) g_outDir = s;
    else g_outDir = "prbench_out";
    if (const char* s = std::getenv("PRBENCH_DEV_SCRIPT"); s && s[0]) g_scriptPath = s;
    if (const char* s = std::getenv("PRBENCH_DEV_TEAM")) g_targetTeam = std::atoi(s);
    if (const char* s = std::getenv("PRBENCH_DEV_KIT")) g_targetKit = std::atoi(s);
    if (const char* s = std::getenv("PRBENCH_DEV_UNLOCK")) g_targetUnlock = std::atoi(s);
    if (const char* s = std::getenv("PRBENCH_DEV_SPAWN_GROUP")) g_targetSpawnGroup = std::atoi(s);
    if (const char* s = std::getenv("PRBENCH_DEV_WEAPON_SLOT")) g_initWeaponSlot = std::clamp(std::atoi(s), 0, 9);
    if (const char* s = std::getenv("PRBENCH_DEV_YAW")) g_targetYaw = static_cast<float>(std::atof(s));
    if (const char* s = std::getenv("PRBENCH_DEV_PITCH")) g_targetPitch = static_cast<float>(std::atof(s));
    if (const char* s = std::getenv("PRBENCH_DEV_TARGET_X")) g_targetPos[0] = static_cast<float>(std::atof(s));
    if (const char* s = std::getenv("PRBENCH_DEV_TARGET_Y")) g_targetPos[1] = static_cast<float>(std::atof(s));
    if (const char* s = std::getenv("PRBENCH_DEV_TARGET_Z")) g_targetPos[2] = static_cast<float>(std::atof(s));
    if (const char* s = std::getenv("PRBENCH_DEV_DIST_M")) g_targetDistM = std::max(5.0f, static_cast<float>(std::atof(s)));
    if (const char* s = std::getenv("PRBENCH_DEV_DRAW_OVERLAY")) g_drawOverlay = (std::atoi(s) != 0);
    if (const char* s = std::getenv("PRBENCH_DEV_TOTAL_TICKS")) g_totalTicks = std::clamp(std::atoi(s), 30, 3600);
    if (const char* s = std::getenv("PRBENCH_DEV_DRAW_WAIT_MS")) g_drawWaitMs = static_cast<DWORD>(std::clamp(std::atoi(s), 1000, 12000));

    loadScriptFile();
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

int getGameStatus() {
    if (!g_exeBase) return -1;
    void* gl = *reinterpret_cast<void* const*>(g_exeBase + proffsets::exe::kGlobal_GameLogic);
    if (!gl || !isReadable(gl, 4)) return 0;
    auto** vt = *reinterpret_cast<void***>(gl);
    using FnGetStatus = int32_t(__thiscall*)(void*);
    return reinterpret_cast<FnGetStatus>(vt[0x158 / 4])(gl);
}

void* getLocalPlayer() {
    if (!g_exeBase) return nullptr;
    void* pm = *reinterpret_cast<void* const*>(g_exeBase + proffsets::exe::kGlobal_PlayerManager);
    if (!pm || !isReadable(pm, 4)) return nullptr;
    auto** vt = *reinterpret_cast<void***>(pm);
    using FnGetLocal = void*(__thiscall*)(void*);
    return reinterpret_cast<FnGetLocal>(vt[0x30 / 4])(pm);
}

bool isPlayerAlive(void* player) {
    if (!player || !isReadable(player, 4)) return false;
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
    if (!v || v != dv || !isReadable(v, 0x260)) return nullptr;
    const auto* sb = static_cast<const uint8_t*>(v);
    if (*reinterpret_cast<void* const*>(sb + 0x28) != nullptr) return nullptr;
    if (*reinterpret_cast<void* const*>(sb + 0x254) != nullptr) return nullptr;
    return v;
}

void* getSoldierActiveWeaponFace(void* soldier) {
    if (!soldier || !g_exeBase) return nullptr;
    const auto* sb = static_cast<const uint8_t*>(soldier);
    void* tmpl = *reinterpret_cast<void* const*>(sb + 0x14);
    if (!tmpl || !isReadable(tmpl, 4)) return nullptr;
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
    if (!item || !isReadable(item, 4)) return nullptr;
    const uint32_t iidWeapon = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_IID_IWeaponObject);
    auto** itemVt = *reinterpret_cast<void***>(item);
    using FnQI = void*(__thiscall*)(void*, uint32_t);
    return reinterpret_cast<FnQI>(itemVt[0x0C / 4])(item, iidWeapon);
}

bool readDevStateFromIface(void* devCompIface, void* soldier, void* weaponFace, DevState& out) {
    if (!devCompIface || !isReadable(devCompIface, 0x48)) return false;
    const auto* dc = static_cast<const uint8_t*>(devCompIface);
    // devCompIface is IWeaponDeviationComp* at DeviationComp + 0x10:
    //   +0x04 = m_deviation (+0x14)
    //   +0x08 = m_fireDeviation (+0x18)
    //   +0x18 = m_template (+0x28)
    //   +0x20 = m_turnDeviation (+0x30)
    //   +0x24 = m_speedDeviation (+0x34)
    //   +0x28 = m_miscDeviation (+0x38)
    //   +0x2C = m_poseModifier (+0x3C)
    //   +0x30 = m_zoomModifier (+0x40)
    //   +0x34 = m_zoomed (+0x44)
    //   +0x40 = m_soldierTemplate (+0x50)
    const float dev = *reinterpret_cast<const float*>(dc + 0x04);
    const float fireD = *reinterpret_cast<const float*>(dc + 0x08);
    const float turnD = *reinterpret_cast<const float*>(dc + 0x20);
    const float speedD = *reinterpret_cast<const float*>(dc + 0x24);
    const float miscD = *reinterpret_cast<const float*>(dc + 0x28);
    const float poseM = *reinterpret_cast<const float*>(dc + 0x2C);
    const float zoomM = *reinterpret_cast<const float*>(dc + 0x30);
    const uint8_t zoomed = *(dc + 0x34);

    if (!std::isfinite(dev) || !std::isfinite(fireD)) return false;

    out.valid = true;
    out.deviation = dev;
    out.fireDev = fireD;
    out.turnDev = std::isfinite(turnD) ? turnD : 0.0f;
    out.speedDev = std::isfinite(speedD) ? speedD : 0.0f;
    out.miscDev = std::isfinite(miscD) ? miscD : 0.0f;
    out.poseMod = std::isfinite(poseM) ? poseM : 1.0f;
    out.zoomMod = std::isfinite(zoomM) ? zoomM : 1.0f;
    out.zoomed = zoomed ? 1 : 0;

    void* tmpl = *reinterpret_cast<void* const*>(dc + 0x40);
    if (!tmpl || !isReadable(tmpl, 0x5C)) {
        tmpl = *reinterpret_cast<void* const*>(dc + 0x18);
    }
    if (tmpl && isReadable(tmpl, 0x18)) {
        const auto* tb = static_cast<const uint8_t*>(tmpl);
        out.fireDevMax = *reinterpret_cast<const float*>(tb + 0x10);
        out.minDev = *reinterpret_cast<const float*>(tb + 0x14);
        if (isReadable(tmpl, 0x5C)) {
            const float tmax = *reinterpret_cast<const float*>(tb + 0x2C);
            const float smax = *reinterpret_cast<const float*>(tb + 0x3C);
            const float mmax = *reinterpret_cast<const float*>(tb + 0x48);
            if (std::isfinite(tmax) && tmax > 0.0f) out.turnDevMax = tmax;
            if (std::isfinite(smax) && smax > 0.0f) out.speedDevMax = smax;
            if (std::isfinite(mmax) && mmax > 0.0f) out.miscDevMax = mmax;
        }
    }

    if (soldier && isReadable(soldier, 0x240)) {
        out.pose = *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(soldier) + 0x230);
    }
    if (weaponFace && isReadable(weaponFace, 4)) {
        auto** wvt = *reinterpret_cast<void***>(weaponFace);
        if (wvt && isReadable(wvt + (0x94 / 4), 4)) {
            using FnIsFiring = bool(__thiscall*)(void*);
            using FnGetAmmo = int32_t(__thiscall*)(void*, uint32_t);
            out.firing = reinterpret_cast<FnIsFiring>(wvt[0x1C / 4])(weaponFace) ? 1 : 0;
            out.ammoInMag = reinterpret_cast<FnGetAmmo>(wvt[0x94 / 4])(weaponFace, 0);
        }
    }
    return true;
}

bool readLocalDevState(void* soldier, DevState& out) {
    void* wf = getSoldierActiveWeaponFace(soldier);
    if (!wf || !isReadable(wf, 0x38)) return false;
    void* devFace = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(wf) + 0x30);
    return readDevStateFromIface(devFace, soldier, wf, out);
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

bool readCameraProj(CamProj& out) {
    if (!g_rendBase) {
        g_rendBase = reinterpret_cast<uintptr_t>(GetModuleHandleA("RendDX9.dll"));
    }
    if (!g_rendBase) return false;

    void* renderer = *reinterpret_cast<void* const*>(g_rendBase + proffsets::renddx9::kGlobal_Renderer);
    if (!renderer || !isReadable(renderer, 4)) return false;
    auto** rvt = *reinterpret_cast<void***>(renderer);
    using FnGetView = void*(__thiscall*)(void*);
    void* view = reinterpret_cast<FnGetView>(rvt[0x50 / 4])(renderer);
    if (!view || !isReadable(view, 4)) return false;

    using FnGetMat = const float*(__thiscall*)(void*);
    auto fnGetVp = reinterpret_cast<FnGetMat>(g_rendBase + proffsets::renddx9::kFn_RenderView_GetViewProj);
    auto** vvt = *reinterpret_cast<void***>(view);
    const float* vp = fnGetVp(view);
    const float* camWorld = reinterpret_cast<FnGetMat>(vvt[0x64 / 4])(view);
    if (!vp || !camWorld) return false;

    std::memcpy(out.vp, vp, 16 * sizeof(float));
    out.right[0] = camWorld[0];  out.right[1] = camWorld[1];  out.right[2] = camWorld[2];
    out.up[0]    = camWorld[4];  out.up[1]    = camWorld[5];  out.up[2]    = camWorld[6];
    out.fwd[0]   = camWorld[8];  out.fwd[1]   = camWorld[9];  out.fwd[2]   = camWorld[10];
    out.pos[0]   = camWorld[12]; out.pos[1]   = camWorld[13]; out.pos[2]   = camWorld[14];
    out.valid = std::isfinite(out.vp[0]) && std::isfinite(out.pos[0]);
    return out.valid;
}

bool projectWorldToScreen(const float vp[16], float w, float h, const float p[3], ImVec2& out) {
    const float cx = p[0] * vp[0] + p[1] * vp[4] + p[2] * vp[8]  + vp[12];
    const float cy = p[0] * vp[1] + p[1] * vp[5] + p[2] * vp[9]  + vp[13];
    const float cw = p[0] * vp[3] + p[1] * vp[7] + p[2] * vp[11] + vp[15];
    if (!(cw > 0.05f) || !std::isfinite(cw)) return false;
    const float invW = 1.0f / cw;
    const float ndcX = cx * invW;
    const float ndcY = cy * invW;
    out.x = (ndcX * 0.5f + 0.5f) * w;
    out.y = (0.5f - ndcY * 0.5f) * h;
    return std::isfinite(out.x) && std::isfinite(out.y);
}

void readRenderedCameraAngles(float& outPitch, float& outYaw) {
    if (!g_cam.valid) return;
    constexpr float kRadToDeg = 57.29577951308232f;
    const float clampedY = std::clamp(g_cam.fwd[1], -1.0f, 1.0f);
    outPitch = -std::asin(clampedY) * kRadToDeg;
    outYaw = std::atan2(g_cam.fwd[0], g_cam.fwd[2]) * kRadToDeg;
}

// Detour on DeviationComp::postFire (0x00623770) to capture exact pre- vs post-deviation
// velocity vectors for EVERY local bullet fired!
void __fastcall hookDevShowcasePostFire(void* devCompIface, void* /*edx*/, void* eventPtr) {
    if (!g_captureActive || !devCompIface || !eventPtr || !isReadable(eventPtr, 0x18)) {
        g_origDeviationPostFire(devCompIface, eventPtr);
        return;
    }

    auto* dc = static_cast<uint8_t*>(devCompIface);
    void* firearm = isReadable(dc - 0x04, 8) ? *reinterpret_cast<void* const*>(dc - 0x04) : nullptr;
    void* owner = nullptr;
    if (firearm && isReadable(firearm, 0x1E8)) {
        void* weakCtrl = *reinterpret_cast<void* const*>(static_cast<uint8_t*>(firearm) + 0x1E4);
        if (weakCtrl && isReadable(weakCtrl, 8)) {
            owner = *reinterpret_cast<void* const*>(static_cast<uint8_t*>(weakCtrl) + 0x04);
        }
    }
    void* lp = getLocalPlayer();
    if (!lp || owner != lp) {
        g_origDeviationPostFire(devCompIface, eventPtr);
        return;
    }

    auto* ev = static_cast<uint8_t*>(eventPtr);
    void* proj = *reinterpret_cast<void* const*>(ev + 0x04);
    const int32_t projIdx = *reinterpret_cast<const int32_t*>(ev + 0x08);
    const uint8_t dummyProj = *(ev + 0x10);

    float preVel[3] = {};
    float projMat[16] = {};
    bool havePre = false;
    void* physNode = nullptr;

    if (proj && isReadable(proj, 0x4C)) {
        auto** pvt = *reinterpret_cast<void***>(proj);
        using FnGetMat = const float*(__thiscall*)(void*);
        if (pvt && isReadable(pvt + (0x80 / 4), 4)) {
            const float* m = reinterpret_cast<FnGetMat>(pvt[0x80 / 4])(proj);
            if (m && isReadable(m, 64)) {
                std::memcpy(projMat, m, 64);
            }
        }
        physNode = *reinterpret_cast<void* const*>(static_cast<uint8_t*>(proj) + 0x44);
        if (physNode && isReadable(physNode, 4)) {
            auto** nvt = *reinterpret_cast<void***>(physNode);
            using FnGetVec = const float*(__thiscall*)(void*);
            if (nvt && isReadable(nvt + (0x5C / 4), 4)) {
                const float* v = reinterpret_cast<FnGetVec>(nvt[0x5C / 4])(physNode);
                if (v && isReadable(v, 12)) {
                    preVel[0] = v[0]; preVel[1] = v[1]; preVel[2] = v[2];
                    havePre = true;
                }
            }
        }
    }

    DevState preDev{};
    void* soldier = getLocalOnFootSoldier();
    readDevStateFromIface(devCompIface, soldier, getSoldierActiveWeaponFace(soldier), preDev);

    // Let retail DeviationComp::postFire apply exact g_normalTable deviation & add fireDev!
    g_origDeviationPostFire(devCompIface, eventPtr);

    if (!havePre || !physNode) return;

    float postVel[3] = {};
    {
        auto** nvt = *reinterpret_cast<void***>(physNode);
        using FnGetVec = const float*(__thiscall*)(void*);
        const float* v = reinterpret_cast<FnGetVec>(nvt[0x5C / 4])(physNode);
        if (!v || !isReadable(v, 12)) return;
        postVel[0] = v[0]; postVel[1] = v[1]; postVel[2] = v[2];
    }

    const float vLen = std::sqrt(preVel[0] * preVel[0] + preVel[1] * preVel[1] + preVel[2] * preVel[2]);
    if (!(vLen > 1.0f)) return;

    const float dv[3] = {postVel[0] - preVel[0], postVel[1] - preVel[1], postVel[2] - preVel[2]};
    // Projectile transform: row0 (m[0..2]) = Right, row1 (m[4..6]) = Up, row2 (m[8..10]) = Forward
    const float invPct = 100.0f / vLen;
    const float devRightPct = (dv[0] * projMat[0] + dv[1] * projMat[1] + dv[2] * projMat[2]) * invPct;
    const float devUpPct    = (dv[0] * projMat[4] + dv[1] * projMat[5] + dv[2] * projMat[6]) * invPct;

    // Pure deviation offset on the target plane (cm at g_targetDistM meters; 1% = 0.01*D m = D cm)
    const float devOnlyRightCm = devRightPct * g_targetDistM;
    const float devOnlyUpCm    = devUpPct * g_targetDistM;

    // Normalize post-deviation launch vector and intersect with 40m plane perpendicular to refFwd
    const float postLen = std::sqrt(postVel[0] * postVel[0] + postVel[1] * postVel[1] + postVel[2] * postVel[2]);
    float dir[3] = {postVel[0] / postLen, postVel[1] / postLen, postVel[2] / postLen};
    float totalRightCm = devOnlyRightCm;
    float totalUpCm = devOnlyUpCm;
    float hitWorld[3] = {
        projMat[12] + dir[0] * g_targetDistM,
        projMat[13] + dir[1] * g_targetDistM,
        projMat[14] + dir[2] * g_targetDistM,
    };

    if (g_refAimValid) {
        const float denom = dir[0] * g_refFwd[0] + dir[1] * g_refFwd[1] + dir[2] * g_refFwd[2];
        if (denom > 0.2f) {
            const float ox = g_refOrigin[0] - projMat[12];
            const float oy = g_refOrigin[1] - projMat[13];
            const float oz = g_refOrigin[2] - projMat[14];
            const float planeD = g_targetDistM + (ox * g_refFwd[0] + oy * g_refFwd[1] + oz * g_refFwd[2]);
            const float t = planeD / denom;
            if (t > 1.0f && t < 500.0f) {
                hitWorld[0] = projMat[12] + dir[0] * t;
                hitWorld[1] = projMat[13] + dir[1] * t;
                hitWorld[2] = projMat[14] + dir[2] * t;
                const float rx = hitWorld[0] - (g_refOrigin[0] + g_refFwd[0] * g_targetDistM);
                const float ry = hitWorld[1] - (g_refOrigin[1] + g_refFwd[1] * g_targetDistM);
                const float rz = hitWorld[2] - (g_refOrigin[2] + g_refFwd[2] * g_targetDistM);
                totalRightCm = (rx * g_refRight[0] + ry * g_refRight[1] + rz * g_refRight[2]) * 100.0f;
                totalUpCm    = (rx * g_refUp[0]    + ry * g_refUp[1]    + rz * g_refUp[2])    * 100.0f;
            }
        }
    }

    if (g_pipCsInit) {
        EnterCriticalSection(&g_pipCs);
        g_pips.push_back(BulletPip{
            {hitWorld[0], hitWorld[1], hitWorld[2]},
            preDev.deviation,
            preDev.fireDev,
            preDev.miscDev,
            dummyProj,
            g_currentPhaseId,
            g_videoFramesWritten,
        });
        if (g_pips.size() > 256) {
            g_pips.erase(g_pips.begin(), g_pips.begin() + 64);
        }
        LeaveCriticalSection(&g_pipCs);
    }

    const uint32_t seq = g_shotSeq.fetch_add(1, std::memory_order_relaxed) + 1;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double tMs = static_cast<double>(now.QuadPart - g_qpcStart) * 1000.0 / static_cast<double>(g_qpcFreq);
    const uint32_t simTick = g_exeBase
        ? *reinterpret_cast<const uint32_t*>(g_exeBase + proffsets::exe::kGlobal_WorldPrefTickCount)
        : 0u;
    const int32_t relTick = g_activeTickBaseSet ? static_cast<int32_t>(simTick - g_activeStartTick) : 0;

    if (g_shotsCsv) {
        std::fprintf(g_shotsCsv,
            "%u,%d,%.3f,%u,%d,%d,%d,%u,%.5f,%.5f,%.5f,%.5f,%.5f,%.4f,%.4f,%d,%d,%.2f,%.5f,%.5f,%.3f,%.3f,%.3f,%.3f\n",
            seq, g_videoFramesWritten, tMs, simTick, relTick, g_currentPhaseId,
            projIdx, static_cast<unsigned>(dummyProj),
            preDev.deviation, preDev.fireDev, preDev.speedDev, preDev.turnDev, preDev.miscDev,
            preDev.poseMod, preDev.zoomMod, preDev.pose, preDev.zoomed,
            vLen, devRightPct, devUpPct,
            totalRightCm, totalUpCm, devOnlyRightCm, devOnlyUpCm);
        std::fflush(g_shotsCsv);
    }
}

void setInputBit(float* inputs, uint64_t* mapFlags, int bit, float val) {
    if (bit < 0 || bit >= 64) return;
    inputs[bit] = val;
    *mapFlags |= (1ULL << bit);
}

// Detour on PlayerAction::set (0x005BC890) for 100% deterministic 30 Hz choreography
void __fastcall hookDevShowcasePlayerActionSet(void* actionThis, void* /*edx*/, void* playerInput) {
    if (playerInput && g_stage >= Stage::AlignWaitPos && g_stage <= Stage::Active) {
        auto* inputs = static_cast<float*>(playerInput);
        auto* mapFlags = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(playerInput) + 0x100);

        // Zero host mouse/combat inputs so accidental host input never perturbs choreography
        setInputBit(inputs, mapFlags, 0, 0.0f);  // PIYaw (strafe)
        setInputBit(inputs, mapFlags, 3, 0.0f);  // PIThrottle (fwd/back)
        setInputBit(inputs, mapFlags, 4, 0.0f);  // PIMouseLookX
        setInputBit(inputs, mapFlags, 5, 0.0f);  // PIMouseLookY
        setInputBit(inputs, mapFlags, 8, 0.0f);  // PIFire
        setInputBit(inputs, mapFlags, 9, 0.0f);  // PIAction (jump)
        setInputBit(inputs, mapFlags, 31, 0.0f); // PIAltFire (ADS)
        setInputBit(inputs, mapFlags, 37, 0.0f); // PILie (prone)
        setInputBit(inputs, mapFlags, 38, 0.0f); // PICrouch
        setInputBit(inputs, mapFlags, 46, 0.0f); // PIToggleFireRate

        void* sol = getLocalOnFootSoldier();

        auto computeLiveTargetAngles = [&](float& outYaw, float& outPitch) {
            if (g_use3dTargetAim && g_cam.valid) {
                const float dx = g_targetPos[0] - g_cam.pos[0];
                const float dy = g_targetPos[1] - g_cam.pos[1];
                const float dz = g_targetPos[2] - g_cam.pos[2];
                const float horiz = std::sqrt(dx * dx + dz * dz);
                if (horiz > 2.0f) {
                    constexpr float kRadToDeg = 57.29577951308232f;
                    outYaw = std::atan2(dx, dz) * kRadToDeg;
                    outPitch = -std::atan2(dy, horiz) * kRadToDeg;
                    return;
                }
            }
            outYaw = g_targetYaw;
            outPitch = g_targetPitch;
        };

        auto driveAimTo = [&](float wantYaw, float wantPitch, float gain, float clampVal) {
            float curP = 0.0f, curY = 0.0f;
            if (readSimAngles(sol, curP, curY)) {
                const float errY = wrap180(wantYaw - curY);
                const float errP = wantPitch - curP;
                if (std::fabs(errY) > 0.02f) {
                    setInputBit(inputs, mapFlags, 4, std::clamp(errY * gain, -clampVal, clampVal));
                }
                if (std::fabs(errP) > 0.02f) {
                    setInputBit(inputs, mapFlags, 5, std::clamp(errP * gain, -clampVal, clampVal));
                }
            }
        };

        if (g_stage == Stage::WeaponPrep) {
            if (g_weaponPrepSlotTicks > 0 && g_initWeaponSlot >= 1 && g_initWeaponSlot <= 9) {
                setInputBit(inputs, mapFlags, 13 + g_initWeaponSlot, 1.0f); // PIWeaponSelect1..9 = 14..22
                --g_weaponPrepSlotTicks;
            }
        } else if (g_stage == Stage::AlignAim) {
            float wy = g_targetYaw, wp = g_targetPitch;
            computeLiveTargetAngles(wy, wp);
            driveAimTo(wy, wp, 0.055f, 0.75f);
        } else if (g_stage == Stage::Active) {
            const uint32_t simTick = g_exeBase
                ? *reinterpret_cast<const uint32_t*>(g_exeBase + proffsets::exe::kGlobal_WorldPrefTickCount)
                : 0u;
            if (!g_activeTickBaseSet) {
                g_activeStartTick = simTick;
                g_activeTickBaseSet = true;
            }
            const int32_t relTick = static_cast<int32_t>(simTick - g_activeStartTick);
            const bool isNewTick = (relTick != g_lastRelTick);
            g_lastRelTick = relTick;

            for (const auto& cmd : g_script) {
                if (relTick < cmd.startTick || relTick > cmd.endTick) continue;
                if (cmd.phaseId > 0) {
                    g_currentPhaseId = cmd.phaseId;
                }
                if (cmd.action == "phase") {
                    g_currentPhaseId = static_cast<int>(cmd.arg1);
                } else if (cmd.action == "clear_dots") {
                    if (isNewTick && relTick == cmd.startTick && g_pipCsInit) {
                        EnterCriticalSection(&g_pipCs);
                        g_pips.clear();
                        LeaveCriticalSection(&g_pipCs);
                    }
                } else if (cmd.action == "fire") {
                    setInputBit(inputs, mapFlags, 8, 1.0f);
                } else if (cmd.action == "tap") {
                    const int period = std::max(2, static_cast<int>(cmd.arg1));
                    const int onTicks = std::max(1, static_cast<int>(cmd.arg2));
                    const int r = (relTick - cmd.startTick) % period;
                    if (r < onTicks) {
                        setInputBit(inputs, mapFlags, 8, 1.0f);
                    }
                } else if (cmd.action == "ads_toggle") {
                    if (isNewTick && relTick == cmd.startTick) {
                        setInputBit(inputs, mapFlags, 31, 1.0f);
                    }
                } else if (cmd.action == "ads_on") {
                    if (isNewTick && g_dev.zoomed == 0 && ((relTick - cmd.startTick) % 6 == 0)) {
                        setInputBit(inputs, mapFlags, 31, 1.0f);
                    }
                } else if (cmd.action == "ads_off") {
                    if (isNewTick && g_dev.zoomed != 0 && ((relTick - cmd.startTick) % 6 == 0)) {
                        setInputBit(inputs, mapFlags, 31, 1.0f);
                    }
                } else if (cmd.action == "firemode_toggle") {
                    if (isNewTick && relTick == cmd.startTick) {
                        setInputBit(inputs, mapFlags, 46, 1.0f);
                    }
                } else if (cmd.action == "crouch_toggle") {
                    if (isNewTick && relTick == cmd.startTick) {
                        setInputBit(inputs, mapFlags, 38, 1.0f);
                    }
                } else if (cmd.action == "crouch_hold") {
                    setInputBit(inputs, mapFlags, 38, 1.0f);
                } else if (cmd.action == "prone_toggle") {
                    if (isNewTick && relTick == cmd.startTick) {
                        setInputBit(inputs, mapFlags, 37, 1.0f);
                    }
                } else if (cmd.action == "jump") {
                    if (isNewTick && relTick == cmd.startTick) {
                        setInputBit(inputs, mapFlags, 9, 1.0f);
                    }
                } else if (cmd.action == "strafe") {
                    setInputBit(inputs, mapFlags, 0, cmd.arg1);
                } else if (cmd.action == "forward") {
                    setInputBit(inputs, mapFlags, 3, cmd.arg1);
                } else if (cmd.action == "turn_rate") {
                    setInputBit(inputs, mapFlags, 4, cmd.arg1);
                    setInputBit(inputs, mapFlags, 5, cmd.arg2);
                } else if (cmd.action == "weapon") {
                    if (isNewTick && relTick == cmd.startTick) {
                        const int slot = std::clamp(static_cast<int>(cmd.arg1), 1, 9);
                        setInputBit(inputs, mapFlags, 13 + slot, 1.0f);
                    }
                } else if (cmd.action == "recenter") {
                    float wy = g_targetYaw, wp = g_targetPitch;
                    computeLiveTargetAngles(wy, wp);
                    // Scale gain slightly higher when mouseSpeedMod < 1 (e.g. deployed bipod 0.2x)
                    // while staying gentle enough that turnDev settles immediately after recenter.
                    driveAimTo(wy, wp, 0.14f, 0.36f);
                } else if (cmd.action == "hold_aim") {
                    // Sub-threshold human recoil control targeting exact 3D silhouette chest
                    float wy = g_targetYaw, wp = g_targetPitch;
                    computeLiveTargetAngles(wy, wp);
                    driveAimTo(wy, wp, 0.05f, 0.20f);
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
    fnSelKit(gameLogic, lp, g_targetKit, g_targetUnlock);
    fnSelGroup(gameLogic, lp, grp);

    logLine("[dev_showcase] triggerAutoSpawn(try=%d): team=%d kit=%d unlock=%d group=%d",
            s_tryIdx, g_targetTeam, g_targetKit, g_targetUnlock, grp);
}

void openCsvs() {
    if (g_outDir.empty()) return;
    if (!g_traceCsv) {
        std::string p = g_outDir + "\\deviation_trace.csv";
        g_traceCsv = std::fopen(p.c_str(), "wb");
        if (g_traceCsv) {
            std::fprintf(g_traceCsv,
                "video_frame,time_ms,sim_tick,rel_tick,phase_id,"
                "deviation,min_dev,fire_dev,speed_dev,turn_dev,misc_dev,"
                "fire_dev_max,speed_dev_max,turn_dev_max,misc_dev_max,"
                "pose_mod,zoom_mod,zoomed,pose,firing,ammo_in_mag,shot_count,"
                "render_pitch,render_yaw,sim_pitch,sim_yaw,"
                "aim_sx,aim_sy,r1_px,r2_px,tgt_sx,tgt_sy\n");
        }
    }
    if (!g_shotsCsv) {
        std::string p = g_outDir + "\\deviation_shots.csv";
        g_shotsCsv = std::fopen(p.c_str(), "wb");
        if (g_shotsCsv) {
            std::fprintf(g_shotsCsv,
                "shot_seq,video_frame,time_ms,sim_tick,rel_tick,phase_id,proj_idx,dummy_proj,"
                "dev_at_shot,fire_dev_pre,speed_dev,turn_dev,misc_dev,pose_mod,zoom_mod,pose,zoomed,"
                "muzzle_vel,dev_right_pct,dev_up_pct,total_right_cm40,total_up_cm40,dev_only_right_cm40,dev_only_up_cm40\n");
        }
    }
    LARGE_INTEGER fq{}, now{};
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&now);
    g_qpcFreq = fq.QuadPart > 0 ? fq.QuadPart : 1;
    g_qpcStart = now.QuadPart;
}

} // namespace

bool deviationShowcaseEnabled() {
    ensureEnv();
    return g_enabled;
}

void initDeviationShowcaseAtDirect3DCreate9() {
    ensureEnv();
    if (!g_enabled || g_initDone) return;
    g_initDone = true;

    if (!g_pipCsInit) {
        InitializeCriticalSection(&g_pipCs);
        g_pipCsInit = true;
    }

    g_exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (!g_exeBase) return;

    // 1. BF2Engine::startGame (0x00404B1B): bypass Flash menuFlow branch
    static const uint8_t kExpected[6] = {0x80, 0x7D, 0x0C, 0x00, 0x74, 0x3B};
    static const uint8_t kPatched[6]  = {0x80, 0x7D, 0x0C, 0x00, 0xEB, 0x3B};
    void* site = reinterpret_cast<void*>(g_exeBase + 0x004B1B);
    const bool ok = patchBytes(site, kExpected, kPatched, sizeof(kExpected));
    logLine("[dev_showcase] direct_join patch at %p: %s", site, ok ? "APPLIED" : "FAILED");

    // 2. BuildNrUtil::getNetVersionNumber (0x004320B0): match retail PRBF2_w32ded.exe
    static const uint8_t kVerExpected[6] = {0xB8, 0x00, 0x51, 0x0C, 0x15, 0xC3};
    static const uint8_t kVerPatched[6]  = {0xB8, 0x01, 0x51, 0x0C, 0x15, 0xC3};
    void* verSite = reinterpret_cast<void*>(g_exeBase + 0x0320B0);
    const bool verOk = patchBytes(verSite, kVerExpected, kVerPatched, sizeof(kVerExpected));
    logLine("[dev_showcase] net_version patch at %p: %s", verSite, verOk ? "APPLIED" : "FAILED");

    // 3. Prologue detour on PlayerAction::set (0x005BC890) for tick-exact choreography
    static const uint8_t kPaExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00};
    void* paTarget = reinterpret_cast<void*>(g_exeBase + 0x1BC890);
    g_origPlayerActionSet = reinterpret_cast<FnPlayerActionSet>(
        installPrologueDetour(paTarget, reinterpret_cast<const void*>(&hookDevShowcasePlayerActionSet),
                              kPaExpected, sizeof(kPaExpected)));
    logLine("[dev_showcase] player_action_set detour at %p: %s",
            paTarget, g_origPlayerActionSet ? "APPLIED" : "FAILED");

    // 4. Prologue detour on DeviationComp::postFire (0x00623770) for exact bullet spread capture
    static const uint8_t kDevExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x98, 0x00, 0x00, 0x00};
    void* devTarget = reinterpret_cast<void*>(g_exeBase + proffsets::exe::kFn_DeviationComp_PostFire);
    g_origDeviationPostFire = reinterpret_cast<FnDeviationPostFire>(
        installPrologueDetour(devTarget, reinterpret_cast<const void*>(&hookDevShowcasePostFire),
                              kDevExpected, sizeof(kDevExpected)));
    logLine("[dev_showcase] deviation_postfire detour at %p: %s",
            devTarget, g_origDeviationPostFire ? "APPLIED" : "FAILED");
}

void deviationShowcaseTickFrame(void* realDev, int /*frameIdx*/) {
    if (!g_enabled || !g_exeBase || g_exitRequested) return;

    const DWORD now = GetTickCount();
    if (g_stageStartMs == 0) g_stageStartMs = now;

    if (realDev) {
        auto* dev = static_cast<IDirect3DDevice9*>(realDev);
        IDirect3DSurface9* bb = nullptr;
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
            D3DSURFACE_DESC desc{};
            if (SUCCEEDED(bb->GetDesc(&desc))) {
                g_cam.screenW = static_cast<float>(desc.Width);
                g_cam.screenH = static_cast<float>(desc.Height);
            }
            bb->Release();
        }
    }
    readCameraProj(g_cam);

    void* soldier = getLocalOnFootSoldier();
    if (soldier) {
        readLocalDevState(soldier, g_dev);
    } else {
        g_dev.valid = false;
    }

    switch (g_stage) {
        case Stage::WaitPlaying: {
            if (getGameStatus() == 1 && getLocalPlayer() != nullptr) {
                g_stage = Stage::AutoSpawn;
                g_stageStartMs = now;
                g_lastSpawnTryMs = 0;
                logLine("[dev_showcase] stage -> AutoSpawn");
            }
            break;
        }
        case Stage::AutoSpawn: {
            if (soldier) {
                g_stage = Stage::AlignWaitPos;
                g_stageStartMs = now;
                g_spawnedAtMs = now;
                logLine("[dev_showcase] stage -> AlignWaitPos (soldier=%p)", soldier);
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
            if (now - g_stageStartMs >= 600) {
                if (g_initWeaponSlot >= 1 && g_initWeaponSlot <= 9) {
                    g_weaponPrepSlotTicks = 2;
                    g_stage = Stage::WeaponPrep;
                    g_stageStartMs = now;
                    logLine("[dev_showcase] stage -> WeaponPrep (slot=%d)", g_initWeaponSlot);
                } else {
                    g_stage = Stage::AlignAim;
                    g_stageStartMs = now;
                    logLine("[dev_showcase] stage -> AlignAim");
                }
            }
            break;
        }
        case Stage::WeaponPrep: {
            if (!soldier) {
                g_stage = Stage::AutoSpawn;
                g_stageStartMs = now;
                g_lastSpawnTryMs = 0;
                break;
            }
            // Wait for weapon draw animation to complete (~2.2s)
            if (now - g_stageStartMs >= 2200) {
                g_stage = Stage::AlignAim;
                g_stageStartMs = now;
                logLine("[dev_showcase] stage -> AlignAim (post weapon switch)");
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
            float wantY = g_targetYaw, wantP = g_targetPitch;
            if (g_use3dTargetAim && g_cam.valid) {
                const float dx = g_targetPos[0] - g_cam.pos[0];
                const float dy = g_targetPos[1] - g_cam.pos[1];
                const float dz = g_targetPos[2] - g_cam.pos[2];
                const float horiz = std::sqrt(dx * dx + dz * dz);
                if (horiz > 2.0f) {
                    constexpr float kRadToDeg = 57.29577951308232f;
                    wantY = std::atan2(dx, dz) * kRadToDeg;
                    wantP = -std::atan2(dy, horiz) * kRadToDeg;
                }
            }
            const bool aligned = std::fabs(wrap180(wantY - sy)) < 0.08f &&
                                 std::fabs(wantP - sp) < 0.08f;
            const bool drawDone = (now - g_spawnedAtMs >= g_drawWaitMs);
            const bool settled = (!g_dev.valid) || (g_dev.turnDev < 0.005f && g_dev.speedDev < 0.005f && g_dev.miscDev < 0.005f);
            if ((aligned && drawDone && settled) || (now - g_stageStartMs >= g_drawWaitMs + 1500)) {
                if (g_cam.valid) {
                    std::memcpy(g_refOrigin, g_cam.pos, 12);
                    std::memcpy(g_refFwd, g_cam.fwd, 12);
                    std::memcpy(g_refRight, g_cam.right, 12);
                    std::memcpy(g_refUp, g_cam.up, 12);
                    g_refAimValid = true;
                }
                openCsvs();
                g_activeTickBaseSet = false;
                g_lastRelTick = -1;
                g_captureActive = true;
                g_stage = Stage::Active;
                g_stageStartMs = now;
                logLine("[dev_showcase] stage -> Active (pitch=%.3f yaw=%.3f dev=%.4f minDev=%.4f)",
                        sp, sy, g_dev.deviation, g_dev.minDev);
            }
            break;
        }
        case Stage::Active: {
            const uint32_t simTick = g_exeBase
                ? *reinterpret_cast<const uint32_t*>(g_exeBase + proffsets::exe::kGlobal_WorldPrefTickCount)
                : 0u;
            const int32_t relTick = g_activeTickBaseSet ? static_cast<int32_t>(simTick - g_activeStartTick) : 0;
            if (g_activeTickBaseSet && relTick >= g_totalTicks) {
                g_captureActive = false;
                g_stage = Stage::Done;
                g_exitRequested = true;
                logLine("[dev_showcase] stage -> Done (frames=%d shots=%u relTick=%d)",
                        g_videoFramesWritten, g_shotSeq.load(std::memory_order_relaxed), relTick);
                shutdownDeviationShowcase();
            }
            break;
        }
        case Stage::Done:
            break;
    }
}

bool deviationShowcaseWantsOverlay() {
    return g_enabled && g_drawOverlay && g_captureActive && g_cam.valid && g_dev.valid;
}

void deviationShowcaseDrawOverlay() {
    if (!deviationShowcaseWantsOverlay()) return;

    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    if (!dl) return;

    const float w = g_cam.screenW;
    const float h = g_cam.screenH;
    const float sc = std::max(1.0f, h / 720.0f); // 1.5x crisp stroke scaling at native 1080p

    // Color-code cone by live deviation heat:
    //   <= 0.01f: vivid emerald laser (hard engine zero-deviation cliff!)
    //   <= 0.22f: crisp PR cyan-blue (settled ADS)
    //   0.22..0.70: tactical amber (blooming / hipfire / moving)
    //   > 0.70: alert coral-red (blown out / full-auto / prone/jump penalty)
    const float d = std::max(0.0f, g_dev.deviation);
    ImU32 col1Sig = IM_COL32(60, 225, 255, 245);
    ImU32 col2Sig = IM_COL32(85, 210, 255, 200);
    ImU32 fill2Sig = IM_COL32(60, 215, 255, 26);
    if (d <= 0.01f && d > 0.0f) {
        col1Sig = IM_COL32(65, 255, 145, 255);
        col2Sig = IM_COL32(65, 255, 145, 220);
        fill2Sig = IM_COL32(65, 255, 145, 36);
    } else if (d > 0.70f) {
        col1Sig = IM_COL32(255, 88, 82, 248);
        col2Sig = IM_COL32(255, 110, 92, 210);
        fill2Sig = IM_COL32(255, 88, 82, 30);
    } else if (d > 0.22f) {
        col1Sig = IM_COL32(255, 202, 68, 245);
        col2Sig = IM_COL32(255, 185, 62, 205);
        fill2Sig = IM_COL32(255, 196, 68, 28);
    }
    const ImU32 colShadow = IM_COL32(6, 10, 16, 215);

    const float aimCenter[3] = {
        g_cam.pos[0] + g_cam.fwd[0] * g_targetDistM,
        g_cam.pos[1] + g_cam.fwd[1] * g_targetDistM,
        g_cam.pos[2] + g_cam.fwd[2] * g_targetDistM,
    };
    ImVec2 cPt{};
    const bool hasCenter = projectWorldToScreen(g_cam.vp, w, h, aimCenter, cPt);

    // Project concentric 1-sigma and 2-sigma rings around exact camera forward ray at 40m
    auto drawProjectedCone = [&](float sigmaMult, ImU32 strokeCol, ImU32 fillCol, float thickness, bool dashed) {
        const float rWorld = g_targetDistM * 0.01f * d * sigmaMult;
        if (rWorld < 0.001f) return;
        constexpr int kSegs = 72;
        constexpr float kTwoPi = 6.28318530718f;
        ImVec2 pts[kSegs];
        int validCount = 0;
        for (int i = 0; i < kSegs; ++i) {
            const float a = (kTwoPi * i) / static_cast<float>(kSegs);
            const float ca = std::cos(a) * rWorld;
            const float sa = std::sin(a) * rWorld;
            const float wp[3] = {
                aimCenter[0] + g_cam.right[0] * ca + g_cam.up[0] * sa,
                aimCenter[1] + g_cam.right[1] * ca + g_cam.up[1] * sa,
                aimCenter[2] + g_cam.right[2] * ca + g_cam.up[2] * sa,
            };
            if (projectWorldToScreen(g_cam.vp, w, h, wp, pts[i])) {
                ++validCount;
            } else {
                pts[i] = ImVec2(-9999.0f, -9999.0f);
            }
        }
        if (validCount == kSegs && (fillCol >> 24) > 0) {
            dl->AddConvexPolyFilled(pts, kSegs, fillCol);
        }
        // Pass 1: crisp dark shadow outline so rings pop over bright sky/sand/paper OR dark scope interior
        const float shadowW = thickness + 2.0f * sc;
        for (int i = 0; i < kSegs; ++i) {
            if (dashed && (i & 1)) continue;
            const int j = (i + 1) % kSegs;
            if (pts[i].x > -5000.0f && pts[j].x > -5000.0f) {
                dl->AddLine(pts[i], pts[j], colShadow, shadowW);
            }
        }
        // Pass 2: vivid anti-aliased foreground ring
        for (int i = 0; i < kSegs; ++i) {
            if (dashed && (i & 1)) continue;
            const int j = (i + 1) % kSegs;
            if (pts[i].x > -5000.0f && pts[j].x > -5000.0f) {
                dl->AddLine(pts[i], pts[j], strokeCol, thickness);
            }
        }
    };

    if (d <= 0.01f && d > 0.0f && hasCenter) {
        // Special emerald diamond indicator for the <= 0.01f hard zero-deviation laser cliff!
        const float dr = 8.0f * sc;
        ImVec2 dia[4] = {
            ImVec2(cPt.x, cPt.y - dr), ImVec2(cPt.x + dr, cPt.y),
            ImVec2(cPt.x, cPt.y + dr), ImVec2(cPt.x - dr, cPt.y),
        };
        dl->AddPolyline(dia, 4, colShadow, 4.2f * sc, ImDrawFlags_Closed);
        dl->AddPolyline(dia, 4, col1Sig, 2.2f * sc, ImDrawFlags_Closed);
    } else {
        // Outer 2-sigma envelope (86.5% 2D), then inner 1-sigma core (39.3% 2D)
        drawProjectedCone(2.0f, col2Sig, fill2Sig, 1.8f * sc, true);
        drawProjectedCone(1.0f, col1Sig, 0, 2.2f * sc, false);
    }

    // Subtle dark-backed aim center crosshair ticks
    if (hasCenter) {
        const ImU32 cCol = IM_COL32(255, 255, 255, 215);
        const float t0 = 3.0f * sc, t1 = 7.5f * sc;
        dl->AddLine(ImVec2(cPt.x - t1, cPt.y), ImVec2(cPt.x - t0, cPt.y), colShadow, 3.0f * sc);
        dl->AddLine(ImVec2(cPt.x + t0, cPt.y), ImVec2(cPt.x + t1, cPt.y), colShadow, 3.0f * sc);
        dl->AddLine(ImVec2(cPt.x, cPt.y - t1), ImVec2(cPt.x, cPt.y - t0), colShadow, 3.0f * sc);
        dl->AddLine(ImVec2(cPt.x, cPt.y + t0), ImVec2(cPt.x, cPt.y + t1), colShadow, 3.0f * sc);
        dl->AddLine(ImVec2(cPt.x - t1, cPt.y), ImVec2(cPt.x - t0, cPt.y), cCol, 1.4f * sc);
        dl->AddLine(ImVec2(cPt.x + t0, cPt.y), ImVec2(cPt.x + t1, cPt.y), cCol, 1.4f * sc);
        dl->AddLine(ImVec2(cPt.x, cPt.y - t1), ImVec2(cPt.x, cPt.y - t0), cCol, 1.4f * sc);
        dl->AddLine(ImVec2(cPt.x, cPt.y + t0), ImVec2(cPt.x, cPt.y + t1), cCol, 1.4f * sc);
    }

    // 3D bullet impact pips pinned on the 40m target plane
    if (g_pipCsInit) {
        EnterCriticalSection(&g_pipCs);
        for (const auto& pip : g_pips) {
            const int age = g_videoFramesWritten - pip.frameBorn;
            if (age < 0 || age > 420) continue; // ~7s @ 60fps
            ImVec2 sp;
            if (!projectWorldToScreen(g_cam.vp, w, h, pip.worldPos, sp)) continue;
            if (sp.x < -12.0f || sp.x > w + 12.0f || sp.y < -12.0f || sp.y > h + 12.0f) continue;
            const float fade = std::clamp(1.0f - static_cast<float>(age) / 420.0f, 0.30f, 1.0f);
            const uint8_t aFill = static_cast<uint8_t>(fade * 245.0f);
            const uint8_t aRim  = static_cast<uint8_t>(fade * 255.0f);
            const float rad = ((age < 10) ? 4.8f : 3.4f) * sc;
            dl->AddCircleFilled(sp, rad + 1.3f * sc, IM_COL32(6, 10, 16, aRim), 14);
            ImU32 fill;
            if (pip.dummyProj != 0) {
                // Shotgun sub-pellets (1..8, immune to m_deviation!): bright cyan
                fill = (age < 10) ? IM_COL32(180, 255, 255, aFill) : IM_COL32(55, 225, 255, aFill);
            } else if (pip.fireDevPre < 0.02f && pip.miscDevPre < 0.05f && pip.devAtShot <= 0.25f) {
                // Settled 1st-bullet shot: bright emerald-green
                fill = (age < 10) ? IM_COL32(215, 255, 180, aFill) : IM_COL32(72, 248, 145, aFill);
            } else if (pip.miscDevPre > 0.5f) {
                // Prone/jump miscDev outlier (or shotgun Pellet 0 under jump!): vivid magenta-red
                fill = (age < 10) ? IM_COL32(255, 170, 220, aFill) : IM_COL32(255, 72, 130, aFill);
            } else {
                // Bloomed follow-up shot: tactical gold/orange
                fill = (age < 10) ? IM_COL32(255, 245, 135, aFill) : IM_COL32(255, 142, 52, aFill);
            }
            dl->AddCircleFilled(sp, rad, fill, 14);
        }
        LeaveCriticalSection(&g_pipCs);
    }
}

bool deviationShowcaseShouldCaptureFrame() {
    return g_enabled && g_captureActive;
}

void deviationShowcaseOnVideoFrameWritten() {
    if (!g_enabled || !g_captureActive) return;

    const int fIdx = g_videoFramesWritten++;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double tMs = static_cast<double>(now.QuadPart - g_qpcStart) * 1000.0 / static_cast<double>(g_qpcFreq);
    const uint32_t simTick = g_exeBase
        ? *reinterpret_cast<const uint32_t*>(g_exeBase + proffsets::exe::kGlobal_WorldPrefTickCount)
        : 0u;
    const int32_t relTick = g_activeTickBaseSet ? static_cast<int32_t>(simTick - g_activeStartTick) : 0;

    float simP = 0.0f, simY = 0.0f;
    readSimAngles(getLocalOnFootSoldier(), simP, simY);
    float renP = simP, renY = simY;
    readRenderedCameraAngles(renP, renY);

    // Project exact screen coordinates of aimpoint, 1-sigma/2-sigma cone radii, and 40.2m target chest
    float aimSx = g_cam.screenW * 0.5f, aimSy = g_cam.screenH * 0.5f;
    float r1Px = 0.0f, r2Px = 0.0f;
    float tgtSx = aimSx, tgtSy = aimSy;
    if (g_cam.valid) {
        const float ac[3] = {
            g_cam.pos[0] + g_cam.fwd[0] * g_targetDistM,
            g_cam.pos[1] + g_cam.fwd[1] * g_targetDistM,
            g_cam.pos[2] + g_cam.fwd[2] * g_targetDistM,
        };
        ImVec2 cPt{}, p1{}, p2{}, tPt{};
        if (projectWorldToScreen(g_cam.vp, g_cam.screenW, g_cam.screenH, ac, cPt)) {
            aimSx = cPt.x;
            aimSy = cPt.y;
            const float r1W = g_targetDistM * 0.01f * std::max(0.0f, g_dev.deviation);
            const float r2W = r1W * 2.0f;
            const float wp1[3] = {ac[0] + g_cam.right[0] * r1W, ac[1] + g_cam.right[1] * r1W, ac[2] + g_cam.right[2] * r1W};
            const float wp2[3] = {ac[0] + g_cam.right[0] * r2W, ac[1] + g_cam.right[1] * r2W, ac[2] + g_cam.right[2] * r2W};
            if (projectWorldToScreen(g_cam.vp, g_cam.screenW, g_cam.screenH, wp1, p1)) {
                r1Px = std::hypot(p1.x - cPt.x, p1.y - cPt.y);
            }
            if (projectWorldToScreen(g_cam.vp, g_cam.screenW, g_cam.screenH, wp2, p2)) {
                r2Px = std::hypot(p2.x - cPt.x, p2.y - cPt.y);
            }
        }
        if (projectWorldToScreen(g_cam.vp, g_cam.screenW, g_cam.screenH, g_targetPos, tPt)) {
            tgtSx = tPt.x;
            tgtSy = tPt.y;
        }
    }

    if (g_traceCsv) {
        std::fprintf(g_traceCsv,
            "%d,%.3f,%u,%d,%d,"
            "%.5f,%.5f,%.5f,%.5f,%.5f,%.5f,"
            "%.5f,%.5f,%.5f,%.5f,"
            "%.4f,%.4f,%d,%d,%d,%d,%u,"
            "%.5f,%.5f,%.5f,%.5f,"
            "%.2f,%.2f,%.2f,%.2f,%.2f,%.2f\n",
            fIdx, tMs, simTick, relTick, g_currentPhaseId,
            g_dev.deviation, g_dev.minDev, g_dev.fireDev, g_dev.speedDev, g_dev.turnDev, g_dev.miscDev,
            g_dev.fireDevMax, g_dev.speedDevMax, g_dev.turnDevMax, g_dev.miscDevMax,
            g_dev.poseMod, g_dev.zoomMod, g_dev.zoomed, g_dev.pose, g_dev.firing, g_dev.ammoInMag,
            g_shotSeq.load(std::memory_order_relaxed),
            renP, renY, simP, simY,
            aimSx, aimSy, r1Px, r2Px, tgtSx, tgtSy);
    }
}

bool deviationShowcaseWantsExit() {
    return g_enabled && g_exitRequested;
}

void shutdownDeviationShowcase() {
    if (g_traceCsv) {
        std::fflush(g_traceCsv);
        std::fclose(g_traceCsv);
        g_traceCsv = nullptr;
    }
    if (g_shotsCsv) {
        std::fflush(g_shotsCsv);
        std::fclose(g_shotsCsv);
        g_shotsCsv = nullptr;
    }
}

} // namespace prbench
