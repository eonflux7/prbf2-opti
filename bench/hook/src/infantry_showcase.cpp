#include "infantry_showcase.h"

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
#include <string>

#include "hitbox_shm.h"
#include "imgui.h"
#include "pr_offsets.h"

namespace prbench {

namespace {

bool g_enabled = false;
bool g_checkedEnv = false;
bool g_initDone = false;
bool g_isActor = false;

uintptr_t g_exeBase = 0;
uintptr_t g_rendBase = 0;
std::string g_outDir;
std::string g_scenario = "field_sprint";
std::string g_targetName = "PRActor";
std::string g_label = "stock";

int g_team = 2;
int g_kit = 2;
int g_spawnGroup = 1;
float g_targetYaw = 0.0f;
float g_targetPitch = 0.0f;
bool g_useAds = true;
bool g_showLiveServer = true;
bool g_drawOverlay = true;
bool g_serverOnly = false;
bool g_colorByMat = false;
bool g_showEnemyCam = false;
bool g_hideHudBox = false;
int g_recordFrames = 720; // 6.0s @ 120fps

enum class Stage : int {
    WaitPlaying = 0,
    AutoSpawn = 1,
    AlignWaitPos = 2,
    AlignAim = 3,
    AdsToggle = 4,
    WaitGo = 5,
    Active = 6,
    Done = 7,
};

Stage g_stage = Stage::WaitPlaying;
DWORD g_stageStartMs = 0;
DWORD g_lastSpawnTryMs = 0;
DWORD g_spawnedAtMs = 0;
bool g_readyFlagWritten = false;
bool g_captureActive = false;
bool g_exitRequested = false;

int g_adsTicksLeft = 0;
int g_crouchPulseTicks = 0;
int g_crouchCooldownTicks = 0;
bool g_actorTickBaseSet = false;
uint32_t g_actorStartTick = 0;
int g_videoFramesWritten = 0;

// Shared memory with PRBF2_w32ded.exe + DeterministicUdpProxy
HANDLE g_shmFile = INVALID_HANDLE_VALUE;
HANDLE g_shmMap = nullptr;
const ServerHitboxShm* g_shm = nullptr;

// Per-frame telemetry & cached render-overlay state
std::FILE* g_csvFp = nullptr;
int64_t g_qpcFreq = 1;
int64_t g_qpcStart = 0;

struct FrameOverlayState {
    bool valid = false;
    float viewProj[16] = {};
    float camPos[3] = {};
    float camFwd[3] = {};
    float camRight[3] = {};
    float screenW = 1280.0f;
    float screenH = 720.0f;

    HitboxPoseSnapshot clientSnap{};
    HitboxPoseSnapshot srvShotSnap{};
    HitboxPoseSnapshot srvLiveSnap{};

    // Net / timing telemetry
    uint32_t clientTick = 0;
    uint32_t cliInterpMs = 0;
    uint32_t cliExtrapMs = 0;
    uint32_t srvTick = 0;
    uint32_t srvPingMs = 0;
    uint32_t srvInterpMs = 0;
    float srvLatencyMs = 0.0f;
    float srvEffRewindMs = 0.0f;
    float proxyRttMs = 0.0f;
    float proxyC2sMs = 0.0f;
    float proxyS2cMs = 0.0f;
    float proxyJitterMs = 0.0f;
    uint32_t proxyDrops = 0;

    int32_t predState = -1;       // 0=snap, 1=extrap, 2=interp
    float predMinusNewestMs = 0.0f;
    float ringSpanMs = 0.0f;

