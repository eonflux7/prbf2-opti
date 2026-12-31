// Measurement-only dbghelp.dll proxy loaded strictly inside disposable bench/runtime_ded
// by retail PRBF2_w32ded.exe. Publishes authoritative live & lag-compensated soldier
// hitboxes (exact LatencyCompensation::getLatency + getLatencyCompensatedTransformation +
// Skeleton collision capsules) into file-backed shared memory for the client overlay.

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "hitbox_shm.h"

namespace {

// Verified retail PRBF2_w32ded.exe (v1.9.0.1) RVAs (ImageBase 0x00400000)
constexpr uintptr_t kDed_Fn_SimulateFrame       = 0x04A840; // 0x0044A840 GameServer::simulateFrame(float)
constexpr uintptr_t kDed_Fn_GetLatency          = 0x29E680; // 0x0069E680 LatencyCompensation::getLatency(__fastcall IPlayer*)
constexpr uintptr_t kDed_Fn_GetCollisionSkel    = 0x14DFB0; // 0x0054DFB0 Soldier::getCollisionSkeleton(int pose)
constexpr uintptr_t kDed_Global_GameLogic       = 0x43BF50; // 0x0083BF50
constexpr uintptr_t kDed_Global_PlayerManager   = 0x49AE50; // 0x0089AE50
constexpr uintptr_t kDed_Global_WorldTickCount  = 0x45D090; // 0x0085D090 uint32_t WorldPref::mTickCount
constexpr uintptr_t kDed_Global_WorldTime       = 0x45D088; // 0x0085D088 double   WorldPref::mWorldTime
constexpr uintptr_t kDed_Global_IID_IObject     = 0x3FEB0C; // 0x007FEB0C IID_IObject (verified at 0x00550170)

using FnSimulateFrame = bool(__thiscall*)(void* gameServer, float dt);
using FnGetLatency = float(__fastcall*)(void* player);
using FnGetCollisionSkel = void*(__thiscall*)(void* soldier, int pose);
using FnMiniDumpWriteDump = BOOL(WINAPI*)(HANDLE, DWORD, HANDLE, uint32_t, void*, void*, void*);

HMODULE g_realDbgHelp = nullptr;
FnMiniDumpWriteDump g_origMiniDump = nullptr;

uintptr_t g_exeBase = 0;
FnSimulateFrame g_origSimulateFrame = nullptr;
FnGetLatency g_fnGetLatency = nullptr;
FnGetCollisionSkel g_fnGetCollisionSkel = nullptr;

HANDLE g_shmFile = INVALID_HANDLE_VALUE;
HANDLE g_shmMap = nullptr;
prbench::ServerHitboxShm* g_shm = nullptr;

std::FILE* g_csvFp = nullptr;
std::string g_logPath;
std::string g_observerName = "PRObserver";
std::string g_targetName = "PRActor";
int64_t g_qpcFreq = 1;
uint32_t g_tickSamples = 0;

void logLine(const char* fmt, ...) {
    if (g_logPath.empty()) return;
    if (std::FILE* fp = std::fopen(g_logPath.c_str(), "ab")) {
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

// Read VC7.1 std::string (sizeof == 28: +0x00 alloc, +0x04 buf[16]/ptr, +0x14 len, +0x18 cap)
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

bool readSoldierCameraWorld(void* /*player*/, void* soldier, float outPos[3], float outFwd[3]) {
    if (!soldier || !g_exeBase || !isReadable(soldier, 0x1E0)) return false;
    // Verified byte-for-byte at PRBF2_w32ded.exe 0x00550160 (Soldier::updateCameraTransformation):
    //   m_ownCameras._Myhead = *(soldier + 0x1D0), begin = *(head), ICameraObject* = *(begin + 0x10)
    const uint8_t* mapHead = *reinterpret_cast<const uint8_t* const*>(
        static_cast<const uint8_t*>(soldier) + 0x1D0);
    if (!mapHead || !isReadable(mapHead, 0x18)) return false;
    const uint8_t* firstNode = *reinterpret_cast<const uint8_t* const*>(mapHead);
    if (!firstNode || firstNode == mapHead || !isReadable(firstNode, 0x18)) return false;
    void* camIface = *reinterpret_cast<void* const*>(firstNode + 0x10);
    if (!camIface || !isReadable(camIface, 4)) return false;
    const uint32_t iidObj = *reinterpret_cast<const uint32_t*>(g_exeBase + kDed_Global_IID_IObject);
    auto** cvt = *reinterpret_cast<void***>(camIface);
    using FnQI = void*(__thiscall*)(void*, uint32_t);
    void* camObj = reinterpret_cast<FnQI>(cvt[0x0C / 4])(camIface, iidObj);
    if (!camObj || !isReadable(camObj, 0x30)) return false;
    auto** ovt = *reinterpret_cast<void***>(camObj);
    using FnGetMat = const float*(__thiscall*)(void*);
    const float* mat = reinterpret_cast<FnGetMat>(ovt[0x80 / 4])(camObj);
    if (!mat || !isReadable(mat, 16 * sizeof(float)) || !std::isfinite(mat[12]) || !std::isfinite(mat[13])) {
        return false;
    }
    outPos[0] = mat[12];
    outPos[1] = mat[13];
    outPos[2] = mat[14];
    outFwd[0] = mat[8];
    outFwd[1] = mat[9];
    outFwd[2] = mat[10];
    return true;
}

void populateSnapshot(prbench::HitboxPoseSnapshot& snap, void* soldier,
                      const float mat16[16], int32_t poseOverride, const float vel[3],
                      const float liveMat16[16] = nullptr, bool hasCam = false,
                      const float liveCamPos[3] = nullptr, const float liveCamFwd[3] = nullptr) {
    std::memset(&snap, 0, sizeof(snap));
    if (!soldier || !mat16) return;
    const auto* sb = static_cast<const uint8_t*>(soldier);
    snap.rootPos[0] = mat16[12];
    snap.rootPos[1] = mat16[13];
    snap.rootPos[2] = mat16[14];
    snap.facingDeg = *reinterpret_cast<const float*>(sb + 0x224);
    snap.pitchDeg = *reinterpret_cast<const float*>(sb + 0x238);
    const int32_t livePose = *reinterpret_cast<const int32_t*>(sb + 0x230);
    snap.pose = (poseOverride >= 0 && poseOverride < 4) ? poseOverride : livePose;
    if (vel) {
        snap.vel[0] = vel[0];
        snap.vel[1] = vel[1];
        snap.vel[2] = vel[2];
    }
    if (hasCam && liveCamPos && liveCamFwd) {
        const float dx = liveMat16 ? (mat16[12] - liveMat16[12]) : 0.0f;
        const float dy = liveMat16 ? (mat16[13] - liveMat16[13]) : 0.0f;
        const float dz = liveMat16 ? (mat16[14] - liveMat16[14]) : 0.0f;
        snap.camValid = 1;
        snap.camPos[0] = liveCamPos[0] + dx;
        snap.camPos[1] = liveCamPos[1] + dy;
        snap.camPos[2] = liveCamPos[2] + dz;
        snap.camFwd[0] = liveCamFwd[0];
        snap.camFwd[1] = liveCamFwd[1];
        snap.camFwd[2] = liveCamFwd[2];
    }

    void* skel = nullptr;
    if (g_fnGetCollisionSkel) {
        skel = g_fnGetCollisionSkel(soldier, snap.pose);
    }
    if (!skel) {
        skel = *reinterpret_cast<void* const*>(sb + 0x290);
    }
    if (skel) {
        snap.capsuleCount = prbench::extractSkeletonCapsules(
            skel, mat16, snap.capsules, prbench::kMaxHitboxCapsules, snap.headCenter);
    }
    snap.valid = 1;
}

bool __fastcall hookSimulateFrame(void* gameServer, void* /*edx*/, float dt) {
    const bool ok = g_origSimulateFrame(gameServer, dt);
    if (!g_shm || !g_exeBase) return ok;

    void* gl = *reinterpret_cast<void* const*>(g_exeBase + kDed_Global_GameLogic);
    if (!gl) return ok;
    auto** glVt = *reinterpret_cast<void***>(gl);
    using FnGetInt = int32_t(__thiscall*)(void*);
    if (reinterpret_cast<FnGetInt>(glVt[0x158 / 4])(gl) != 1) return ok; // GameStatus == Playing

    void* pm = *reinterpret_cast<void* const*>(g_exeBase + kDed_Global_PlayerManager);
    if (!pm) return ok;

    auto** pmVt = *reinterpret_cast<void***>(pm);
    using FnGetList = void*(__thiscall*)(void*);
    void* playerList = reinterpret_cast<FnGetList>(pmVt[0x40 / 4])(pm); // getPlayersSortedByScore
    if (!playerList || !isReadable(playerList, 12)) return ok;

    const uint8_t* head = *reinterpret_cast<const uint8_t* const*>(
        static_cast<const uint8_t*>(playerList) + 0x04);
    if (!head || !isReadable(head, 12)) return ok;

    void* observerPlayer = nullptr;
    void* targetPlayer = nullptr;
    int32_t observerId = -1;
    int32_t targetId = -1;
    void* pid0Player = nullptr;
    void* otherPlayer = nullptr;
    int32_t otherId = -1;

    uint32_t seenCount = 0;
    static uint32_t s_loggedMask = 0;
    const uint8_t* node = *reinterpret_cast<const uint8_t* const*>(head);
    int guard = 0;
    while (node && node != head && guard < 128 && isReadable(node, 12)) {
        void* player = *reinterpret_cast<void* const*>(node + 0x08);
        if (player && isReadable(player, 4)) {
            auto** pvt = *reinterpret_cast<void***>(player);
            using FnGetStr = const void*(__thiscall*)(void*);
            using FnGetId = int32_t(__thiscall*)(void*);
            using FnGetTeam = int32_t(__thiscall*)(void*);
            const std::string name = readVc71String(reinterpret_cast<FnGetStr>(pvt[0x20 / 4])(player));
            const int32_t pid = reinterpret_cast<FnGetId>(pvt[0x50 / 4])(player);
            const int32_t team = reinterpret_cast<FnGetTeam>(pvt[0xE4 / 4])(player);
            ++seenCount;
            const uint32_t bit = 1u << (static_cast<uint32_t>(pid) & 31u);
            if ((s_loggedMask & bit) == 0u) {
                s_loggedMask |= bit;
                logLine("[srv_hitbox] saw player pid=%d team=%d name='%s'", pid, team, name.c_str());
            }
            if (!observerPlayer && name.find(g_observerName) != std::string::npos) {
                observerPlayer = player;
                observerId = pid;
            } else if (!targetPlayer && name.find(g_targetName) != std::string::npos) {
                targetPlayer = player;
                targetId = pid;
            }
            if (pid == 0 && !pid0Player) {
                pid0Player = player;
            } else if (pid != 0 && !otherPlayer) {
                otherPlayer = player;
                otherId = pid;
            }
        }
        node = *reinterpret_cast<const uint8_t* const*>(node);
        ++guard;
    }
    if (!observerPlayer && pid0Player) {
        observerPlayer = pid0Player;
        observerId = 0;
    }
    if (!targetPlayer && otherPlayer && otherPlayer != observerPlayer) {
        targetPlayer = otherPlayer;
        targetId = otherId;
    }
    (void)seenCount;

    const uint32_t srvTick = *reinterpret_cast<const uint32_t*>(g_exeBase + kDed_Global_WorldTickCount);
    const double srvWorldTime = *reinterpret_cast<const double*>(g_exeBase + kDed_Global_WorldTime);
    LARGE_INTEGER qpcNow{};
    QueryPerformanceCounter(&qpcNow);

    uint32_t obsPingMs = 0;
    uint32_t obsInterpMs = 0;
    float obsLatencySec = 0.0f;
    if (observerPlayer) {
        static bool s_loggedLatVars = false;
        if (!s_loggedLatVars) {
            s_loggedLatVars = true;
            const uint8_t enabled = *reinterpret_cast<const uint8_t*>(g_exeBase + 0x43580C);
            const int* pUseWin = *reinterpret_cast<const int* const*>(g_exeBase + 0x499A14);
            const float* pPingFac = *reinterpret_cast<const float* const*>(g_exeBase + 0x499A0C);
            const float* pDefLat = *reinterpret_cast<const float* const*>(g_exeBase + 0x499A00);
            const float* pMaxLat = *reinterpret_cast<const float* const*>(g_exeBase + 0x499A04);
            const float* pDbgLat = *reinterpret_cast<const float* const*>(g_exeBase + 0x499A08);
            logLine("[srv_hitbox] latencyComp vars: enabled=%u useClientWin=%d pingFactor=%.3f default=%.3f max=%.3f debug=%.3f",
                    enabled, pUseWin ? *pUseWin : -1, pPingFac ? *pPingFac : -1.0f,
                    pDefLat ? *pDefLat : -1.0f, pMaxLat ? *pMaxLat : -1.0f, pDbgLat ? *pDbgLat : -1.0f);
        }
        auto** ovt = *reinterpret_cast<void***>(observerPlayer);
        using FnGetU32 = uint32_t(__thiscall*)(void*);
        obsPingMs = reinterpret_cast<FnGetU32>(ovt[0x164 / 4])(observerPlayer);
        obsInterpMs = reinterpret_cast<FnGetU32>(ovt[0x15C / 4])(observerPlayer);
        if (g_fnGetLatency) {
            obsLatencySec = g_fnGetLatency(observerPlayer);
        }
    }

    // Effective rewind relative to serverTick for a shot fired by observer RIGHT NOW:
    // Shot arrives at server at (now + proxyC2sSec) and server rewinds by obsLatencySec,
    // so target is evaluated at (now + proxyC2sSec - obsLatencySec) = now - (obsLatencySec - proxyC2sSec).
    const float proxyC2sSec = (g_shm->proxyActive != 0) ? (g_shm->proxyC2sMs * 0.001f) : 0.0f;
    const float effRewindSec = obsLatencySec - proxyC2sSec;

    prbench::HitboxPoseSnapshot liveSnap{};
    prbench::HitboxPoseSnapshot shotRewindSnap{};
    prbench::HitboxPoseSnapshot rawRewindSnap{};

    if (targetPlayer) {
        auto** tvt = *reinterpret_cast<void***>(targetPlayer);
        using FnBool = bool(__thiscall*)(void*);
        using FnPtr = void*(__thiscall*)(void*);
        const bool alive = reinterpret_cast<FnBool>(tvt[0x68 / 4])(targetPlayer);
        void* veh = reinterpret_cast<FnPtr>(tvt[0x44 / 4])(targetPlayer);
        void* defVeh = reinterpret_cast<FnPtr>(tvt[0xA0 / 4])(targetPlayer);
        if (alive && veh && veh == defVeh && isReadable(veh, 0x2A0)) {
            const auto* sb = static_cast<const uint8_t*>(veh);
            void* parent = *reinterpret_cast<void* const*>(sb + 0x28);
            void* ragdoll = *reinterpret_cast<void* const*>(sb + 0x254);
            void* phys = *reinterpret_cast<void* const*>(sb + 0x44);
            if (!parent && !ragdoll && phys) {
                auto** ovt = *reinterpret_cast<void***>(veh);
                using FnGetMat = const float*(__thiscall*)(void*);
                const float* liveMat = reinterpret_cast<FnGetMat>(ovt[0x80 / 4])(veh);

                auto** pvt = *reinterpret_cast<void***>(phys);
                using FnGetVec3 = const float*(__thiscall*)(void*);
                // IPhysicsNode::getPositionalSpeed is PE vslot +0x5C (verified at PRBF2_w32ded.exe 0x006A225B)
                const float* vel = reinterpret_cast<FnGetVec3>(pvt[0x5C / 4])(phys);

                if (liveMat && vel) {
                    // SoldierPhysicsNode retains -0.486 m/s downward gravity in positionalSpeed.y even
                    // while standing completely still on ground; filter out fake vertical velocity when
                    // actual world Y did not change between ticks so sub-tick overlay never bobs.
                    static bool s_havePrevY = false;
                    static float s_prevLiveY = 0.0f;
                    float cleanVel[3] = {vel[0], vel[1], vel[2]};
                    if (s_havePrevY && std::fabs(liveMat[13] - s_prevLiveY) < 0.0015f) {
                        cleanVel[1] = 0.0f;
                    }
                    s_prevLiveY = liveMat[13];
                    s_havePrevY = true;

                    float liveCamPos[3] = {}, liveCamFwd[3] = {};
                    const bool hasCam = readSoldierCameraWorld(targetPlayer, veh, liveCamPos, liveCamFwd);
                    populateSnapshot(liveSnap, veh, liveMat, -1, cleanVel, liveMat, hasCam, liveCamPos, liveCamFwd);

                    static bool s_loggedAnatomy = false;
                    if (!s_loggedAnatomy && liveSnap.valid && liveSnap.capsuleCount > 0 && hasCam) {
                        s_loggedAnatomy = true;
                        logLine("[srv_hitbox] anatomy: root=(%.3f,%.3f,%.3f) head=(%.3f,%.3f,%.3f) cam=(%.3f,%.3f,%.3f) camFwd=(%.3f,%.3f,%.3f) camMinusHeadY=%.3fm camMinusRootY=%.3fm caps=%u",
                                liveSnap.rootPos[0], liveSnap.rootPos[1], liveSnap.rootPos[2],
                                liveSnap.headCenter[0], liveSnap.headCenter[1], liveSnap.headCenter[2],
                                liveCamPos[0], liveCamPos[1], liveCamPos[2],
                                liveCamFwd[0], liveCamFwd[1], liveCamFwd[2],
                                liveCamPos[1] - liveSnap.headCenter[1],
                                liveCamPos[1] - liveSnap.rootPos[1],
                                liveSnap.capsuleCount);
                        for (uint32_t ci = 0; ci < liveSnap.capsuleCount; ++ci) {
                            const auto& c = liveSnap.capsules[ci];
                            const float lx = c.p1[0] - c.p0[0], ly = c.p1[1] - c.p0[1], lz = c.p1[2] - c.p0[2];
                            const float clen = std::sqrt(lx * lx + ly * ly + lz * lz);
                            const float midY = 0.5f * (c.p0[1] + c.p1[1]);
                            logLine("[srv_hitbox]   cap[%u]: boneIdx=%d matId=%d r=%.3f len=%.3f midY=%.3f (relRootY=%+.3f)",
                                    ci, c.boneIdx, c.matId, c.radius, clen, midY, midY - liveSnap.rootPos[1]);
                        }
                    }

                    using FnGetLatMat = const float*(__thiscall*)(void*, float, int32_t*);
                    auto fnGetLatMat = reinterpret_cast<FnGetLatMat>(pvt[0x144 / 4]);

                    // Raw rewind from current serverTick by full obsLatencySec
                    int32_t rawPose = -1;
                    const float* rawMat = fnGetLatMat(phys, obsLatencySec, &rawPose);
                    if (rawMat) {
                        populateSnapshot(rawRewindSnap, veh, rawMat, rawPose, cleanVel, liveMat, hasCam, liveCamPos, liveCamFwd);
                    }

                    // Shot-now rewind: accounts for C2S travel time until shot reaches server
                    if (effRewindSec > 0.033333335f) {
                        int32_t rwPose = -1;
                        const float* rwMat = fnGetLatMat(phys, effRewindSec, &rwPose);
                        if (rwMat) {
                            populateSnapshot(shotRewindSnap, veh, rwMat, rwPose, cleanVel, liveMat, hasCam, liveCamPos, liveCamFwd);
                        }
                    } else if (effRewindSec >= 0.0f) {
                        // Within 0..1 tick: interpolate between liveMat and 1-tick-older history
                        // (SoldierPhysicsNode returns liveMat when latency <= 0.03333s)
                        int32_t rwPose = -1;
                        const float* olderMat = fnGetLatMat(phys, 0.0334f, &rwPose);
                        float interpMat[16];
                        std::memcpy(interpMat, liveMat, sizeof(interpMat));
                        if (olderMat) {
                            const float alpha = effRewindSec / 0.033333335f;
                            interpMat[12] = liveMat[12] + (olderMat[12] - liveMat[12]) * alpha;
                            interpMat[13] = liveMat[13] + (olderMat[13] - liveMat[13]) * alpha;
                            interpMat[14] = liveMat[14] + (olderMat[14] - liveMat[14]) * alpha;
                        }
                        populateSnapshot(shotRewindSnap, veh, interpMat, -1, cleanVel, liveMat, hasCam, liveCamPos, liveCamFwd);
                    } else {
                        // C2S delay > server lag-comp latency (e.g. >300ms cap or sudden spike):
                        // target will have moved forward by (-effRewindSec) before shot arrives
                        float fwdMat[16];
                        std::memcpy(fwdMat, liveMat, sizeof(fwdMat));
                        const float dtFwd = -effRewindSec;
                        fwdMat[12] += cleanVel[0] * dtFwd;
                        fwdMat[13] += cleanVel[1] * dtFwd;
                        fwdMat[14] += cleanVel[2] * dtFwd;
                        populateSnapshot(shotRewindSnap, veh, fwdMat, -1, cleanVel, liveMat, hasCam, liveCamPos, liveCamFwd);
                    }
                }
            }
        }
    }

    // Publish under lock-free seqlock
    const uint32_t s = g_shm->seq;
    g_shm->seq = s + 1u; // odd = writing
    MemoryBarrier();

    g_shm->serverTick = srvTick;
    g_shm->serverWorldTime = srvWorldTime;
    g_shm->serverQpc = qpcNow.QuadPart;
    g_shm->serverQpcFreq = g_qpcFreq;
    g_shm->observerFound = observerPlayer ? 1u : 0u;
    g_shm->observerPlayerId = observerId;
    g_shm->observerPingMs = obsPingMs;
    g_shm->observerInterpMs = obsInterpMs;
    g_shm->observerLatencySec = obsLatencySec;
    g_shm->observerEffRewindSec = effRewindSec;
    g_shm->targetFound = liveSnap.valid;
    g_shm->targetPlayerId = targetId;
    g_shm->live = liveSnap;
    g_shm->shotRewind = shotRewindSnap;
    g_shm->rawRewind = rawRewindSnap;

    MemoryBarrier();
    g_shm->seq = s + 2u; // even = consistent

    if (g_csvFp && liveSnap.valid) {
        std::fprintf(g_csvFp,
            "%u,%.6f,%lld,%u,%u,%.5f,%.5f,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%d,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f,%d\n",
            srvTick, srvWorldTime, static_cast<long long>(qpcNow.QuadPart),
            obsPingMs, obsInterpMs, obsLatencySec, effRewindSec,
            liveSnap.rootPos[0], liveSnap.rootPos[1], liveSnap.rootPos[2],
            liveSnap.vel[0], liveSnap.vel[1], liveSnap.vel[2], liveSnap.pose,
            shotRewindSnap.rootPos[0], shotRewindSnap.rootPos[1], shotRewindSnap.rootPos[2],
            shotRewindSnap.headCenter[0], shotRewindSnap.headCenter[1], shotRewindSnap.headCenter[2],
            shotRewindSnap.pose);
        if ((++g_tickSamples & 15u) == 0u) {
            std::fflush(g_csvFp);
        }
    }

    return ok;
}

void initServerHitboxHook() {
    const char* shmPath = std::getenv("PRBENCH_HITBOX_SHM");
    if (!shmPath || !shmPath[0]) return;

    if (const char* outEnv = std::getenv("PRBENCH_SRV_OUT_DIR"); outEnv && outEnv[0]) {
        g_logPath = std::string(outEnv) + "\\srv_hitbox.log";
        std::string csvPath = std::string(outEnv) + "\\server_truth.csv";
        g_csvFp = std::fopen(csvPath.c_str(), "wb");
        if (g_csvFp) {
            std::fprintf(g_csvFp,
                "srv_tick,srv_world_time,srv_qpc,obs_ping_ms,obs_interp_ms,obs_latency_sec,eff_rewind_sec,"
                "live_x,live_y,live_z,vel_x,vel_y,vel_z,live_pose,"
                "rw_x,rw_y,rw_z,rw_head_x,rw_head_y,rw_head_z,rw_pose\n");
        }
    }
    if (const char* s = std::getenv("PRBENCH_OBSERVER_NAME"); s && s[0]) g_observerName = s;
    if (const char* s = std::getenv("PRBENCH_ACTOR_NAME"); s && s[0]) g_targetName = s;

    LARGE_INTEGER fq{};
    QueryPerformanceFrequency(&fq);
    g_qpcFreq = fq.QuadPart > 0 ? fq.QuadPart : 1;

    g_shmFile = CreateFileA(shmPath, GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_shmFile != INVALID_HANDLE_VALUE) {
        const DWORD sz = static_cast<DWORD>(sizeof(prbench::ServerHitboxShm));
        SetFilePointer(g_shmFile, sz, nullptr, FILE_BEGIN);
        SetEndOfFile(g_shmFile);
        g_shmMap = CreateFileMappingA(g_shmFile, nullptr, PAGE_READWRITE, 0, sz, nullptr);
        if (g_shmMap) {
            g_shm = static_cast<prbench::ServerHitboxShm*>(
                MapViewOfFile(g_shmMap, FILE_MAP_ALL_ACCESS, 0, 0, sz));
            if (g_shm) {
                g_shm->magic = prbench::kHitboxShmMagic;
                g_shm->version = prbench::kHitboxShmVersion;
                g_shm->seq = 0;
            }
        }
    }

    g_exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    g_fnGetLatency = reinterpret_cast<FnGetLatency>(g_exeBase + kDed_Fn_GetLatency);
    g_fnGetCollisionSkel = reinterpret_cast<FnGetCollisionSkel>(g_exeBase + kDed_Fn_GetCollisionSkel);

    static const uint8_t kSimExpected[9] = {0x55, 0x8B, 0xEC, 0x53, 0x56, 0x8B, 0x75, 0x08, 0x57};
    void* simTarget = reinterpret_cast<void*>(g_exeBase + kDed_Fn_SimulateFrame);
    g_origSimulateFrame = reinterpret_cast<FnSimulateFrame>(
        installPrologueDetour(simTarget, reinterpret_cast<const void*>(&hookSimulateFrame),
                              kSimExpected, sizeof(kSimExpected)));

    logLine("[srv_hitbox] init base=%p shm=%p (%s) hook=%s obs=%s actor=%s",
            reinterpret_cast<void*>(g_exeBase), static_cast<void*>(g_shm), shmPath,
            g_origSimulateFrame ? "APPLIED" : "FAILED",
            g_observerName.c_str(), g_targetName.c_str());
}

void loadRealDbgHelp() {
    if (g_realDbgHelp) return;
    char sysDir[MAX_PATH] = {};
    if (GetSystemDirectoryA(sysDir, MAX_PATH) > 0) {
        std::string p = std::string(sysDir) + "\\dbghelp.dll";
        g_realDbgHelp = LoadLibraryA(p.c_str());
    }
    if (g_realDbgHelp) {
        g_origMiniDump = reinterpret_cast<FnMiniDumpWriteDump>(
            reinterpret_cast<void*>(GetProcAddress(g_realDbgHelp, "MiniDumpWriteDump")));
    }
}

} // namespace

extern "C" BOOL WINAPI MiniDumpWriteDump(HANDLE hProcess, DWORD ProcessId, HANDLE hFile,
                                         uint32_t DumpType, void* ExceptionParam,
                                         void* UserStreamParam, void* CallbackParam) {
    loadRealDbgHelp();
    if (g_origMiniDump) {
        return g_origMiniDump(hProcess, ProcessId, hFile, DumpType,
                              ExceptionParam, UserStreamParam, CallbackParam);
    }
    return FALSE;
}

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID /*lpvReserved*/) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
        initServerHitboxHook();
    } else if (fdwReason == DLL_PROCESS_DETACH) {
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
    return TRUE;
}