    // Quantitative accuracy metrics (Client vs Server Shot-Now Rewind)
    float errRootCm = 0.0f;
    float errHeadCm = 0.0f;
    float errLateralCm = 0.0f;    // signed horizontal error along camera right axis
    float errDepthCm = 0.0f;
    float errLiveRootCm = 0.0f;
    float targetDistM = 0.0f;
    float targetSpeedMs = 0.0f;
    int clientRayHit = 0;
    int serverRayHit = 0;
};

FrameOverlayState g_ov{};

// Running summary stats for HUD
double g_sumHeadCm = 0.0;
double g_sumRootCm = 0.0;
double g_sumAbsLatCm = 0.0;
float g_maxHeadCm = 0.0f;
uint32_t g_statSamples = 0;
uint32_t g_extrapSamples = 0;
uint32_t g_snapSamples = 0;
uint32_t g_clientHits = 0;
uint32_t g_bothHits = 0;
uint32_t g_falseHits = 0;

using FnPlayerActionSet = void(__thiscall*)(void* actionThis, void* playerInput);
FnPlayerActionSet g_origPlayerActionSet = nullptr;

void logLine(const char* fmt, ...) {
    if (g_outDir.empty()) return;
    std::string p = g_outDir + (g_isActor ? "\\actor_showcase.log" : "\\infantry_showcase.log");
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

std::string readVc71String(const void* strObj) {
    if (!strObj || !isReadable(strObj, 28)) return {};
    const auto* b = static_cast<const uint8_t*>(strObj);
    const uint32_t len = *reinterpret_cast<const uint32_t*>(b + 0x14);
    const uint32_t cap = *reinterpret_cast<const uint32_t*>(b + 0x18);
    if (len == 0 || len > 128) return {};
    const char* chars = (cap >= 16u)
        ? *reinterpret_cast<const char* const*>(b + 0x04)
        : reinterpret_cast<const char*>(b + 0x04);
    if (!chars || !isReadable(chars, len)) return {};
    return std::string(chars, len);
}

void ensureEnv() {
    if (g_checkedEnv) return;
    g_checkedEnv = true;
    const char* v = std::getenv("PRBENCH_INFANTRY_SHOWCASE");
    g_enabled = (v && v[0] == '1');
    if (!g_enabled) return;

    if (const char* r = std::getenv("PRBENCH_INFANTRY_ROLE"); r && std::strcmp(r, "actor") == 0) {
        g_isActor = true;
    }
    if (const char* s = std::getenv("PRBENCH_OUT_DIR"); s && s[0]) g_outDir = s;
    else g_outDir = "prbench_out";
    if (const char* s = std::getenv("PRBENCH_INF_SCENARIO"); s && s[0]) g_scenario = s;
    if (const char* s = std::getenv("PRBENCH_ACTOR_NAME"); s && s[0]) g_targetName = s;
    if (const char* s = std::getenv("PRBENCH_LABEL"); s && s[0]) g_label = s;
    if (const char* s = std::getenv("PRBENCH_INF_TEAM")) g_team = std::atoi(s);
    if (const char* s = std::getenv("PRBENCH_INF_KIT")) g_kit = std::atoi(s);
    if (const char* s = std::getenv("PRBENCH_INF_SPAWN_GROUP")) g_spawnGroup = std::atoi(s);
    if (const char* s = std::getenv("PRBENCH_INF_YAW")) g_targetYaw = static_cast<float>(std::atof(s));
    if (const char* s = std::getenv("PRBENCH_INF_PITCH")) g_targetPitch = static_cast<float>(std::atof(s));
    if (const char* s = std::getenv("PRBENCH_INF_ADS")) g_useAds = (std::atoi(s) != 0);
    if (const char* s = std::getenv("PRBENCH_INF_SHOW_LIVE")) g_showLiveServer = (std::atoi(s) != 0);
    if (const char* s = std::getenv("PRBENCH_INF_DRAW_OVERLAY")) g_drawOverlay = (std::atoi(s) != 0);
    if (const char* s = std::getenv("PRBENCH_INF_SERVER_ONLY")) g_serverOnly = (std::atoi(s) != 0);
    if (const char* s = std::getenv("PRBENCH_INF_COLOR_BY_MAT")) g_colorByMat = (std::atoi(s) != 0);
    if (const char* s = std::getenv("PRBENCH_INF_SHOW_ENEMY_CAM")) g_showEnemyCam = (std::atoi(s) != 0);
    if (const char* s = std::getenv("PRBENCH_INF_HIDE_HUD_BOX")) g_hideHudBox = (std::atoi(s) != 0);
    if (const char* s = std::getenv("PRBENCH_INF_FRAMES")) g_recordFrames = std::clamp(std::atoi(s), 60, 3600);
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
    if (!gl) return 0;
    auto** vt = *reinterpret_cast<void***>(gl);
    using FnGetStatus = int32_t(__thiscall*)(void*);
    return reinterpret_cast<FnGetStatus>(vt[0x158 / 4])(gl);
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

void* findRemoteTargetSoldier(void** outPlayer = nullptr) {
    if (outPlayer) *outPlayer = nullptr;
    if (!g_exeBase) return nullptr;
    void* pm = *reinterpret_cast<void* const*>(g_exeBase + proffsets::exe::kGlobal_PlayerManager);
    if (!pm) return nullptr;
    void* local = getLocalPlayer();

    auto** pmVt = *reinterpret_cast<void***>(pm);
    using FnGetList = void*(__thiscall*)(void*);
    void* plist = reinterpret_cast<FnGetList>(pmVt[0x40 / 4])(pm);
    if (!plist || !isReadable(plist, 12)) return nullptr;
    const uint8_t* head = *reinterpret_cast<const uint8_t* const*>(static_cast<const uint8_t*>(plist) + 0x04);
    if (!head || !isReadable(head, 12)) return nullptr;

    void* fallback = nullptr;
    void* fallbackPlayer = nullptr;
    const uint8_t* node = *reinterpret_cast<const uint8_t* const*>(head);
    int guard = 0;
    while (node && node != head && guard < 128 && isReadable(node, 12)) {
        void* p = *reinterpret_cast<void* const*>(node + 0x08);
        if (p && p != local && isPlayerAlive(p)) {
            void* v = getPlayerVehicle(p);
            void* dv = getPlayerDefaultVehicle(p);
            if (v && v == dv && isReadable(v, 0x2A0)) {
                const auto* sb = static_cast<const uint8_t*>(v);
                if (*reinterpret_cast<void* const*>(sb + 0x28) == nullptr &&
                    *reinterpret_cast<void* const*>(sb + 0x254) == nullptr) {
                    auto** pvt = *reinterpret_cast<void***>(p);
                    using FnGetStr = const void*(__thiscall*)(void*);
                    const std::string nm = readVc71String(reinterpret_cast<FnGetStr>(pvt[0x20 / 4])(p));
                    if (nm.find(g_targetName) != std::string::npos) {
                        if (outPlayer) *outPlayer = p;
                        return v;
                    }
                    if (!fallback) {
                        fallback = v;
                        fallbackPlayer = p;
                    }
                }
            }
        }
        node = *reinterpret_cast<const uint8_t* const*>(node);
        ++guard;
    }
    if (outPlayer) *outPlayer = fallbackPlayer;
    return fallback;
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

bool fileExists(const std::string& p) {
    const DWORD attrs = GetFileAttributesA(p.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

void writeFlag(const char* name) {
    if (g_outDir.empty()) return;
    std::string p = g_outDir + "\\" + name;
    if (std::FILE* fp = std::fopen(p.c_str(), "wb")) {
        std::fprintf(fp, "ready\n");
        std::fclose(fp);
    }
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
    const int grp = (s_tryIdx == 0) ? g_spawnGroup : kCandidateGroups[s_tryIdx % 4];
    ++s_tryIdx;

    if (s_tryIdx == 1) {
        fnSelTeam(gameLogic, lp, g_team);
    }
    fnSelKit(gameLogic, lp, g_kit, 0);
    fnSelGroup(gameLogic, lp, grp);

    logLine("[infantry] triggerAutoSpawn(try=%d): role=%s team=%d kit=%d group=%d",
            s_tryIdx, g_isActor ? "actor" : "observer", g_team, g_kit, grp);
}

// Deterministic 30 Hz actor movement choreography keyed on relTick = (serverTick - startTick)
void driveActorMovement(uint32_t relTick, void* soldier, float* inputs, uint64_t* mapFlags) {
    // Keep actor facing aligned to scenario yaw (closed-loop P-controller)
    float curP = 0.0f, curY = 0.0f;
    if (readSimAngles(soldier, curP, curY)) {
        const float errY = wrap180(g_targetYaw - curY);
        const float errP = g_targetPitch - curP;
        if (std::fabs(errY) > 0.05f) {
            inputs[4] = std::clamp(errY * 0.055f, -0.75f, 0.75f);
        }
        if (std::fabs(errP) > 0.05f) {
            inputs[5] = std::clamp(errP * 0.055f, -0.75f, 0.75f);
        }
    }

    auto setThrottle = [&](float v) {
        inputs[3] = v;
        *mapFlags |= (1ULL << 3);
    };
    auto setStrafe = [&](float v) {
        inputs[0] = v;
        *mapFlags |= (1ULL << 0);
    };
    auto setSprint = [&](bool on) {
        inputs[13] = on ? 1.0f : 0.0f;
        *mapFlags |= (1ULL << 13);
    };
    auto wantPose = [&](int desiredPose) {
        if (!soldier) return;
        const int32_t curPose = *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(soldier) + 0x230);
        if (g_crouchCooldownTicks > 0) {
            --g_crouchCooldownTicks;
        }
        if (curPose != desiredPose && g_crouchPulseTicks <= 0 && g_crouchCooldownTicks <= 0) {
            if (desiredPose == 1 || curPose == 1) {
                g_crouchPulseTicks = 1;
                g_crouchCooldownTicks = 15; // wait ~0.5s for crouch anim to finish before re-checking
            }
        }
        if (g_crouchPulseTicks > 0) {
            inputs[38] = 1.0f; // PICrouch
            *mapFlags |= (1ULL << 38);
            --g_crouchPulseTicks;
        }
    };

    if (g_scenario == "closeup_strafe_ads") {
        // Enemy looks straight at observer while ADS and strafes left/right across center:
        //   0..1  : toggle ADS (PIAltFire)
        //   2..20 : strafe right (+1.0) to step off center
        //  21..58 : strafe left (-1.0) crossing center at steady full ADS strafe speed
        //  59..96 : strafe right (+1.0) crossing center in opposite direction
        wantPose(0);
        if (relTick == 0u || relTick == 1u) {
            inputs[31] = 1.0f;
            *mapFlags |= (1ULL << 31);
        } else if (relTick >= 2u && relTick < 21u) {
            setStrafe(1.0f);
        } else if (relTick >= 21u && relTick < 59u) {
            setStrafe(-1.0f);
        } else if (relTick >= 59u && relTick < 97u) {
            setStrafe(1.0f);
        }
    } else if (g_scenario.rfind("closeup", 0) == 0) {
        // Stationary full-height hitbox inspection:
        //   0..44  (1.5s): standing still (relaxed / hipfire stance)
        //  45..46        : toggle ADS (PIAltFire) so enemy raises weapon
        //  47+           : standing still while ADS
        wantPose(0);
        if (relTick == 45u || relTick == 46u) {
            inputs[31] = 1.0f;
            *mapFlags |= (1ULL << 31);
        }
    } else if (g_scenario == "corner_creep") {
        // Corner Creeper / Peeker scenario (~6.5s = 195 ticks):
        // Actor starts behind corner, facing observer (yaw=270 or configured); strafe right (+1)
        // steps OUT past the corner into observer's line of sight, strafe left (-1) steps BACK.
        //   0..14   (0.5s): stand still behind cover, crouch down
        //  15..44   (1.0s): slow crouch-creep OUT past corner (strafe +0.45)
        //  45..64   (0.67s): abrupt STOP right at exposed corner edge (tests stop-overshoot!)
        //  65..84   (0.67s): retreat back behind corner (strafe -0.85)
        //  85..99   (0.5s): stand up behind cover
        // 100..118  (0.6s): fast wide strafe-peek OUT (strafe +1.0)
        // 119..133  (0.5s): abrupt STOP exposed (tests fast-peek overshoot!)
        // 134..152  (0.63s): snap retreat behind cover (strafe -1.0)
        // 153..175  (0.77s): crouch peek out + hold
        if (relTick < 15u) {
            wantPose(1);
        } else if (relTick < 50u) {
            wantPose(1);
            setStrafe(0.85f);
        } else if (relTick < 68u) {
            wantPose(1);
        } else if (relTick < 94u) {
            wantPose(1);
            setStrafe(-1.0f);
        } else if (relTick < 108u) {
            wantPose(0);
        } else if (relTick < 128u) {
            wantPose(0);
            setStrafe(1.0f);
        } else if (relTick < 142u) {
            wantPose(0);
        } else if (relTick < 162u) {
            wantPose(0);
            setStrafe(-1.0f);
        } else if (relTick < 182u) {
            wantPose(1);
            setStrafe(0.9f);
        } else {
            wantPose(1);
        }
    } else {
        // Default: field_sprint (~6.5s = 195 ticks):
        // Actor faces perpendicular to observer's sightline and sprints across the field,
        // stops abruptly, reverses, zig-zags, and stops again.
        //   0..14   (0.5s): stationary reference (verifies 0-velocity alignment)
        //  15..79   (2.17s): full SPRINT forward across field (tests steady high-speed lead!)
        //  80..94   (0.5s): abrupt STOP in open field (tests extrapolation overshoot!)
        //  95..149  (1.83s): run/strafe BACK across field (reversing velocity!)
        // 150..169  (0.67s): crouch-strafe zigzag
        // 170..195  (0.87s): final sprint burst & stop
        if (relTick < 15u) {
            wantPose(0);
        } else if (relTick < 80u) {
            wantPose(0);
            setThrottle(1.0f);
            setSprint(true);
        } else if (relTick < 95u) {
            wantPose(0);
        } else if (relTick < 150u) {
            wantPose(0);
            setThrottle(-1.0f);
        } else if (relTick < 170u) {
            wantPose(1);
            setThrottle(1.0f);
            setStrafe(((relTick / 8u) & 1u) ? 1.0f : -1.0f);
        } else if (relTick < 190u) {
            wantPose(0);
            setThrottle(1.0f);
            setSprint(true);
        } else {
            wantPose(0);
        }
    }
}

void __fastcall hookInfantryPlayerActionSet(void* actionThis, void* /*edx*/, void* playerInput) {
    if (playerInput && g_stage >= Stage::AlignWaitPos && g_stage <= Stage::Active) {
        auto* inputs = static_cast<float*>(playerInput);
        auto* mapFlags = reinterpret_cast<uint64_t*>(static_cast<uint8_t*>(playerInput) + 0x100);

        // Lock primary axes cleanly so host mouse/keyboard never perturb determinism
        inputs[0] = 0.0f;  // PIYaw (strafe)
        inputs[3] = 0.0f;  // PIThrottle
        inputs[4] = 0.0f;  // PIMouseLookX
        inputs[5] = 0.0f;  // PIMouseLookY
        inputs[8] = 0.0f;  // PIFire
        inputs[13] = 0.0f; // PISprint
        inputs[31] = 0.0f; // PIAltFire
        inputs[38] = 0.0f; // PICrouch
        *mapFlags |= (1ULL << 0) | (1ULL << 3) | (1ULL << 4) | (1ULL << 5) |
                     (1ULL << 8) | (1ULL << 13) | (1ULL << 31) | (1ULL << 38);

        void* sol = getLocalOnFootSoldier();
        if (g_stage == Stage::AlignAim) {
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
        } else if (g_stage == Stage::AdsToggle && !g_isActor) {
            if (g_adsTicksLeft > 0) {
                inputs[31] = 1.0f;
                --g_adsTicksLeft;
            }
        } else if (g_stage == Stage::Active && g_isActor && sol) {
            const uint32_t curTick = *reinterpret_cast<const uint32_t*>(
                g_exeBase + proffsets::exe::kGlobal_WorldPrefTickCount);
            if (!g_actorTickBaseSet) {
                g_actorTickBaseSet = true;
                g_actorStartTick = curTick;
                logLine("[actor] movement started at tick=%u scenario=%s", curTick, g_scenario.c_str());
            }
            driveActorMovement(curTick - g_actorStartTick, sol, inputs, mapFlags);
        }
    }
    g_origPlayerActionSet(actionThis, playerInput);
}

bool readShmSnapshot(ServerHitboxShm& out) {
    if (!g_shm) return false;
    if (g_shm->magic != kHitboxShmMagic || g_shm->version != kHitboxShmVersion) return false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        const uint32_t s1 = g_shm->seq;
        if (s1 & 1u) {
            _mm_pause();
            continue;
        }
        MemoryBarrier();
        std::memcpy(&out, g_shm, sizeof(out));
        MemoryBarrier();
        const uint32_t s2 = g_shm->seq;
        if (s1 == s2) return true;
    }
    return false;
}

bool readActiveViewProjAndCam(float outVp[16], float outCamPos[3], float outCamFwd[3], float outCamRight[3]) {
    if (!g_rendBase) {
        g_rendBase = reinterpret_cast<uintptr_t>(GetModuleHandleA("RendDX9.dll"));
    }
    if (!g_rendBase) return false;

    void* renderer = *reinterpret_cast<void* const*>(g_rendBase + proffsets::renddx9::kGlobal_Renderer);
    if (!renderer || !isReadable(renderer, 4)) return false;
    auto** rvt = *reinterpret_cast<void***>(renderer);
    using FnGetView = void*(__thiscall*)(void*);
    void* view = reinterpret_cast<FnGetView>(rvt[0x50 / 4])(renderer);
    if (!view) return false;

    using FnGetMat = const float*(__thiscall*)(void*);
    auto fnGetVp = reinterpret_cast<FnGetMat>(g_rendBase + proffsets::renddx9::kFn_RenderView_GetViewProj);
    auto** vvt = *reinterpret_cast<void***>(view);
    const float* vp = fnGetVp(view);
    // IRenderView::getViewMatrixPtr (vslot +0x64) is camera-to-world: row0=right, row1=up, row2=fwd, row3=pos
    const float* camWorld = reinterpret_cast<FnGetMat>(vvt[0x64 / 4])(view);
    if (!vp || !camWorld) return false;

    std::memcpy(outVp, vp, 16 * sizeof(float));
    outCamRight[0] = camWorld[0];  outCamRight[1] = camWorld[1];  outCamRight[2] = camWorld[2];
    outCamFwd[0]   = camWorld[8];  outCamFwd[1]   = camWorld[9];  outCamFwd[2]   = camWorld[10];
    outCamPos[0]   = camWorld[12]; outCamPos[1]   = camWorld[13]; outCamPos[2]   = camWorld[14];
    return std::isfinite(outVp[0]) && std::isfinite(outCamPos[0]);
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

void drawCapsuleWireframe(ImDrawList* dl, const float vp[16], float w, float h,
                          const HitboxCapsule& cap, ImU32 color, float thickness) {
    // Build orthonormal basis around capsule axis
    float ax = cap.p1[0] - cap.p0[0];
    float ay = cap.p1[1] - cap.p0[1];
    float az = cap.p1[2] - cap.p0[2];
    const float len = std::sqrt(ax * ax + ay * ay + az * az);
    if (len > 1e-4f) {
        ax /= len; ay /= len; az /= len;
    } else {
        ax = 0.0f; ay = 1.0f; az = 0.0f;
    }
    // Helper up vector not parallel to axis
    float hx = (std::fabs(ay) < 0.9f) ? 0.0f : 1.0f;
    float hy = (std::fabs(ay) < 0.9f) ? 1.0f : 0.0f;
    float hz = 0.0f;
    // u = normalize(cross(axis, h))
    float ux = ay * hz - az * hy;
    float uy = az * hx - ax * hz;
    float uz = ax * hy - ay * hx;
    const float uLen = std::sqrt(ux * ux + uy * uy + uz * uz);
    if (uLen < 1e-5f) return;
    ux /= uLen; uy /= uLen; uz /= uLen;
    // v = cross(axis, u)
    const float vx = ay * uz - az * uy;
    const float vy = az * ux - ax * uz;
    const float vz = ax * uy - ay * ux;

    constexpr int kSegs = 12;
    constexpr float kTwoPi = 6.28318530718f;
    constexpr float kCos45 = 0.70710678f;
    ImVec2 ring0[kSegs], ring1[kSegs], dome0[kSegs], dome1[kSegs];
    bool ok0[kSegs], ok1[kSegs], okD0[kSegs], okD1[kSegs];

    for (int i = 0; i < kSegs; ++i) {
        const float ang = (kTwoPi * i) / static_cast<float>(kSegs);
        const float ca = std::cos(ang) * cap.radius;
        const float sa = std::sin(ang) * cap.radius;
        const float ox = ux * ca + vx * sa;
        const float oy = uy * ca + vy * sa;
        const float oz = uz * ca + vz * sa;

        const float q0[3] = {cap.p0[0] + ox, cap.p0[1] + oy, cap.p0[2] + oz};
        const float q1[3] = {cap.p1[0] + ox, cap.p1[1] + oy, cap.p1[2] + oz};
        const float d0[3] = {
            cap.p0[0] - ax * (cap.radius * kCos45) + ox * kCos45,
            cap.p0[1] - ay * (cap.radius * kCos45) + oy * kCos45,
            cap.p0[2] - az * (cap.radius * kCos45) + oz * kCos45,
        };
        const float d1[3] = {
            cap.p1[0] + ax * (cap.radius * kCos45) + ox * kCos45,
            cap.p1[1] + ay * (cap.radius * kCos45) + oy * kCos45,
            cap.p1[2] + az * (cap.radius * kCos45) + oz * kCos45,
        };
        ok0[i] = projectWorldToScreen(vp, w, h, q0, ring0[i]);
        ok1[i] = projectWorldToScreen(vp, w, h, q1, ring1[i]);
        okD0[i] = projectWorldToScreen(vp, w, h, d0, dome0[i]);
        okD1[i] = projectWorldToScreen(vp, w, h, d1, dome1[i]);
    }

    for (int i = 0; i < kSegs; ++i) {
        const int j = (i + 1) % kSegs;
        if (ok0[i] && ok0[j]) dl->AddLine(ring0[i], ring0[j], color, thickness);
        if (ok1[i] && ok1[j]) dl->AddLine(ring1[i], ring1[j], color, thickness);
        if (okD0[i] && okD0[j]) dl->AddLine(dome0[i], dome0[j], color, thickness * 0.8f);
        if (okD1[i] && okD1[j]) dl->AddLine(dome1[i], dome1[j], color, thickness * 0.8f);
        if ((i % 3) == 0 && ok0[i] && ok1[i]) {
            dl->AddLine(ring0[i], ring1[i], color, thickness);
        }
    }

    // True hemispherical end caps (ring -> 45deg dome ring -> pole)
    const float pole0[3] = {cap.p0[0] - ax * cap.radius, cap.p0[1] - ay * cap.radius, cap.p0[2] - az * cap.radius};
    const float pole1[3] = {cap.p1[0] + ax * cap.radius, cap.p1[1] + ay * cap.radius, cap.p1[2] + az * cap.radius};
    ImVec2 sp0, sp1;
    const bool pok0 = projectWorldToScreen(vp, w, h, pole0, sp0);
    const bool pok1 = projectWorldToScreen(vp, w, h, pole1, sp1);
    for (int i = 0; i < kSegs; i += 3) {
        if (ok0[i] && okD0[i]) dl->AddLine(ring0[i], dome0[i], color, thickness * 0.85f);
        if (pok0 && okD0[i]) dl->AddLine(dome0[i], sp0, color, thickness * 0.85f);
        if (ok1[i] && okD1[i]) dl->AddLine(ring1[i], dome1[i], color, thickness * 0.85f);
        if (pok1 && okD1[i]) dl->AddLine(dome1[i], sp1, color, thickness * 0.85f);
    }
}

void drawSnapshotWireframe(ImDrawList* dl, const float vp[16], float w, float h,
                           const HitboxPoseSnapshot& snap, ImU32 bodyCol, ImU32 headCol, float thickness,
                           bool colorByMat = false) {
    if (!snap.valid) return;
    for (uint32_t i = 0; i < snap.capsuleCount; ++i) {
        const auto& cap = snap.capsules[i];
        const bool isHead = (cap.boneIdx == 47 || cap.matId == 25);
        ImU32 col = isHead ? headCol : bodyCol;
        float th = isHead ? (thickness + 0.5f) : thickness;
        if (colorByMat) {
            switch (cap.matId) {
                case 25: // Human_head (5.0x 5.56 / 4.0x 7.62 / 8.0x 9mm)
                    col = IM_COL32(255, 55, 55, 250);
                    th = thickness + 0.55f;
                    break;
                case 24: // Human_body - unarmored upper legs (1.7x)
                    col = IM_COL32(255, 200, 30, 245);
                    th = thickness + 0.25f;
                    break;
                case 77: // Human_limbs - arms & lower legs (1.1x 5.56/9mm, 1.0x 7.62)
                    col = IM_COL32(50, 235, 255, 240);
                    th = thickness + 0.10f;
                    break;
                case 23: // Human_bodyarmour - spine2 & spine3 (1.0x 5.56/9mm, 1.15x 7.62)
                    col = IM_COL32(85, 245, 115, 245);
                    th = thickness + 0.25f;
                    break;
                default: // e.g. 3703 poor body armor
                    col = IM_COL32(255, 140, 40, 240);
                    break;
            }
        }
        drawCapsuleWireframe(dl, vp, w, h, cap, col, th);
    }
}

void drawEnemyCameraMarker(ImDrawList* dl, const float vp[16], float w, float h,
                           const HitboxPoseSnapshot& snap, const float /*obsCamRight*/[3]) {
    if (!snap.valid || !snap.camValid) return;
    const float rayLen = 0.55f;
    const float pLook[3] = {
        snap.camPos[0] + snap.camFwd[0] * rayLen,
        snap.camPos[1] + snap.camFwd[1] * rayLen,
        snap.camPos[2] + snap.camFwd[2] * rayLen,
    };
    ImVec2 sCam, sLook;
    if (!projectWorldToScreen(vp, w, h, snap.camPos, sCam)) return;
    if (projectWorldToScreen(vp, w, h, pLook, sLook)) {
        const float dx = sLook.x - sCam.x;
        const float dy = sLook.y - sCam.y;
        // Draw forward look ray from camera point (foreshortens to a point when looking straight at observer)
        if ((dx * dx + dy * dy) > 4.0f) {
            dl->AddLine(sCam, sLook, IM_COL32(0, 0, 0, 220), 4.0f);
            dl->AddLine(sCam, sLook, IM_COL32(255, 70, 245, 255), 2.2f);
            dl->AddCircleFilled(sLook, 2.8f, IM_COL32(255, 255, 255, 255));
        }
    }
    // Exact 1P camera origin point
    dl->AddCircleFilled(sCam, 5.5f, IM_COL32(0, 0, 0, 235));
    dl->AddCircleFilled(sCam, 3.8f, IM_COL32(255, 70, 245, 255));
    dl->AddCircle(sCam, 6.0f, IM_COL32(255, 255, 255, 255), 14, 1.5f);
}

void sampleFrameOverlayState(void* realDevPtr) {
    g_ov.valid = false;
    if (!g_exeBase || g_isActor) return;

    // Viewport dimensions
    if (realDevPtr) {
        auto* dev = static_cast<IDirect3DDevice9*>(realDevPtr);
        D3DVIEWPORT9 vp9{};
        if (SUCCEEDED(dev->GetViewport(&vp9)) && vp9.Width > 0 && vp9.Height > 0) {
            g_ov.screenW = static_cast<float>(vp9.Width);
            g_ov.screenH = static_cast<float>(vp9.Height);
        }
    }

    if (!readActiveViewProjAndCam(g_ov.viewProj, g_ov.camPos, g_ov.camFwd, g_ov.camRight)) {
        return;
    }

    void* targetSoldier = findRemoteTargetSoldier();
    if (!targetSoldier) return;

    // Extract client-rendered hitbox (still holding exact BF2FrameInterpolator transform at Present()!)
    auto** ovt = *reinterpret_cast<void***>(targetSoldier);
    using FnGetMat = const float*(__thiscall*)(void*);
    const float* clientMat = reinterpret_cast<FnGetMat>(ovt[0x80 / 4])(targetSoldier);
    if (!clientMat) return;

    const auto* sb = static_cast<const uint8_t*>(targetSoldier);
    std::memset(&g_ov.clientSnap, 0, sizeof(g_ov.clientSnap));
    g_ov.clientSnap.rootPos[0] = clientMat[12];
    g_ov.clientSnap.rootPos[1] = clientMat[13];
    g_ov.clientSnap.rootPos[2] = clientMat[14];
    g_ov.clientSnap.facingDeg = *reinterpret_cast<const float*>(sb + 0x224);
    g_ov.clientSnap.pitchDeg = *reinterpret_cast<const float*>(sb + 0x238);
    g_ov.clientSnap.pose = *reinterpret_cast<const int32_t*>(sb + 0x230);
    void* skel = *reinterpret_cast<void* const*>(sb + 0x290);
    if (skel) {
        g_ov.clientSnap.capsuleCount = extractSkeletonCapsules(
            skel, clientMat, g_ov.clientSnap.capsules, kMaxHitboxCapsules, g_ov.clientSnap.headCenter);
    }
    g_ov.clientSnap.valid = 1;

    // Read SoldierNetworkable diagnostics (predict state, ring span, predictTime - newestTime)
    g_ov.predState = -1;
    g_ov.predMinusNewestMs = 0.0f;
    g_ov.ringSpanMs = 0.0f;
    g_ov.clientTick = *reinterpret_cast<const uint32_t*>(g_exeBase + proffsets::exe::kGlobal_WorldPrefTickCount);

    using FnGetNet = void*(__thiscall*)(void*);
    void* net = reinterpret_cast<FnGetNet>(ovt[0xD4 / 4])(targetSoldier);
    if (net && isReadable(net, 0x60)) {
        uint8_t* netObj = *reinterpret_cast<uint8_t* const*>(static_cast<uint8_t*>(net) + 0x18);
        if (netObj && isReadable(netObj - 0x20, 0x40)) {
            g_ov.predState = *reinterpret_cast<const int32_t*>(netObj + 0x10); // m_dword10: 0=snap,1=extrap,2=interp
            const uint32_t count = *reinterpret_cast<const uint32_t*>(netObj - 0x18);
            const uint32_t head = *reinterpret_cast<const uint32_t*>(netObj - 0x14);
            const uint32_t tail = *reinterpret_cast<const uint32_t*>(netObj - 0x10);
            uint8_t* updates = *reinterpret_cast<uint8_t* const*>(netObj + 0x18);
            uint8_t* netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
            if (updates && netMgr && count >= 1u && head < 4u && tail < 4u) {
                const float newestT = *reinterpret_cast<const float*>(updates + static_cast<size_t>(head) * 0xA0u);
                const float oldestT = *reinterpret_cast<const float*>(updates + static_cast<size_t>(tail) * 0xA0u);
                const uint32_t interpMs = *reinterpret_cast<const uint32_t*>(
                    netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
                const uint32_t extrapMs = *reinterpret_cast<const uint32_t*>(
                    netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff);
                g_ov.cliInterpMs = interpMs;
                g_ov.cliExtrapMs = extrapMs;
                const float clientWorldMs = static_cast<float>(g_ov.clientTick) * (1000.0f / 30.0f);
                g_ov.predMinusNewestMs = (clientWorldMs - static_cast<float>(interpMs)) - newestT;
                g_ov.ringSpanMs = newestT - oldestT;
            }
        }
    }

    // Read server authoritative ground truth from shared memory
    ServerHitboxShm shm{};
    if (!readShmSnapshot(shm) || !shm.targetFound) return;

    g_ov.srvTick = shm.serverTick;
    g_ov.srvPingMs = shm.observerPingMs;
    g_ov.srvInterpMs = shm.observerInterpMs;
    g_ov.srvLatencyMs = shm.observerLatencySec * 1000.0f;
    g_ov.srvEffRewindMs = shm.observerEffRewindSec * 1000.0f;
    g_ov.proxyRttMs = shm.proxyRttMs;
    g_ov.proxyC2sMs = shm.proxyC2sMs;
    g_ov.proxyS2cMs = shm.proxyS2cMs;
    g_ov.proxyJitterMs = shm.proxyJitterMs;
    g_ov.proxyDrops = shm.proxyDropCount;
    g_ov.srvShotSnap = shm.shotRewind;
    g_ov.srvLiveSnap = shm.live;

    // Sub-tick advance server snapshots smoothly between 30 Hz server ticks using QPC delta
    LARGE_INTEGER qpcNow{};
    QueryPerformanceCounter(&qpcNow);
    if (shm.serverQpcFreq > 0 && qpcNow.QuadPart > shm.serverQpc) {
        double subDt = static_cast<double>(qpcNow.QuadPart - shm.serverQpc) / static_cast<double>(shm.serverQpcFreq);
        subDt = std::clamp(subDt, 0.0, 1.0 / 30.0);
        const float dtF = static_cast<float>(subDt);
        auto advanceSnap = [dtF](HitboxPoseSnapshot& s) {
            if (!s.valid) return;
            const float dx = s.vel[0] * dtF;
            const float dy = s.vel[1] * dtF;
            const float dz = s.vel[2] * dtF;
            s.rootPos[0] += dx; s.rootPos[1] += dy; s.rootPos[2] += dz;
            s.headCenter[0] += dx; s.headCenter[1] += dy; s.headCenter[2] += dz;
            if (s.camValid) {
                s.camPos[0] += dx; s.camPos[1] += dy; s.camPos[2] += dz;
            }
            for (uint32_t i = 0; i < s.capsuleCount; ++i) {
                s.capsules[i].p0[0] += dx; s.capsules[i].p0[1] += dy; s.capsules[i].p0[2] += dz;
                s.capsules[i].p1[0] += dx; s.capsules[i].p1[1] += dy; s.capsules[i].p1[2] += dz;
            }
        };
        advanceSnap(g_ov.srvShotSnap);
        advanceSnap(g_ov.srvLiveSnap);
    }

    // Compute exact 3D, head, lateral (screen-horizontal), and depth errors (Client - ServerShot)
    const float drx = g_ov.clientSnap.rootPos[0] - g_ov.srvShotSnap.rootPos[0];
    const float dry = g_ov.clientSnap.rootPos[1] - g_ov.srvShotSnap.rootPos[1];
    const float drz = g_ov.clientSnap.rootPos[2] - g_ov.srvShotSnap.rootPos[2];
    g_ov.errRootCm = std::sqrt(drx * drx + dry * dry + drz * drz) * 100.0f;

    const float dhx = g_ov.clientSnap.headCenter[0] - g_ov.srvShotSnap.headCenter[0];
    const float dhy = g_ov.clientSnap.headCenter[1] - g_ov.srvShotSnap.headCenter[1];
    const float dhz = g_ov.clientSnap.headCenter[2] - g_ov.srvShotSnap.headCenter[2];
    g_ov.errHeadCm = std::sqrt(dhx * dhx + dhy * dhy + dhz * dhz) * 100.0f;

    g_ov.errLateralCm = (drx * g_ov.camRight[0] + dry * g_ov.camRight[1] + drz * g_ov.camRight[2]) * 100.0f;
    g_ov.errDepthCm = (drx * g_ov.camFwd[0] + dry * g_ov.camFwd[1] + drz * g_ov.camFwd[2]) * 100.0f;

    const float dlx = g_ov.clientSnap.rootPos[0] - g_ov.srvLiveSnap.rootPos[0];
    const float dly = g_ov.clientSnap.rootPos[1] - g_ov.srvLiveSnap.rootPos[1];
    const float dlz = g_ov.clientSnap.rootPos[2] - g_ov.srvLiveSnap.rootPos[2];
    g_ov.errLiveRootCm = std::sqrt(dlx * dlx + dly * dly + dlz * dlz) * 100.0f;

    const float tdx = g_ov.srvShotSnap.rootPos[0] - g_ov.camPos[0];
    const float tdy = g_ov.srvShotSnap.rootPos[1] - g_ov.camPos[1];
    const float tdz = g_ov.srvShotSnap.rootPos[2] - g_ov.camPos[2];
    g_ov.targetDistM = std::sqrt(tdx * tdx + tdy * tdy + tdz * tdz);
    g_ov.targetSpeedMs = std::sqrt(
        g_ov.srvLiveSnap.vel[0] * g_ov.srvLiveSnap.vel[0] +
        g_ov.srvLiveSnap.vel[2] * g_ov.srvLiveSnap.vel[2]);

    // Virtual hit-reg test: aim a ray directly at the CLIENT's rendered torso/chest center
    // (simulating a human aiming dead-center on the visible enemy) and check if that ray
    // ALSO hits the SERVER's lag-compensated hitbox!
    float aimPos[3] = {
        g_ov.clientSnap.headCenter[0],
        g_ov.clientSnap.headCenter[1] - 0.35f,
        g_ov.clientSnap.headCenter[2],
    };
    for (uint32_t i = 0; i < g_ov.clientSnap.capsuleCount; ++i) {
        const auto& c = g_ov.clientSnap.capsules[i];
        if (c.boneIdx == 11 || c.boneIdx == 10 || c.boneIdx == 9) {
            aimPos[0] = 0.5f * (c.p0[0] + c.p1[0]);
            aimPos[1] = 0.5f * (c.p0[1] + c.p1[1]);
            aimPos[2] = 0.5f * (c.p0[2] + c.p1[2]);
            break;
        }
    }
    float rayDir[3] = {
        aimPos[0] - g_ov.camPos[0],
        aimPos[1] - g_ov.camPos[1],
        aimPos[2] - g_ov.camPos[2],
    };
    const float rayLen = std::sqrt(rayDir[0] * rayDir[0] + rayDir[1] * rayDir[1] + rayDir[2] * rayDir[2]);
    if (rayLen > 0.1f) {
        rayDir[0] /= rayLen; rayDir[1] /= rayLen; rayDir[2] /= rayLen;
        g_ov.clientRayHit = rayHitsSnapshot(g_ov.camPos, rayDir, rayLen + 5.0f, g_ov.clientSnap) ? 1 : 0;
        g_ov.serverRayHit = rayHitsSnapshot(g_ov.camPos, rayDir, rayLen + 5.0f, g_ov.srvShotSnap) ? 1 : 0;
    } else {
        g_ov.clientRayHit = 0;
        g_ov.serverRayHit = 0;
    }

    g_ov.valid = true;
}

void openTraceCsv() {
    if (g_csvFp || g_outDir.empty() || g_isActor) return;
    std::string p = g_outDir + "\\infantry_trace.csv";
    g_csvFp = std::fopen(p.c_str(), "wb");
    if (g_csvFp) {
        std::fprintf(g_csvFp,
            "video_frame,time_ms,client_tick,srv_tick,pred_state,pred_minus_newest_ms,ring_span_ms,"
            "proxy_rtt_ms,proxy_c2s_ms,proxy_s2c_ms,proxy_jitter_ms,proxy_drops,"
            "srv_ping_ms,srv_interp_ms,srv_latency_ms,srv_eff_rewind_ms,"
            "err_root_cm,err_head_cm,err_lateral_cm,err_depth_cm,err_live_root_cm,"
            "target_dist_m,target_speed_ms,client_pose,srv_pose,client_hit,server_hit,"
            "cli_x,cli_y,cli_z,srv_rw_x,srv_rw_y,srv_rw_z,srv_live_x,srv_live_y,srv_live_z\n");
    }
    LARGE_INTEGER fq{}, now{};
    QueryPerformanceFrequency(&fq);
    QueryPerformanceCounter(&now);
    g_qpcFreq = fq.QuadPart > 0 ? fq.QuadPart : 1;
    g_qpcStart = now.QuadPart;
}

void openShmReadOnly() {
    if (g_shm || g_isActor) return;
    const char* shmPath = std::getenv("PRBENCH_HITBOX_SHM");
    if (!shmPath || !shmPath[0]) return;
    g_shmFile = CreateFileA(shmPath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_shmFile == INVALID_HANDLE_VALUE) return;
    g_shmMap = CreateFileMappingA(g_shmFile, nullptr, PAGE_READONLY, 0,
                                  static_cast<DWORD>(sizeof(ServerHitboxShm)), nullptr);
    if (g_shmMap) {
        g_shm = static_cast<const ServerHitboxShm*>(
            MapViewOfFile(g_shmMap, FILE_MAP_READ, 0, 0, sizeof(ServerHitboxShm)));
    }
    logLine("[infantry] mapped SHM=%p from %s", static_cast<const void*>(g_shm), shmPath);
}

} // namespace

bool infantryShowcaseEnabled() {
    ensureEnv();
    return g_enabled;
}

bool infantryShowcaseIsActor() {
    ensureEnv();
    return g_enabled && g_isActor;
}

void initInfantryShowcaseAtDirect3DCreate9() {
    ensureEnv();
    if (!g_enabled || g_initDone) return;
    g_initDone = true;

    g_exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (!g_exeBase) return;

    // 1. BF2Engine::startGame (0x00404B1B): bypass Flash menuFlow branch
    static const uint8_t kExpected[6] = {0x80, 0x7D, 0x0C, 0x00, 0x74, 0x3B};
    static const uint8_t kPatched[6]  = {0x80, 0x7D, 0x0C, 0x00, 0xEB, 0x3B};
    patchBytes(reinterpret_cast<void*>(g_exeBase + 0x004B1B), kExpected, kPatched, sizeof(kExpected));

    // 2. BuildNrUtil::getNetVersionNumber (0x004320B0): match PRBF2_w32ded.exe (0x150C5101)
    static const uint8_t kVerExpected[6] = {0xB8, 0x00, 0x51, 0x0C, 0x15, 0xC3};
    static const uint8_t kVerPatched[6]  = {0xB8, 0x01, 0x51, 0x0C, 0x15, 0xC3};
    patchBytes(reinterpret_cast<void*>(g_exeBase + 0x0320B0), kVerExpected, kVerPatched, sizeof(kVerExpected));

    // 3. Prologue detour on PlayerAction::set (0x005BC890)
    static const uint8_t kPaExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00};
    void* paTarget = reinterpret_cast<void*>(g_exeBase + 0x1BC890);
    g_origPlayerActionSet = reinterpret_cast<FnPlayerActionSet>(
        installPrologueDetour(paTarget, reinterpret_cast<const void*>(&hookInfantryPlayerActionSet),
                              kPaExpected, sizeof(kPaExpected)));

    logLine("[infantry] init role=%s scenario=%s label=%s detour=%s",
            g_isActor ? "actor" : "observer", g_scenario.c_str(), g_label.c_str(),
            g_origPlayerActionSet ? "APPLIED" : "FAILED");
}

void infantryShowcaseTickFrame(void* realDev, int /*frameIdx*/) {
    if (!g_enabled || !g_exeBase || g_exitRequested) return;

    const DWORD now = GetTickCount();
    if (g_stageStartMs == 0) g_stageStartMs = now;

    if (!g_isActor && !g_shm) {
        openShmReadOnly();
    }

    void* soldier = getLocalOnFootSoldier();

    switch (g_stage) {
        case Stage::WaitPlaying: {
            if (getGameStatus() == 1 && getLocalPlayer() != nullptr) {
                g_stage = Stage::AutoSpawn;
                g_stageStartMs = now;
                g_lastSpawnTryMs = 0;
                logLine("[infantry] stage -> AutoSpawn");
            }
            break;
        }
        case Stage::AutoSpawn: {
            if (soldier) {
                g_stage = Stage::AlignWaitPos;
                g_stageStartMs = now;
                g_spawnedAtMs = now;
                logLine("[infantry] stage -> AlignWaitPos (soldier=%p)", soldier);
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
            if (now - g_stageStartMs >= 650) {
                g_stage = Stage::AlignAim;
                g_stageStartMs = now;
                logLine("[infantry] stage -> AlignAim (target yaw=%.2f pitch=%.2f)", g_targetYaw, g_targetPitch);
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
            const bool aligned = std::fabs(wrap180(g_targetYaw - sy)) < 0.08f &&
                                 std::fabs(g_targetPitch - sp) < 0.08f;
            const bool drawDone = g_isActor || (now - g_spawnedAtMs >= 2750);
            if ((aligned && drawDone) || (now - g_stageStartMs >= 2800)) {
                if (!g_isActor && g_useAds) {
                    g_adsTicksLeft = 2;
                    g_stage = Stage::AdsToggle;
                    g_stageStartMs = now;
                    logLine("[infantry] stage -> AdsToggle (aligned=%d pitch=%.2f yaw=%.2f)", aligned ? 1 : 0, sp, sy);
                } else {
                    if (!g_readyFlagWritten) {
                        g_readyFlagWritten = true;
                        writeFlag(g_isActor ? "actor_ready.flag" : "observer_ready.flag");
                    }
                    g_stage = Stage::WaitGo;
                    g_stageStartMs = now;
                    logLine("[infantry] stage -> WaitGo (ready flag written)");
                }
            }
            break;
        }
        case Stage::AdsToggle: {
            if (g_adsTicksLeft <= 0 && now - g_stageStartMs >= 200) {
                if (!g_readyFlagWritten) {
                    g_readyFlagWritten = true;
                    writeFlag("observer_ready.flag");
                }
                g_stage = Stage::WaitGo;
                g_stageStartMs = now;
                logLine("[infantry] stage -> WaitGo (ADS enabled, observer_ready.flag written)");
            }
            break;
        }
        case Stage::WaitGo: {
            if (fileExists(g_outDir + "\\go.flag")) {
                g_stage = Stage::Active;
                g_stageStartMs = now;
                if (!g_isActor) {
                    openTraceCsv();
                    g_captureActive = true;
                }
                logLine("[infantry] stage -> Active (go.flag detected)");
            }
            break;
        }
        case Stage::Active: {
            if (g_isActor) {
                if (fileExists(g_outDir + "\\stop.flag") || (now - g_stageStartMs >= 35000u)) {
                    g_stage = Stage::Done;
                    g_exitRequested = true;
                    logLine("[actor] stop.flag or timeout -> clean exit");
                }
            } else {
                sampleFrameOverlayState(realDev);
                if (g_videoFramesWritten >= g_recordFrames) {
                    g_captureActive = false;
                    g_stage = Stage::Done;
                    g_exitRequested = true;
                    writeFlag("stop.flag");
                    logLine("[infantry] stage -> Done (frames=%d samples=%u meanHead=%.1fcm meanRoot=%.1fcm meanAbsLat=%.1fcm maxHead=%.1fcm extrap=%u snap=%u hitAgree=%u/%u falseHit=%u)",
                            g_videoFramesWritten, g_statSamples,
                            g_statSamples ? (g_sumHeadCm / g_statSamples) : 0.0,
                            g_statSamples ? (g_sumRootCm / g_statSamples) : 0.0,
                            g_statSamples ? (g_sumAbsLatCm / g_statSamples) : 0.0,
                            g_maxHeadCm, g_extrapSamples, g_snapSamples,
                            g_bothHits, g_clientHits, g_falseHits);
                    shutdownInfantryShowcase();
                    if (HMODULE qol = GetModuleHandleA("pr_qol.dll")) {
                        using FnVoid = void(WINAPI*)();
                        if (auto fn = reinterpret_cast<FnVoid>(reinterpret_cast<void*>(GetProcAddress(qol, "PrQol_FlushStats")))) {
                            fn();
                        }
                    }
                }
            }
            break;
        }
        case Stage::Done:
            break;
    }
}

bool infantryShowcaseWantsOverlay() {
    return g_enabled && !g_isActor && g_drawOverlay && g_stage == Stage::Active && g_ov.valid;
}

void infantryShowcaseDrawOverlay() {
    if (!infantryShowcaseWantsOverlay()) return;

    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    const float w = g_ov.screenW;
    const float h = g_ov.screenH;

    // 1. Optional Dim Yellow: Live un-rewound server hitbox (shows peeker's advantage / true real-time pos)
    if (!g_serverOnly && g_showLiveServer && g_ov.srvLiveSnap.valid) {
        drawSnapshotWireframe(dl, g_ov.viewProj, w, h, g_ov.srvLiveSnap,
                              IM_COL32(255, 220, 40, 110), IM_COL32(255, 240, 90, 150), 1.0f);
    }

    // 2. Red / Orange (or color-coded by PR damage material): Server Authoritative Hitbox
    if (g_ov.srvShotSnap.valid) {
        drawSnapshotWireframe(dl, g_ov.viewProj, w, h, g_ov.srvShotSnap,
                              IM_COL32(255, 65, 55, 220), IM_COL32(255, 130, 40, 255),
                              g_serverOnly ? 2.0f : 1.75f, g_colorByMat);
    }

    // 3. Cyan / Green: Client-Rendered Hitbox (hidden in server-only inspection mode)
    if (!g_serverOnly && g_ov.clientSnap.valid) {
        drawSnapshotWireframe(dl, g_ov.viewProj, w, h, g_ov.clientSnap,
                              IM_COL32(40, 245, 220, 225), IM_COL32(90, 255, 130, 255), 1.75f);
    }

    // 4. Optional Enemy 1P Camera eye-level line & forward sightline (exact server SoldierCamera transform)
    if (g_showEnemyCam && g_ov.srvShotSnap.valid && g_ov.srvShotSnap.camValid) {
        drawEnemyCameraMarker(dl, g_ov.viewProj, w, h, g_ov.srvShotSnap, g_ov.camRight);
    }

    // 5. Error vector line connecting Client Head -> Server Rewind Head
    if (!g_serverOnly) {
        ImVec2 pCliHead, pSrvHead;
        if (projectWorldToScreen(g_ov.viewProj, w, h, g_ov.clientSnap.headCenter, pCliHead) &&
            projectWorldToScreen(g_ov.viewProj, w, h, g_ov.srvShotSnap.headCenter, pSrvHead)) {
            dl->AddLine(pCliHead, pSrvHead, IM_COL32(255, 255, 255, 235), 2.0f);
            dl->AddCircleFilled(pCliHead, 3.0f, IM_COL32(40, 245, 220, 255));
            dl->AddCircleFilled(pSrvHead, 3.0f, IM_COL32(255, 65, 55, 255));
        }
    }

    if (g_hideHudBox) return;

    // 5. Crisp compact HUD panel (top-left) showing live accuracy & legend
    const char* modeStr = (g_ov.predState == 2) ? "INTERP"
                        : (g_ov.predState == 1) ? "EXTRAP"
                        : (g_ov.predState == 0) ? "SNAP" : "N/A";
    const ImU32 modeCol = (g_ov.predState == 2) ? IM_COL32(90, 255, 130, 255)
                        : (g_ov.predState == 1) ? IM_COL32(255, 185, 50, 255)
                        : IM_COL32(255, 75, 75, 255);

    const float bx = 14.0f, by = 14.0f, bw = 545.0f, bh = 152.0f;
    dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw, by + bh), IM_COL32(10, 14, 20, 195), 6.0f);
    dl->AddRect(ImVec2(bx, by), ImVec2(bx + bw, by + bh), IM_COL32(90, 110, 135, 180), 6.0f, 1.2f);

    char line[256];
    float y = by + 8.0f;
    std::snprintf(line, sizeof(line), "%s  |  %s  |  dist=%.1fm  v=%.2fm/s",
                  g_label.c_str(), g_scenario.c_str(), g_ov.targetDistM, g_ov.targetSpeedMs);
    dl->AddText(ImVec2(bx + 10.0f, y), IM_COL32(240, 245, 255, 255), line);
    y += 18.0f;

    std::snprintf(line, sizeof(line), "Head Err: %5.1f cm   Lateral: %+5.1f cm   Root: %5.1f cm",
                  g_ov.errHeadCm, g_ov.errLateralCm, g_ov.errRootCm);
    const ImU32 errCol = (g_ov.errHeadCm < 12.0f) ? IM_COL32(90, 255, 130, 255)
                       : (g_ov.errHeadCm < 25.0f) ? IM_COL32(255, 210, 60, 255)
                       : IM_COL32(255, 80, 70, 255);
    dl->AddText(ImVec2(bx + 10.0f, y), errCol, line);
    y += 18.0f;

    std::snprintf(line, sizeof(line), "Mode: %-6s  (t-newest=%+5.0fms  ring=%4.0fms)",
                  modeStr, g_ov.predMinusNewestMs, g_ov.ringSpanMs);
    dl->AddText(ImVec2(bx + 10.0f, y), modeCol, line);
    y += 18.0f;

    std::snprintf(line, sizeof(line), "Proxy RTT=%3.0fms (C2S=%2.0f S2C=%2.0f jit=%.0f drop=%u)",
                  g_ov.proxyRttMs, g_ov.proxyC2sMs, g_ov.proxyS2cMs, g_ov.proxyJitterMs, g_ov.proxyDrops);
    dl->AddText(ImVec2(bx + 10.0f, y), IM_COL32(190, 205, 225, 255), line);
    y += 18.0f;

    std::snprintf(line, sizeof(line), "Srv ping=%ums interp=%u(cli=%u)ms rewind=%.0fms (shot=%.0fms)",
                  g_ov.srvPingMs, g_ov.srvInterpMs, g_ov.cliInterpMs, g_ov.srvLatencyMs, g_ov.srvEffRewindMs);
    dl->AddText(ImVec2(bx + 10.0f, y), IM_COL32(190, 205, 225, 255), line);
    y += 18.0f;

    const double hitAgreePct = (g_clientHits > 0) ? (100.0 * g_bothHits / g_clientHits) : 100.0;
    const double meanHead = (g_statSamples > 0) ? (g_sumHeadCm / g_statSamples) : 0.0;
    std::snprintf(line, sizeof(line), "AvgHead=%.1fcm  Max=%.1fcm  AimHitReg=%.1f%%",
                  meanHead, g_maxHeadCm, hitAgreePct);
    dl->AddText(ImVec2(bx + 10.0f, y), IM_COL32(230, 238, 250, 255), line);
    y += 20.0f;

    // Color legend
    dl->AddRectFilled(ImVec2(bx + 10.0f, y + 3.0f), ImVec2(bx + 20.0f, y + 13.0f), IM_COL32(40, 245, 220, 255));
    dl->AddText(ImVec2(bx + 24.0f, y), IM_COL32(40, 245, 220, 255), "Client Hitbox");
    dl->AddRectFilled(ImVec2(bx + 124.0f, y + 3.0f), ImVec2(bx + 134.0f, y + 13.0f), IM_COL32(255, 65, 55, 255));
    dl->AddText(ImVec2(bx + 138.0f, y), IM_COL32(255, 85, 75, 255), "Server LagComp");
    if (g_showLiveServer) {
        dl->AddRectFilled(ImVec2(bx + 254.0f, y + 3.0f), ImVec2(bx + 264.0f, y + 13.0f), IM_COL32(255, 220, 40, 220));
        dl->AddText(ImVec2(bx + 268.0f, y), IM_COL32(255, 225, 70, 220), "Server Live");
    }
}

bool infantryShowcaseShouldCaptureFrame() {
    return g_enabled && !g_isActor && g_captureActive;
}

void infantryShowcaseOnVideoFrameWritten() {
    if (!g_enabled || g_isActor || !g_captureActive) return;

    const int fIdx = g_videoFramesWritten++;
    LARGE_INTEGER now{};
    QueryPerformanceCounter(&now);
    const double tMs = static_cast<double>(now.QuadPart - g_qpcStart) * 1000.0 / static_cast<double>(g_qpcFreq);

    if (g_ov.valid) {
        ++g_statSamples;
        g_sumHeadCm += g_ov.errHeadCm;
        g_sumRootCm += g_ov.errRootCm;
        g_sumAbsLatCm += std::fabs(g_ov.errLateralCm);
        if (g_ov.errHeadCm > g_maxHeadCm) g_maxHeadCm = g_ov.errHeadCm;
        if (g_ov.predState == 1) ++g_extrapSamples;
        if (g_ov.predState == 0) ++g_snapSamples;
        if (g_ov.clientRayHit) {
            ++g_clientHits;
            if (g_ov.serverRayHit) ++g_bothHits;
            else ++g_falseHits;
        }
    }

    if (g_csvFp && g_ov.valid) {
        std::fprintf(g_csvFp,
            "%d,%.3f,%u,%u,%d,%.2f,%.2f,"
            "%.2f,%.2f,%.2f,%.2f,%u,"
            "%u,%u,%.2f,%.2f,"
            "%.2f,%.2f,%.2f,%.2f,%.2f,"
            "%.2f,%.3f,%d,%d,%d,%d,"
            "%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f\n",
            fIdx, tMs, g_ov.clientTick, g_ov.srvTick, g_ov.predState,
            g_ov.predMinusNewestMs, g_ov.ringSpanMs,
            g_ov.proxyRttMs, g_ov.proxyC2sMs, g_ov.proxyS2cMs, g_ov.proxyJitterMs, g_ov.proxyDrops,
            g_ov.srvPingMs, g_ov.srvInterpMs, g_ov.srvLatencyMs, g_ov.srvEffRewindMs,
            g_ov.errRootCm, g_ov.errHeadCm, g_ov.errLateralCm, g_ov.errDepthCm, g_ov.errLiveRootCm,
            g_ov.targetDistM, g_ov.targetSpeedMs, g_ov.clientSnap.pose, g_ov.srvShotSnap.pose,
            g_ov.clientRayHit, g_ov.serverRayHit,
            g_ov.clientSnap.rootPos[0], g_ov.clientSnap.rootPos[1], g_ov.clientSnap.rootPos[2],
            g_ov.srvShotSnap.rootPos[0], g_ov.srvShotSnap.rootPos[1], g_ov.srvShotSnap.rootPos[2],
            g_ov.srvLiveSnap.rootPos[0], g_ov.srvLiveSnap.rootPos[1], g_ov.srvLiveSnap.rootPos[2]);
    }
}

bool infantryShowcaseWantsExit() {
    return g_enabled && g_exitRequested;
}

void shutdownInfantryShowcase() {
    if (g_csvFp) {
        std::fflush(g_csvFp);
        std::fclose(g_csvFp);
        g_csvFp = nullptr;
    }
    if (g_shm) {
        UnmapViewOfFile(g_shm);
        g_shm = nullptr;
    }
    if (g_shmMap) {
        CloseHandle(g_shmMap);
        g_shmMap = nullptr;
    }
    if (g_shmFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_shmFile);
        g_shmFile = INVALID_HANDLE_VALUE;
    }
}

} // namespace prbench
