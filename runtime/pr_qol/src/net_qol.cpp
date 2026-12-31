#include "net_qol.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "pr_offsets.h"

namespace prqol {

namespace {

// Minimal Winsock & qWave constants/types so pr_qol.dll stays free of extra static imports
constexpr int kSolSocket = 0xFFFF;
constexpr int kSoSndBuf = 0x1001;
constexpr int kSoRcvBuf = 0x1002;
constexpr int kIpProtoIp = 0;
constexpr int kIpTos = 3;
constexpr int kDscpAf41Tos = 0x88; // DSCP AF41 (WMM AC_VI without strict EF throttling)
constexpr DWORD kSioUdpConnReset = 0x9800000Cu; // _WSAIOW(IOC_VENDOR, 12)
constexpr DWORD kSioUdpNetReset = 0x9800000Fu;  // _WSAIOW(IOC_VENDOR, 15)
constexpr uintptr_t kInvalidSocket = ~uintptr_t(0);

// qWave (qwave.dll) ABI definitions (Win Vista+)
struct QosVersion {
    USHORT majorVersion;
    USHORT minorVersion;
};
constexpr DWORD kQosTrafficTypeAudioVideo = 3; // DSCP 40 / WMM AC_VI (recommended for real-time games)
constexpr DWORD kQosNonAdaptiveFlow = 2;

using FnSetSockOpt = int(WINAPI*)(uintptr_t s, int level, int optname, const char* optval, int optlen);
using FnGetSockOpt = int(WINAPI*)(uintptr_t s, int level, int optname, char* optval, int* optlen);
using FnWsaIoctl = int(WINAPI*)(uintptr_t s, DWORD code, void* inBuf, DWORD inLen,
                                void* outBuf, DWORD outLen, DWORD* bytesRet,
                                void* overlapped, void* completion);
using FnQosCreateHandle = BOOL(WINAPI*)(const QosVersion* version, PHANDLE qosHandle);
using FnQosCloseHandle = BOOL(WINAPI*)(HANDLE qosHandle);
using FnQosAddSocketToFlow = BOOL(WINAPI*)(HANDLE qosHandle, uintptr_t socket, const void* destAddr,
                                           DWORD trafficType, DWORD flags, ULONG* flowId);
using FnQosRemoveSocketFromFlow = BOOL(WINAPI*)(HANDLE qosHandle, uintptr_t socket, ULONG flowId, DWORD flags);

struct QosFlowEntry {
    uintptr_t sock = 0;
    ULONG flowId = 0;
};

uintptr_t g_exeBase = 0;
QolConfig g_cfg{};
LogFn g_logFn = nullptr;

using FnSetConnectionType = void(__thiscall*)(void* thisPtr, int connType);
using FnUdpSocketCreate = bool(__thiscall*)(void* thisPtr, bool blocking);
using FnUdpSocketConnect = bool(__thiscall*)(void* thisPtr, const void* peerAddr, bool blocking);
using FnSoldierSetPredState = void(__thiscall*)(void* thisPtr, void* soldier,
                                                const void* update1, const void* update2, float fraction);
using FnSoldierPredict = void(__thiscall*)(void* netObjThis, float now);
using FnSoldierPredictSetTrans = void(__fastcall*)(void* soldier, const float* mat16);
using FnSoldierVoid = void(__thiscall*)(void* soldier);
using FnRotBundlePredict = void(__thiscall*)(void* netObjThis, float now);
using FnRotBundleSetState = void(__thiscall*)(void* bundle);
using FnSimpleObjPredict = void(__thiscall*)(void* netObjThis, float now);
using FnProjPredict = void(__thiscall*)(void* netObjThis, float now);
using FnSetSleepinessRec = void(__fastcall*)(void* obj, int sleepiness);
using FnQuatToMat = void(__thiscall*)(const void* quat, float* mat16);
using FnPhysNodeIsMobile = bool(__thiscall*)(void* node);
using FnPhysNodeGetInt = int(__thiscall*)(void* node);
using FnPhysNodeVoid = void(__thiscall*)(void* node);
using FnPhysNodeSetVec3 = void(__thiscall*)(void* node, const float* vec3);
using FnObjSetTransform = void(__thiscall*)(void* obj, const float* mat16);
using FnRecoilPostFire = void(__thiscall*)(void* recoilFace, void* event);
using FnRecoilGetRecoil = float(__thiscall*)(void* recoilBase, float recoil);
using FnHandleCtrlObjState = bool(__thiscall*)(void* gameClientIface, void* stream,
                                               uint32_t networkableId, int ackIndex,
                                               uint32_t serverTick, float deltaTime);
using FnGhostReadCtrlState = bool(__thiscall*)(void* ghostMgr, void* stream);
using FnFiPushEntryNet = void(__thiscall*)(void* entriesVec, const void* entry);
using FnGameClientStepWorld = bool(__thiscall*)(void* gameClient, float dt);
using FnDeviationPostFire = void(__thiscall*)(void* devCompIface, void* event);
using FnPerformMobileCollUpdate = void(__fastcall*)(void* obj, uint8_t includeControlObjects, float dt);
using FnSoldierInternalImpulseOn = void(__thiscall*)(void* resp, const float* speed, const float* normal,
                                                     float depth, int ownMat, int otherMat, uint32_t isFirstPoint);
using FnCheckSoldierVsSoldier = void(__fastcall*)(void* first, void* second, float dt, float scale);

FnSetConnectionType g_origSetConnType = nullptr;
FnUdpSocketCreate g_origUdpCreate = nullptr;
FnUdpSocketConnect g_origUdpConnect = nullptr;
FnSoldierSetPredState g_origSoldierSetPred = nullptr;
FnSoldierPredict g_origSoldierPredict = nullptr;
FnSoldierPredictSetTrans g_fnSoldierPredictSetTrans = nullptr;
FnSoldierVoid g_fnSoldierUpdateTrans = nullptr;
FnSoldierVoid g_fnSoldierUpdateCam = nullptr;
FnRotBundlePredict g_origRotBundlePredict = nullptr;
FnRotBundleSetState g_fnRotBundleSetState = nullptr;
FnSimpleObjPredict g_origSimpleObjPredict = nullptr;
FnProjPredict g_origProjPredict = nullptr;
FnSetSleepinessRec g_fnSetSleepinessRec = nullptr;
FnQuatToMat g_fnQuatToMat = nullptr;
FnRecoilPostFire g_origRecoilPostFire = nullptr;
FnRecoilGetRecoil g_origRecoilGetRecoil = nullptr;
FnHandleCtrlObjState g_origHandleCtrlObjState = nullptr;
FnGhostReadCtrlState g_origGhostReadCtrlState = nullptr;
FnGameClientStepWorld g_origStepWorld = nullptr;
FnDeviationPostFire g_origDeviationPostFire = nullptr;
FnPerformMobileCollUpdate g_fnPerformMobileCollUpdate = nullptr;
FnSoldierInternalImpulseOn g_fnSoldierInternalImpulseOn = nullptr;
FnCheckSoldierVsSoldier g_origCheckSoldierVsSoldier = nullptr;

FnSetSockOpt g_fnSetSockOpt = nullptr;
FnGetSockOpt g_fnGetSockOpt = nullptr;
FnWsaIoctl g_fnWsaIoctl = nullptr;
INIT_ONCE g_winsockInitOnce = INIT_ONCE_STATIC_INIT;

SRWLOCK g_qosLock = SRWLOCK_INIT;
bool g_qosInitAttempted = false;
bool g_qosShutDown = false;
HMODULE g_qwaveMod = nullptr;
HANDLE g_qosHandle = nullptr;
FnQosCreateHandle g_fnQosCreateHandle = nullptr;
FnQosCloseHandle g_fnQosCloseHandle = nullptr;
FnQosAddSocketToFlow g_fnQosAddSocketToFlow = nullptr;
FnQosRemoveSocketFromFlow g_fnQosRemoveSocketFromFlow = nullptr;
constexpr size_t kMaxQosFlows = 16;
QosFlowEntry g_qosFlowsTable[kMaxQosFlows] = {};
size_t g_qosEvictCursor = 0;

std::atomic<uint32_t> g_setConnCalls{0};
std::atomic<int> g_lastAppliedType{-1};
std::atomic<uint32_t> g_lastAppliedInterp{0};
std::atomic<uint32_t> g_lastAppliedExtrap{0};
std::atomic<uint32_t> g_tunedSockets{0};
std::atomic<uint32_t> g_qosFlows{0};
std::atomic<uint32_t> g_qosFailures{0};
std::atomic<uint32_t> g_tosTaggedSockets{0};
std::atomic<uint64_t> g_remoteSoldierInterps{0};
std::atomic<uint64_t> g_remoteSoldierSeamWraps{0};
std::atomic<uint64_t> g_remoteSoldierExtraps{0};
std::atomic<uint64_t> g_remoteSoldierSinkClamps{0};
std::atomic<uint64_t> g_remoteSoldierUnderflows{0};
std::atomic<uint64_t> g_remoteSoldierYawClamps{0};
std::atomic<uint64_t> g_remoteSoldierHermiteInterps{0};
std::atomic<uint64_t> g_remoteSoldierDampedExtraps{0};
std::atomic<uint64_t> g_remoteSoldierSmoothSettles{0};
std::atomic<uint64_t> g_remoteSoldierErrSmooths{0};
std::atomic<uint32_t> g_adaptiveInterpLastMs{0};

// ---------------------------------------------------------------------------
// Enhanced Remote Infantry Predictor (32-slot side-table ring, Clamped Cubic
// Hermite interpolation, Kinematic damped extrapolation, smooth anti-snap
// settle, and optional Mode 2 Adaptive Matched Interp Window controller)
// ---------------------------------------------------------------------------
constexpr size_t kSoldierExtRingSize = 32;
constexpr size_t kSoldierExtTrackSlots = 128;

struct SoldierUpdateSnapshot {
    uint8_t raw[0xA0];
    double recvWallMs = 0.0;

    float timeMs() const { return *reinterpret_cast<const float*>(raw + 0x00); }
    const float* pos() const { return reinterpret_cast<const float*>(raw + 0x08); }
    const float* vel() const { return reinterpret_cast<const float*>(raw + 0x14); }
    const float* accel() const { return reinterpret_cast<const float*>(raw + 0x20); }
    float facing() const { return *reinterpret_cast<const float*>(raw + 0x44); }
    float lookLR() const { return *reinterpret_cast<const float*>(raw + 0x48); }
    float lookUD() const { return *reinterpret_cast<const float*>(raw + 0x50); }
    int32_t pose() const { return *reinterpret_cast<const int32_t*>(raw + 0x54); }
    int32_t reqPose() const { return *reinterpret_cast<const int32_t*>(raw + 0x58); }
    uint8_t grounded() const { return raw[0x98]; }
};

struct SoldierExtTrack {
    void* netObjThis = nullptr;
    void* soldier = nullptr;
    uint32_t lastUseSeq = 0;

    SoldierUpdateSnapshot ring[kSoldierExtRingSize] = {};
    uint32_t count = 0;
    uint32_t head = 0; // index of newest snapshot when count > 0
    float newestTimeMs = -1e9f;
    double lastRecvWallMs = 0.0;

    // Visual-only discontinuity smoothing & post-extrap settle state
    bool hasPrevOut = false;
    float prevOutPos[3] = {0.0f, 0.0f, 0.0f};
    float prevPredTimeMs = 0.0f;
    float errOffset[3] = {0.0f, 0.0f, 0.0f};
    bool hasExtrapAnchor = false;
    float extrapAnchorPos[3] = {0.0f, 0.0f, 0.0f};
    float extrapSettleStartMs = 0.0f;
};

SoldierExtTrack g_soldierExtTracks[kSoldierExtTrackSlots] = {};
uint32_t g_soldierExtSeq = 0;

// Adaptive interp controller state (Mode 2, main-thread only)
bool g_savedAutoPingValid = false;
uint8_t g_savedAutoPingVal = 1;
double g_qpcFreqMs = 0.0;
uint32_t g_adaptLastTick = 0;
double g_adaptNeedEnvMs = 120.0;
double g_adaptJitterMs = 0.0;
double g_adaptLastArrivalWallMs = 0.0;
float g_adaptLastArrivalSrvMs = -1e9f;
double g_adaptInterpFloatMs = 100.0;
bool g_adaptInitialized = false;

double nowWallMs() {
    if (g_qpcFreqMs <= 0.0) {
        LARGE_INTEGER fq{};
        QueryPerformanceFrequency(&fq);
        g_qpcFreqMs = (fq.QuadPart > 0) ? (static_cast<double>(fq.QuadPart) / 1000.0) : 1.0;
    }
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return static_cast<double>(c.QuadPart) / g_qpcFreqMs;
}

void resetSoldierExtTrack(SoldierExtTrack& tr, void* netObj, void* soldier) {
    tr.netObjThis = netObj;
    tr.soldier = soldier;
    tr.count = 0;
    tr.head = 0;
    tr.newestTimeMs = -1e9f;
    tr.lastRecvWallMs = 0.0;
    tr.hasPrevOut = false;
    tr.errOffset[0] = tr.errOffset[1] = tr.errOffset[2] = 0.0f;
    tr.hasExtrapAnchor = false;
}

SoldierExtTrack* findOrAllocSoldierExtTrack(void* netObjThis, void* soldier) {
    ++g_soldierExtSeq;
    SoldierExtTrack* freeSlot = nullptr;
    SoldierExtTrack* oldest = &g_soldierExtTracks[0];
    for (auto& tr : g_soldierExtTracks) {
        if (tr.netObjThis == netObjThis) {
            if (tr.soldier != soldier) {
                resetSoldierExtTrack(tr, netObjThis, soldier);
            }
            tr.lastUseSeq = g_soldierExtSeq;
            return &tr;
        }
        if (!tr.netObjThis && !freeSlot) {
            freeSlot = &tr;
        }
        if (tr.lastUseSeq < oldest->lastUseSeq) {
            oldest = &tr;
        }
    }
    SoldierExtTrack* chosen = freeSlot ? freeSlot : oldest;
    resetSoldierExtTrack(*chosen, netObjThis, soldier);
    chosen->lastUseSeq = g_soldierExtSeq;
    return chosen;
}

void pushSoldierExtSnapshot(SoldierExtTrack& tr, const uint8_t* recRaw, double wallMs) {
    const float t = *reinterpret_cast<const float*>(recRaw + 0x00);
    if (!std::isfinite(t)) return;
    // Detect round/map reset (timestamps jump far backwards)
    if (tr.count > 0 && t < tr.newestTimeMs - 500.0f) {
        resetSoldierExtTrack(tr, tr.netObjThis, tr.soldier);
    }
    if (tr.count > 0 && t <= tr.newestTimeMs + 0.01f) {
        return; // Already ingested
    }
    const uint32_t nextIdx = (tr.count == 0) ? 0u : ((tr.head + 1u) % kSoldierExtRingSize);
    std::memcpy(tr.ring[nextIdx].raw, recRaw, 0xA0u);
    tr.ring[nextIdx].recvWallMs = wallMs;
    tr.head = nextIdx;
    if (tr.count < kSoldierExtRingSize) {
        ++tr.count;
    }
    tr.newestTimeMs = t;
    tr.lastRecvWallMs = wallMs;
}

const SoldierUpdateSnapshot& extRingAtOffset(const SoldierExtTrack& tr, uint32_t ageFromHead) {
    // ageFromHead = 0 -> newest (head), 1 -> previous, ..., count-1 -> oldest
    const uint32_t idx = (tr.head + kSoldierExtRingSize - (ageFromHead % kSoldierExtRingSize)) % kSoldierExtRingSize;
    return tr.ring[idx];
}

void updateAdaptiveInterpController(uint8_t* netMgr, float worldNowMs, float newestSrvMs,
                                    double arrivalWallMs, bool freshArrival) {
    if (!netMgr || !g_exeBase || !std::isfinite(worldNowMs) || !std::isfinite(newestSrvMs)) return;

    const uint32_t curTick = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_WorldPrefTickCount);

    // Update RFC 3550 interarrival jitter on fresh snapshot arrivals
    if (freshArrival) {
        if (g_adaptLastArrivalWallMs > 0.0 && newestSrvMs > g_adaptLastArrivalSrvMs &&
            (newestSrvMs - g_adaptLastArrivalSrvMs) < 1000.0f) {
            const double transitDiff = std::fabs(
                (arrivalWallMs - g_adaptLastArrivalWallMs) -
                static_cast<double>(newestSrvMs - g_adaptLastArrivalSrvMs));
            if (std::isfinite(transitDiff) && transitDiff < 500.0) {
                g_adaptJitterMs += (transitDiff - g_adaptJitterMs) * (1.0 / 16.0);
            }
        }
        g_adaptLastArrivalWallMs = arrivalWallMs;
        g_adaptLastArrivalSrvMs = newestSrvMs;

        const double gapRaw = static_cast<double>(worldNowMs) - static_cast<double>(newestSrvMs);
        if (std::isfinite(gapRaw) && gapRaw >= 0.0 && gapRaw < 600.0) {
            if (!g_adaptInitialized) {
                g_adaptNeedEnvMs = gapRaw;
            } else if (gapRaw > g_adaptNeedEnvMs) {
                g_adaptNeedEnvMs += (gapRaw - g_adaptNeedEnvMs) * 0.25; // fast attack
            } else {
                g_adaptNeedEnvMs += (gapRaw - g_adaptNeedEnvMs) * 0.012; // slow decay
            }
        }
    }

    // Run slew-rate step once per 30 Hz sim tick
    if (curTick == g_adaptLastTick) return;
    if (curTick + 30u < g_adaptLastTick) {
        // Round / map restart
        g_adaptInitialized = false;
        g_adaptJitterMs = 0.0;
        g_adaptLastArrivalWallMs = 0.0;
        g_adaptLastArrivalSrvMs = -1e9f;
    }
    g_adaptLastTick = curTick;

    // Read ClientConnection::m_pingValue (seconds) so adaptive window pre-converges
    // even while remote infantry are stationary / silent behind cover.
    double rttFloorMs = 100.0;
    uint8_t* gc = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_GameClient);
    if (gc && isReadable(gc + proffsets::exe::kGameClient_ConnectionOff, 4)) {
        uint8_t* conn = *reinterpret_cast<uint8_t**>(gc + proffsets::exe::kGameClient_ConnectionOff);
        if (conn && isReadable(conn + proffsets::exe::kClientConn_PingValueOff, 8)) {
            const double pingSec = *reinterpret_cast<const double*>(conn + proffsets::exe::kClientConn_PingValueOff);
            if (std::isfinite(pingSec) && pingSec >= 0.015 && pingSec < 1.0) {
                // RTT + ~3.9 ticks (ActionBuffer lead + 20Hz ghost cadence + 20ms rewind-parity offset)
                rttFloorMs = pingSec * 1000.0 + 130.0;
            }
        }
    }

    auto* pInterp = reinterpret_cast<uint32_t*>(netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
    auto* pExtrap = reinterpret_cast<uint32_t*>(netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff);
    if (!g_adaptInitialized) {
        g_adaptInterpFloatMs = static_cast<double>(std::clamp(*pInterp, 100u, 420u));
        g_adaptInitialized = true;
    }

    // Account for +20ms rewind-parity offset so predictTime remains cleanly inside the 32-slot ring
    const double jitterMargin = std::clamp(45.0 + 1.5 * g_adaptJitterMs, 45.0, 105.0);
    const double baseNeed = std::max(g_adaptNeedEnvMs + jitterMargin, rttFloorMs + 1.2 * g_adaptJitterMs);
    const double maxMs = static_cast<double>(std::clamp(g_cfg.infantryInterpMaxMs, 100, 420));
    const double desiredMs = std::clamp(baseNeed, 100.0, maxMs);

    const double diff = desiredMs - g_adaptInterpFloatMs;
    // Hysteresis deadband (+-15ms): keep interpMs rock-solid during gunfights so server
    // m_playerInterpolationTime never lags behind a continuously ramping client window.
    if (std::fabs(diff) > 15.0) {
        const double maxStep = (std::fabs(diff) > 40.0) ? 8.0 : 1.0;
        const double delta = std::clamp(diff, -maxStep, maxStep);
        g_adaptInterpFloatMs = std::clamp(g_adaptInterpFloatMs + delta, 100.0, maxMs);
    }

    const uint32_t appliedInterp = static_cast<uint32_t>(std::lround(g_adaptInterpFloatMs));
    const uint32_t appliedExtrap = std::max<uint32_t>(appliedInterp, 300u);
    *pInterp = appliedInterp;
    *pExtrap = appliedExtrap;
    g_adaptiveInterpLastMs.store(appliedInterp, std::memory_order_relaxed);
}
std::atomic<uint64_t> g_remoteTurretInterps{0};
std::atomic<uint64_t> g_remoteTurretExtraps{0};
std::atomic<uint64_t> g_remoteTurretSeamWraps{0};
std::atomic<uint64_t> g_vehicleInterps{0};
std::atomic<uint64_t> g_vehicleHermiteInterps{0};
std::atomic<uint64_t> g_vehicleExtraps{0};
std::atomic<uint64_t> g_vehicleRotExtraps{0};
std::atomic<uint64_t> g_vehicleUnderflows{0};
std::atomic<uint64_t> g_vehicleVelClamps{0};
std::atomic<uint64_t> g_vehicleSettles{0};
std::atomic<uint64_t> g_vehicleErrSmooths{0};
std::atomic<uint64_t> g_projUnderflows{0};
std::atomic<uint64_t> g_projVelClamps{0};
std::atomic<uint64_t> g_recoilShotsRecorded{0};
std::atomic<uint64_t> g_recoilTickRemaps{0};
std::atomic<uint64_t> g_recoilCacheSyncs{0};
std::atomic<uint64_t> g_recoilVanillaOverrides{0};
std::atomic<uint64_t> g_recoilSnapsSmoothed{0};
std::atomic<uint64_t> g_recoilSmoothFrames{0};
std::atomic<uint32_t> g_recoilMaxSnapMdeg{0};
std::atomic<uint64_t> g_posSnapsSmoothed{0};
std::atomic<uint64_t> g_posVehSnapsSmoothed{0};
std::atomic<uint64_t> g_posSmoothFrames{0};
std::atomic<uint32_t> g_posMaxSnapMm{0};
std::atomic<uint64_t> g_remoteDevSoldierTicks{0};
std::atomic<uint64_t> g_remoteDevVehicleTicks{0};
std::atomic<uint64_t> g_remoteDevShots{0};
std::atomic<uint64_t> g_remoteDevSpreadShots{0};
std::atomic<uint32_t> g_remoteDevShotSeq{0};
std::atomic<uint64_t> g_replayPrevTransUpdates{0};
std::atomic<uint64_t> g_soldierCollSkipRemotePush{0};
std::atomic<uint64_t> g_soldierCollAlignedChecks{0};
std::atomic<uint64_t> g_soldierCollAlignedHits{0};

// ---------------------------------------------------------------------------
// Opt-in client-side remote weapon deviation prediction (remote_weapon_deviation)
// ---------------------------------------------------------------------------
// Exact 0x118-byte PE io::PlayerInput layout (4-byte aligned via lo/hi mappingFlags
// so Clang/MinGW and MSVC 7.1 pass identical 0x118-byte stack frames to __thiscall
// IWeaponObject::updateDeviation (+0xC0, ret 0x11C)).
struct RemotePlayerInput {
    float inputs[64];
    uint32_t mappingFlagsLo;
    uint32_t mappingFlagsHi;
    uint32_t dword0;
    uint32_t dword1;
    uint32_t flag;
    uint32_t pad;
};
static_assert(sizeof(RemotePlayerInput) == 0x118, "RemotePlayerInput must match 0x118-byte io::PlayerInput");
static_assert(alignof(RemotePlayerInput) == 4, "RemotePlayerInput must remain 4-byte aligned for i386 MSVC ABI");

struct RemoteSoldierDevTrack {
    void* soldier = nullptr;
    uint32_t lastTick = 0;
    float prevYaw = 0.0f;
    float prevPitch = 0.0f;
    int32_t prevPose = 0;
    int32_t prevReqPose = 0;
    uint8_t prevGrounded = 1;
};

constexpr size_t kRemoteDevTrackSlots = 256;
RemoteSoldierDevTrack g_remoteSoldierDevTrack[kRemoteDevTrackSlots] = {};

// ---------------------------------------------------------------------------
// Layer 1: inputIndex-keyed recoil replay alignment (SoldierBasedRecoilComp + rhooks.dll)
// Layer 2: render-only exponential decay on server aim reconciliation snaps
// ---------------------------------------------------------------------------
struct RecoilShotRecord {
    bool valid = false;
    int32_t fireInputIndex = -1;
    float pitchRecoil = 0.0f;
    float yawRecoil = 0.0f;
    bool serverTickLocked = false;
    uint32_t lockedServerTick = 0;
};

void* g_recoilTrackedComp = nullptr; // IWeaponRecoilComp* (SoldierBasedRecoilComp + 0x10)
RecoilShotRecord g_recoilShots[10] = {};
bool g_inRecoilReplay = false;

bool g_rhooksCacheChecked = false;
float* g_rhooksPitchCache = nullptr; // 32 floats indexed by (tick & 31)
float* g_rhooksYawCache = nullptr;   // 32 floats indexed by (tick & 31)

// Layer 2 visual-only reconciliation error state (main-thread only)
float g_visErrPitch = 0.0f;
float g_visErrYaw = 0.0f;
void* g_visLastSoldier = nullptr;
int64_t g_visLastQpc = 0;
int64_t g_visQpcFreq = 0;
int64_t g_lastRecoilShotQpc = 0;
void* g_lastRecoilShotSoldier = nullptr;

// Layer 2 visual-only 1P positional reconciliation error state (infantry & driven vehicles)
float g_visPosErr[3] = {0.0f, 0.0f, 0.0f};
void* g_visPosLastObj = nullptr;
bool g_visPosLastIsVeh = false;
int64_t g_visPosLastQpc = 0;

BOOL CALLBACK resolveWinsockOnceCb(PINIT_ONCE, PVOID, PVOID*) {
    HMODULE ws2 = GetModuleHandleA("ws2_32.dll");
    if (!ws2) ws2 = LoadLibraryA("ws2_32.dll");
    if (ws2) {
        g_fnSetSockOpt = reinterpret_cast<FnSetSockOpt>(
            reinterpret_cast<void*>(GetProcAddress(ws2, "setsockopt")));
        g_fnGetSockOpt = reinterpret_cast<FnGetSockOpt>(
            reinterpret_cast<void*>(GetProcAddress(ws2, "getsockopt")));
        g_fnWsaIoctl = reinterpret_cast<FnWsaIoctl>(
            reinterpret_cast<void*>(GetProcAddress(ws2, "WSAIoctl")));
    }
    if (!g_fnSetSockOpt) {
        HMODULE ws1 = GetModuleHandleA("wsock32.dll");
        if (ws1) {
            g_fnSetSockOpt = reinterpret_cast<FnSetSockOpt>(
                reinterpret_cast<void*>(GetProcAddress(ws1, "setsockopt")));
            g_fnGetSockOpt = reinterpret_cast<FnGetSockOpt>(
                reinterpret_cast<void*>(GetProcAddress(ws1, "getsockopt")));
        }
    }
    return TRUE;
}

void resolveWinsockFns() {
    InitOnceExecuteOnce(&g_winsockInitOnce, resolveWinsockOnceCb, nullptr, nullptr);
}

void __fastcall hookSetConnectionType(void* thisPtr, void* /*edx*/, int connType) {
    uint8_t* netMgr = nullptr;
    bool havePrevInterp = false;
    uint32_t prevInterp = 0;
    bool havePrevExtrap = false;
    uint32_t prevExtrap = 0;
    if (g_exeBase) {
        netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
        if (netMgr && isReadable(netMgr + proffsets::exe::kNetMgr_InterpTimeOff, 8)) {
            uint32_t curInterp = *reinterpret_cast<uint32_t*>(netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
            if (curInterp >= 50 && curInterp <= 420) {
                prevInterp = curInterp;
                havePrevInterp = true;
            }
            uint32_t curExtrap = *reinterpret_cast<uint32_t*>(netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff);
            if (curExtrap >= 50 && curExtrap <= 1200) {
                prevExtrap = curExtrap;
                havePrevExtrap = true;
            }
        }
    }

    int effectiveType = connType;
    if (g_cfg.forceLanRate && effectiveType >= 0 && effectiveType < 5) {
        effectiveType = 5; // Tier 5 (T1/LAN: 30Hz send, 20Hz recv, 640B cap)
    }

    g_origSetConnType(thisPtr, effectiveType);

    // Re-read NetworkManager* in case it was initialized during connection setup
    if (g_exeBase) {
        netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
    }
    uint32_t appliedInterp = 0;
    uint32_t appliedExtrap = 0;
    if (netMgr && isReadable(netMgr + proffsets::exe::kNetMgr_InterpTimeOff, 8)) {
        auto* pInterp = reinterpret_cast<uint32_t*>(netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
        auto* pExtrap = reinterpret_cast<uint32_t*>(netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff);

        // When infantry_interp_mode == 2 (adaptive pure-interp), defer interp/extrap timing
        // to the adaptive controller instead of clobbering it back to a static value.
        if (g_cfg.fixRemoteSoldierInterp && g_cfg.infantryInterpMode == 2) {
            appliedInterp = *pInterp;
            appliedExtrap = *pExtrap;
        } else {
            // Both visual interpolation and server-reported m_playerInterpolationTime read
            // NetworkManager::m_interpolationTime (+0x50), keeping client & server strictly matched.
            if (g_cfg.interpMs > 0) {
                appliedInterp = static_cast<uint32_t>(std::clamp(g_cfg.interpMs, 50, 420));
                *pInterp = appliedInterp;
            } else if (havePrevInterp) {
                appliedInterp = prevInterp;
                *pInterp = appliedInterp;
            } else {
                appliedInterp = *pInterp;
            }

            if (g_cfg.extrapMs > 0) {
                appliedExtrap = static_cast<uint32_t>(std::clamp(g_cfg.extrapMs, 50, 1200));
                *pExtrap = appliedExtrap;
            } else if (havePrevExtrap) {
                appliedExtrap = prevExtrap;
                *pExtrap = appliedExtrap;
            } else {
                appliedExtrap = *pExtrap;
            }
        }

        g_lastAppliedInterp.store(appliedInterp, std::memory_order_relaxed);
        g_lastAppliedExtrap.store(appliedExtrap, std::memory_order_relaxed);
    }

    g_lastAppliedType.store(effectiveType, std::memory_order_relaxed);
    uint32_t n = g_setConnCalls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (g_logFn && n <= 8) {
        g_logFn("net_interp: setConnectionType(%d -> %d) interp=%ums extrap=%ums",
                connType, effectiveType, appliedInterp, appliedExtrap);
    }
}

// UDPSocket::create (0x006AD0C0): raise kernel UDP buffers (512KB recv / 256KB send) and
// disable SIO_UDP_CONNRESET & SIO_UDP_NETRESET to prevent spurious receive-loop aborts on
// ICMP Port Unreachable / TTL-expired / net-unreachable packets.
bool __fastcall hookUdpSocketCreate(void* thisPtr, void* /*edx*/, bool blocking) {
    const bool ok = g_origUdpCreate(thisPtr, blocking);
    if (!ok || !thisPtr) return ok;

    const uintptr_t sock = *reinterpret_cast<const uintptr_t*>(static_cast<const uint8_t*>(thisPtr) + 0x04);
    if (sock != kInvalidSocket && sock != 0) {
        resolveWinsockFns();
        int rcvApplied = -1;
        int sndApplied = -1;
        int rcvRc = -1;
        int sndRc = -1;
        if (g_fnSetSockOpt) {
            const int rcvBuf = 524288; // 512 KB
            const int sndBuf = 262144; // 256 KB
            rcvRc = g_fnSetSockOpt(sock, kSolSocket, kSoRcvBuf,
                                   reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));
            sndRc = g_fnSetSockOpt(sock, kSolSocket, kSoSndBuf,
                                   reinterpret_cast<const char*>(&sndBuf), sizeof(sndBuf));
        }
        if (g_fnGetSockOpt) {
            int optLen = sizeof(rcvApplied);
            if (g_fnGetSockOpt(sock, kSolSocket, kSoRcvBuf,
                               reinterpret_cast<char*>(&rcvApplied), &optLen) != 0) {
                rcvApplied = -1;
            }
            optLen = sizeof(sndApplied);
            if (g_fnGetSockOpt(sock, kSolSocket, kSoSndBuf,
                               reinterpret_cast<char*>(&sndApplied), &optLen) != 0) {
                sndApplied = -1;
            }
        }
        int connResetRc = -1;
        int netResetRc = -1;
        if (g_fnWsaIoctl) {
            BOOL newBehavior = FALSE;
            DWORD bytesReturned = 0;
            connResetRc = g_fnWsaIoctl(sock, kSioUdpConnReset, &newBehavior, sizeof(newBehavior),
                                       nullptr, 0, &bytesReturned, nullptr, nullptr);
            netResetRc = g_fnWsaIoctl(sock, kSioUdpNetReset, &newBehavior, sizeof(newBehavior),
                                      nullptr, 0, &bytesReturned, nullptr, nullptr);
        }
        uint32_t n = g_tunedSockets.fetch_add(1, std::memory_order_relaxed) + 1;
        if (g_logFn && n <= 4) {
            g_logFn("net_socket_tuning: UDP socket #%u rcv=%dB(rc=%d) snd=%dB(rc=%d) connreset_rc=%d netreset_rc=%d",
                    n, rcvApplied, rcvRc, sndApplied, sndRc, connResetRc, netResetRc);
        }
    }
    return ok;
}

void ensureQwaveInitializedLocked() {
    if (g_qosInitAttempted || g_qosShutDown) return;
    g_qosInitAttempted = true;
    g_qwaveMod = LoadLibraryA("qwave.dll");
    if (!g_qwaveMod) {
        if (g_logFn) g_logFn("net_qos_priority: qwave.dll unavailable; will use IP_TOS fallback");
        return;
    }
    g_fnQosCreateHandle = reinterpret_cast<FnQosCreateHandle>(
        reinterpret_cast<void*>(GetProcAddress(g_qwaveMod, "QOSCreateHandle")));
    g_fnQosCloseHandle = reinterpret_cast<FnQosCloseHandle>(
        reinterpret_cast<void*>(GetProcAddress(g_qwaveMod, "QOSCloseHandle")));
    g_fnQosAddSocketToFlow = reinterpret_cast<FnQosAddSocketToFlow>(
        reinterpret_cast<void*>(GetProcAddress(g_qwaveMod, "QOSAddSocketToFlow")));
    g_fnQosRemoveSocketFromFlow = reinterpret_cast<FnQosRemoveSocketFromFlow>(
        reinterpret_cast<void*>(GetProcAddress(g_qwaveMod, "QOSRemoveSocketFromFlow")));
    if (g_fnQosCreateHandle) {
        QosVersion ver{1, 0};
        if (!g_fnQosCreateHandle(&ver, &g_qosHandle)) {
            g_qosHandle = nullptr;
            if (g_logFn) {
                g_logFn("net_qos_priority: QOSCreateHandle failed (err=%lu); will use IP_TOS fallback",
                        static_cast<unsigned long>(GetLastError()));
            }
        }
    }
}

void applyIpTosFallback(uintptr_t sock) {
    resolveWinsockFns();
    if (!g_fnSetSockOpt) return;
    const int tos = kDscpAf41Tos;
    if (g_fnSetSockOpt(sock, kIpProtoIp, kIpTos, reinterpret_cast<const char*>(&tos), sizeof(tos)) == 0) {
        uint32_t n = g_tosTaggedSockets.fetch_add(1, std::memory_order_relaxed) + 1;
        if (g_logFn && n <= 4) {
            g_logFn("net_qos_priority: applied IP_TOS=0x%02X (DSCP AF41) fallback on socket #%u", tos, n);
        }
    }
}

// UDPSocket::connect (0x006AD5C0): attach Windows qWave AudioVideo (WMM AC_VI / DSCP) flow
// (with flow tracking/cleanup and DestAddr=nullptr per Microsoft contract for connected UDP),
// falling back to IP_TOS=0x88 (DSCP AF41) on Wine/Linux or when qWave is unavailable.
bool __fastcall hookUdpSocketConnect(void* thisPtr, void* /*edx*/, const void* peerAddr, bool blocking) {
    const bool ok = g_origUdpConnect(thisPtr, peerAddr, blocking);
    if (!ok || !thisPtr) return ok;

    const auto* self = static_cast<const uint8_t*>(thisPtr);
    const uintptr_t sock = *reinterpret_cast<const uintptr_t*>(self + 0x04);
    const void* destSockAddr = self + 0x1A; // ISocket::Address m_peerAddress (16-byte sockaddr_in)
    if (sock == kInvalidSocket || sock == 0) return ok;

    bool attachedQwave = false;
    AcquireSRWLockExclusive(&g_qosLock);
    if (!g_qosShutDown) {
        ensureQwaveInitializedLocked();
        if (g_qosHandle && g_fnQosAddSocketToFlow) {
            // Remove any prior flow on this socket before re-adding
            for (auto& entry : g_qosFlowsTable) {
                if (entry.sock == sock && entry.flowId != 0) {
                    if (g_fnQosRemoveSocketFromFlow) {
                        g_fnQosRemoveSocketFromFlow(g_qosHandle, entry.sock, entry.flowId, 0);
                    }
                    entry.sock = 0;
                    entry.flowId = 0;
                    break;
                }
            }

            ULONG flowId = 0;
            BOOL added = g_fnQosAddSocketToFlow(g_qosHandle, sock, nullptr,
                                                kQosTrafficTypeAudioVideo, kQosNonAdaptiveFlow, &flowId);
            if (!added && GetLastError() == ERROR_INVALID_PARAMETER &&
                isReadable(destSockAddr, 16) &&
                *reinterpret_cast<const uint16_t*>(destSockAddr) == 2 /* AF_INET */) {
                added = g_fnQosAddSocketToFlow(g_qosHandle, sock, destSockAddr,
                                               kQosTrafficTypeAudioVideo, kQosNonAdaptiveFlow, &flowId);
            }
            if (added) {
                attachedQwave = true;
                bool stored = false;
                for (auto& entry : g_qosFlowsTable) {
                    if (entry.sock == 0) {
                        entry.sock = sock;
                        entry.flowId = flowId;
                        stored = true;
                        break;
                    }
                }
                if (!stored) {
                    auto& victim = g_qosFlowsTable[g_qosEvictCursor % kMaxQosFlows];
                    ++g_qosEvictCursor;
                    if (g_fnQosRemoveSocketFromFlow && victim.sock != 0 && victim.flowId != 0) {
                        g_fnQosRemoveSocketFromFlow(g_qosHandle, victim.sock, victim.flowId, 0);
                    }
                    victim.sock = sock;
                    victim.flowId = flowId;
                }
                uint32_t n = g_qosFlows.fetch_add(1, std::memory_order_relaxed) + 1;
                if (g_logFn && n <= 4) {
                    g_logFn("net_qos_priority: attached qWave AudioVideo flow #%u (flowId=%lu)",
                            n, static_cast<unsigned long>(flowId));
                }
            } else {
                uint32_t fails = g_qosFailures.fetch_add(1, std::memory_order_relaxed) + 1;
                if (g_logFn && fails <= 4) {
                    g_logFn("net_qos_priority: QOSAddSocketToFlow failed (err=%lu); trying IP_TOS fallback",
                            static_cast<unsigned long>(GetLastError()));
                }
            }
        }
    }
    ReleaseSRWLockExclusive(&g_qosLock);

    if (!attachedQwave) {
        applyIpTosFallback(sock);
    }
    return ok;
}

inline bool isFiniteAngle(float a) {
    return std::isfinite(a) && std::fabs(a) <= 1e6f;
}

inline bool isFiniteVec3(const float* v) {
    return std::isfinite(v[0]) && std::isfinite(v[1]) && std::isfinite(v[2]) &&
           std::fabs(v[0]) <= 1e6f && std::fabs(v[1]) <= 1e6f && std::fabs(v[2]) <= 1e6f;
}

inline float wrapAngle180(float a) {
    if (!isFiniteAngle(a)) return 0.0f;
    const float r = std::remainderf(a, 360.0f);
    return (r == -180.0f) ? 180.0f : r;
}

inline float wrapAngleDiff180(float d, bool& wrapped) {
    if (!isFiniteAngle(d)) return 0.0f;
    if (d > 180.0f || d < -180.0f) {
        wrapped = true;
        return wrapAngle180(d);
    }
    return d;
}

struct Quat4 {
    float x, y, z, w;
};

inline bool isFiniteQuat(const Quat4& q) {
    if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z) || !std::isfinite(q.w)) {
        return false;
    }
    const float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    return std::isfinite(n2) && n2 > 1e-6f && n2 < 1e4f;
}

inline Quat4 normalizeQuat(const Quat4& q) {
    const float n2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    if (!(n2 > 1e-12f)) return {0.0f, 0.0f, 0.0f, 1.0f};
    const float inv = 1.0f / std::sqrt(n2);
    return {q.x * inv, q.y * inv, q.z * inv, q.w * inv};
}

inline Quat4 slerpQuat(const Quat4& aIn, const Quat4& bIn, float t) {
    const Quat4 a = normalizeQuat(aIn);
    Quat4 b = normalizeQuat(bIn);
    float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (dot < 0.0f) {
        dot = -dot;
        b = {-b.x, -b.y, -b.z, -b.w};
    }
    if (1.0f - dot <= 1e-6f) {
        return normalizeQuat({
            a.x + (b.x - a.x) * t,
            a.y + (b.y - a.y) * t,
            a.z + (b.z - a.z) * t,
            a.w + (b.w - a.w) * t,
        });
    }
    const float c = std::clamp(dot, -1.0f, 1.0f);
    const float theta = std::acos(c);
    const float sinT = std::sin(theta);
    if (std::fabs(sinT) <= 1e-6f) return b;
    const float s0 = std::sin((1.0f - t) * theta) / sinT;
    const float s1 = std::sin(t * theta) / sinT;
    return normalizeQuat({
        a.x * s0 + b.x * s1,
        a.y * s0 + b.y * s1,
        a.z * s0 + b.z * s1,
        a.w * s0 + b.w * s1,
    });
}

// Geodesic shortest-arc extrapolation past b along a -> b by fraction `frac` >= 0.
// Caps extrapolated full rotation to maxFullAngleRad and ignores single-packet jumps > 90 deg.
inline Quat4 extrapolateQuat(const Quat4& aIn, const Quat4& bIn, float frac,
                             float maxFullAngleRad, bool& didRotate) {
    didRotate = false;
    const Quat4 bNorm = normalizeQuat(bIn);
    if (!(frac > 1e-4f)) return bNorm;
    const Quat4 a = normalizeQuat(aIn);
    Quat4 b = bNorm;
    float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (dot < 0.0f) {
        dot = -dot;
        b = {-b.x, -b.y, -b.z, -b.w};
    }
    if (1.0f - dot <= 1e-6f) {
        return b;
    }
    const float c = std::clamp(dot, 0.0f, 1.0f);
    const float halfAngle = std::acos(c);
    if (halfAngle > 0.785398f) { // > 90 deg full rotation in a single update (teleport/respawn)
        return b;
    }
    const float maxHalf = maxFullAngleRad * 0.5f;
    float effFrac = frac;
    if (halfAngle * effFrac > maxHalf) {
        effFrac = maxHalf / halfAngle;
    }
    const float sinT = std::sin(halfAngle);
    if (std::fabs(sinT) <= 1e-6f) return b;
    const float s0 = -std::sin(effFrac * halfAngle) / sinT;
    const float s1 = std::sin((1.0f + effFrac) * halfAngle) / sinT;
    didRotate = true;
    return normalizeQuat({
        a.x * s0 + b.x * s1,
        a.y * s0 + b.y * s1,
        a.z * s0 + b.z * s1,
        a.w * s0 + b.w * s1,
    });
}

inline void applyObjectTransform(uint8_t* obj, const Quat4& rot, const float pos[3]) {
    if (!obj || !g_fnQuatToMat) return;
    float mat[16] = {
        1.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 1.0f,
    };
    const Quat4 q = normalizeQuat(rot);
    g_fnQuatToMat(&q, mat);
    mat[12] = pos[0];
    mat[13] = pos[1];
    mat[14] = pos[2];
    mat[15] = 1.0f;

    auto** vt = *reinterpret_cast<void***>(obj);
    void* parent = *reinterpret_cast<void**>(obj + 0x28);
    if (parent) {
        reinterpret_cast<FnObjSetTransform>(vt[0xE8 / 4])(obj, mat);
    } else {
        reinterpret_cast<FnObjSetTransform>(vt[0x88 / 4])(obj, mat);
    }
}

// Compute a clamped `now` argument when predictTime = (now - interpMs) underflows the 4-slot ring's
// oldest sample (`tail`), preventing retail findEmbracingIndices() failure from snapping entities
// 100-200ms forward to `head`. Preserves retail's >= 500ms teleport gap check.
template <typename RecTimeFn>
bool computeUnderflowClampedNow(float now, uint32_t interpMs, uint32_t count,
                                uint32_t tail, uint32_t head, RecTimeFn recTime,
                                float& outClampedNow) {
    if (count < 2u || count > 4u || tail >= 4u || head >= 4u) return false;
    const float oldestTime = recTime(tail);
    const float newestTime = recTime(head);
    if (!std::isfinite(oldestTime) || !std::isfinite(newestTime)) return false;

    const double interpD = static_cast<double>(interpMs);
    const double predictTime = static_cast<double>(now) - interpD;
    if (!(predictTime < static_cast<double>(oldestTime))) return false;

    uint32_t nextK = 0;
    float nextTime = oldestTime;
    for (uint32_t k = 1; k < count; ++k) {
        const float tk = recTime((tail + k) & 3u);
        if (!std::isfinite(tk)) return false;
        if (tk > oldestTime) {
            nextK = k;
            nextTime = tk;
            break;
        }
    }
    if (nextK == 0) return false;
    const float span = nextTime - oldestTime;
    if (!(span > 0.0f && span < 500.0f)) return false;

    float clampedNow = static_cast<float>(static_cast<double>(oldestTime) + interpD);
    // Ensure float32 searchTime = float(double(clampedNow) - interpD) satisfies findEmbracingIndices
    // (>= oldestTime when k==1; strictly > oldestTime when k>1 to skip duplicate tail timestamps).
    for (int step = 0; step < 4; ++step) {
        const float searchT = static_cast<float>(static_cast<double>(clampedNow) - interpD);
        const bool ok = (nextK == 1u) ? (searchT >= oldestTime) : (searchT > oldestTime);
        if (ok) break;
        clampedNow = std::nextafterf(clampedNow, HUGE_VALF);
    }

    const double finalT = static_cast<double>(clampedNow) - interpD;
    const float finalSearch = static_cast<float>(finalT);
    const bool validSearch = (nextK == 1u) ? (finalSearch >= oldestTime) : (finalSearch > oldestTime);
    if (!std::isfinite(clampedNow) || !validSearch ||
        finalSearch > nextTime || finalT > static_cast<double>(newestTime)) {
        return false;
    }

    outClampedNow = clampedNow;
    return true;
}

// RotationalBundleNetworkable::predict (0x00631C80, thisPtr = INetworkableObject* subobject at +0x3C):
// Fixes TWO verified retail PRBF2.exe bugs:
//   1. Off-by-one ring index at 0x00631D5B & 0x00631DEC: `(m_tail + m_count - 1) & 3` ALWAYS
//      equals `m_head` (`m_next`), making `lastUpdateSpan == 0` and `rec - prev == 0` so remote
//      turret extrapolation is completely broken during jitter/packet loss. Fix uses `(m_head + 3) & 3`.
//   2. Interpolation wrongly applied ±360-deg angle wrap to angular velocity `speed`, while
//      extrapolation lacked ±360-deg shortest-arc wrap on `rotation`.
// Lightweight 16-slot side-table ring for RotationalBundleNetworkable (prevents 4-slot ring
// underflow when m_interpolationTime > 133ms, e.g. Mode 2 adaptive interp).
constexpr size_t kTurretExtRingSize = 16;
constexpr size_t kTurretExtTrackSlots = 128;

struct TurretSnapshot {
    float timeMs = 0.0f;
    float rot[3] = {0.0f, 0.0f, 0.0f};
    float spd[3] = {0.0f, 0.0f, 0.0f};
};

struct TurretExtTrack {
    void* netObjThis = nullptr;
    void* bundle = nullptr;
    uint32_t lastUseSeq = 0;
    TurretSnapshot ring[kTurretExtRingSize] = {};
    uint32_t count = 0;
    uint32_t head = 0;
    float newestTimeMs = -1e9f;
};

TurretExtTrack g_turretExtTracks[kTurretExtTrackSlots] = {};
uint32_t g_turretExtSeq = 0;

TurretExtTrack* findOrAllocTurretExtTrack(void* netObjThis, void* bundle) {
    ++g_turretExtSeq;
    TurretExtTrack* freeSlot = nullptr;
    TurretExtTrack* oldest = &g_turretExtTracks[0];
    for (auto& tr : g_turretExtTracks) {
        if (tr.netObjThis == netObjThis) {
            if (tr.bundle != bundle) {
                tr = TurretExtTrack{};
                tr.netObjThis = netObjThis;
                tr.bundle = bundle;
            }
            tr.lastUseSeq = g_turretExtSeq;
            return &tr;
        }
        if (!tr.netObjThis && !freeSlot) freeSlot = &tr;
        if (tr.lastUseSeq < oldest->lastUseSeq) oldest = &tr;
    }
    TurretExtTrack* chosen = freeSlot ? freeSlot : oldest;
    *chosen = TurretExtTrack{};
    chosen->netObjThis = netObjThis;
    chosen->bundle = bundle;
    chosen->lastUseSeq = g_turretExtSeq;
    return chosen;
}

void pushTurretExtSnapshot(TurretExtTrack& tr, float t, const float* rot, const float* spd) {
    if (!std::isfinite(t) || !isFiniteVec3(rot) || !isFiniteVec3(spd)) return;
    if (tr.count > 0 && t < tr.newestTimeMs - 500.0f) {
        tr.count = 0;
        tr.head = 0;
        tr.newestTimeMs = -1e9f;
    }
    if (tr.count > 0 && t <= tr.newestTimeMs + 0.01f) return;
    const uint32_t nextIdx = (tr.count == 0) ? 0u : ((tr.head + 1u) % kTurretExtRingSize);
    auto& dst = tr.ring[nextIdx];
    dst.timeMs = t;
    dst.rot[0] = rot[0]; dst.rot[1] = rot[1]; dst.rot[2] = rot[2];
    dst.spd[0] = spd[0]; dst.spd[1] = spd[1]; dst.spd[2] = spd[2];
    tr.head = nextIdx;
    if (tr.count < kTurretExtRingSize) ++tr.count;
    tr.newestTimeMs = t;
}

const TurretSnapshot& turretExtAtOffset(const TurretExtTrack& tr, uint32_t ageFromHead) {
    return tr.ring[(tr.head + kTurretExtRingSize - (ageFromHead % kTurretExtRingSize)) % kTurretExtRingSize];
}

void __fastcall hookRotBundlePredict(void* netObjThis, void* /*edx*/, float now) {
    if (!netObjThis || !g_fnRotBundleSetState || !g_exeBase || !std::isfinite(now)) {
        if (g_origRotBundlePredict) g_origRotBundlePredict(netObjThis, now);
        return;
    }

    auto* esi = static_cast<uint8_t*>(netObjThis);
    // Verified retail offsets relative to INetworkableObject* (RotationalBundleNetworkable + 0x3C):
    //   -0x34 m_networkableInfo, -0x20 m_forceFullUpdate, -0x18 m_count,
    //   -0x14 m_head, -0x10 m_tail, -0x04 m_next, +0x08 m_object, +0x1C m_records (stride 0x30)
    if (*(esi - 0x20) != 0) { // m_forceFullUpdate
        *reinterpret_cast<uint32_t*>(esi - 0x04) = *reinterpret_cast<const uint32_t*>(esi - 0x14) & 3u;
        return;
    }

    void* netInfo = *reinterpret_cast<void**>(esi - 0x34);
    if (!netInfo) {
        if (g_origRotBundlePredict) g_origRotBundlePredict(netObjThis, now);
        return;
    }
    auto** infoVt = *reinterpret_cast<void***>(netInfo);
    using FnGetMode = uint32_t(__thiscall*)(void*);
    const uint32_t mode = reinterpret_cast<FnGetMode>(infoVt[0x24 / 4])(netInfo);
    if (mode != 1) {
        // Delegate PMNone (0) or other modes verbatim to retail
        if (g_origRotBundlePredict) g_origRotBundlePredict(netObjThis, now);
        return;
    }

    uint8_t* bundle = *reinterpret_cast<uint8_t**>(esi + 0x08);
    uint8_t* recordsBase = *reinterpret_cast<uint8_t**>(esi + 0x1C);
    uint8_t* netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
    if (!bundle || !recordsBase || !netMgr) {
        if (g_origRotBundlePredict) g_origRotBundlePredict(netObjThis, now);
        return;
    }

    const uint32_t head = *reinterpret_cast<const uint32_t*>(esi - 0x14) & 3u;
    *reinterpret_cast<uint32_t*>(esi - 0x04) = head; // m_next = m_head

    auto* rotDst = reinterpret_cast<float*>(bundle + 0x158);
    auto* spdDst = reinterpret_cast<float*>(bundle + 0x164);

    auto recPtr = [recordsBase](uint32_t idx) -> const uint8_t* {
        return recordsBase + static_cast<size_t>(idx & 3u) * 0x30u;
    };
    auto recTime = [&](uint32_t idx) -> float {
        return *reinterpret_cast<const float*>(recPtr(idx) + 0x00);
    };
    auto recSpd = [&](uint32_t idx) -> const float* {
        return reinterpret_cast<const float*>(recPtr(idx) + 0x08);
    };
    auto recRot = [&](uint32_t idx) -> const float* {
        return reinterpret_cast<const float*>(recPtr(idx) + 0x14);
    };

    const uint32_t count = *reinterpret_cast<const uint32_t*>(esi - 0x18);
    if (count == 0 || count > 4u) return;
    const uint32_t interpMsU32 = *reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
    const float extrapMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff));
    const float effectiveExtrapMs = std::max(extrapMs, 300.0f);

    // Ingest retail 4-slot ring entries oldest -> newest into 16-slot side ring
    TurretExtTrack* tr = findOrAllocTurretExtTrack(netObjThis, bundle);
    uint32_t order[4] = {};
    uint32_t nValid = 0;
    for (uint32_t step = count; step > 0u; --step) {
        const uint32_t idx = (head + 4u - (step - 1u)) & 3u;
        if (std::isfinite(recTime(idx))) order[nValid++] = idx;
    }
    for (uint32_t a = 1; a < nValid; ++a) {
        uint32_t key = order[a];
        float kt = recTime(key);
        int b = static_cast<int>(a) - 1;
        while (b >= 0 && recTime(order[b]) > kt) {
            order[b + 1] = order[b];
            --b;
        }
        order[b + 1] = key;
    }
    for (uint32_t k = 0; k < nValid; ++k) {
        pushTurretExtSnapshot(*tr, recTime(order[k]), recRot(order[k]), recSpd(order[k]));
    }
    if (tr->count == 0u) return;

    const float predictTime = now - static_cast<float>(interpMsU32);
    const TurretSnapshot& newest = turretExtAtOffset(*tr, 0u);
    if (!std::isfinite(predictTime)) return;

    if (predictTime <= newest.timeMs) {
        if (tr->count > 1u) {
            const TurretSnapshot& oldest = turretExtAtOffset(*tr, tr->count - 1u);
            if (predictTime < oldest.timeMs) {
                for (int a = 0; a < 3; ++a) {
                    spdDst[a] = oldest.spd[a];
                    rotDst[a] = oldest.rot[a];
                }
                g_fnRotBundleSetState(bundle);
                return;
            }
            for (uint32_t age = 0u; age + 1u < tr->count; ++age) {
                const TurretSnapshot& hi = turretExtAtOffset(*tr, age);
                const TurretSnapshot& lo = turretExtAtOffset(*tr, age + 1u);
                if (lo.timeMs <= predictTime && predictTime <= hi.timeMs) {
                    const float span = hi.timeMs - lo.timeMs;
                    if (span > 0.0f && span < 500.0f) {
                        const float frac = (span <= 1.0f) ? 1.0f : std::clamp((predictTime - lo.timeMs) / span, 0.0f, 1.0f);
                        bool wrapped = false;
                        for (int a = 0; a < 3; ++a) {
                            spdDst[a] = lo.spd[a] + (hi.spd[a] - lo.spd[a]) * frac;
                            const float diff = wrapAngleDiff180(hi.rot[a] - lo.rot[a], wrapped);
                            rotDst[a] = wrapAngle180(lo.rot[a] + diff * frac);
                        }
                        g_fnRotBundleSetState(bundle);
                        g_remoteTurretInterps.fetch_add(1, std::memory_order_relaxed);
                        if (wrapped) g_remoteTurretSeamWraps.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                    break;
                }
            }
        }
    } else {
        const float over = predictTime - newest.timeMs;
        if (std::isfinite(over) && over <= effectiveExtrapMs) {
            if (tr->count > 1u) {
                const TurretSnapshot& prev = turretExtAtOffset(*tr, 1u);
                const float span = newest.timeMs - prev.timeMs;
                if (span > 1.0f && span < 500.0f) {
                    const float rawFrac = over / span;
                    const float frac = (rawFrac <= 1.0f)
                        ? rawFrac
                        : std::min(1.0f + (rawFrac - 1.0f) * 0.5f, 1.75f);
                    bool wrapped = false;
                    for (int a = 0; a < 3; ++a) {
                        if (newest.spd[a] * prev.spd[a] < 0.0f) {
                            spdDst[a] = newest.spd[a];
                        } else {
                            spdDst[a] = newest.spd[a] + (newest.spd[a] - prev.spd[a]) * std::min(frac, 0.5f);
                        }
                        const float diff = wrapAngleDiff180(newest.rot[a] - prev.rot[a], wrapped);
                        rotDst[a] = wrapAngle180(newest.rot[a] + diff * frac);
                    }
                    g_fnRotBundleSetState(bundle);
                    g_remoteTurretExtraps.fetch_add(1, std::memory_order_relaxed);
                    if (wrapped) g_remoteTurretSeamWraps.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            } else {
                const float dtSec = std::min(over, 100.0f) * 0.001f;
                for (int a = 0; a < 3; ++a) {
                    spdDst[a] = newest.spd[a];
                    rotDst[a] = wrapAngle180(newest.rot[a] + newest.spd[a] * dtSec);
                }
                g_fnRotBundleSetState(bundle);
                g_remoteTurretExtraps.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }

    // Fallback snap to latest record
    for (int a = 0; a < 3; ++a) {
        spdDst[a] = newest.spd[a];
        rotDst[a] = newest.rot[a];
    }
    g_fnRotBundleSetState(bundle);
}

// SoldierNetworkable::predict (0x0062D130, thisPtr = INetworkableObject* at +0x3C):
// Fixes THREE verified retail PRBF2.exe bugs:
//   1. Grounded floor-sink: server SoldierPhysicsNode integrates gravity into m_positionalSpeed.y
//      before SoldierResponsePhysics places the canceling upward impulse into m_localLinearSpeed.y
//      (omitted from ghost updates). Clamping newest->positionalSpeed.y >= 0 while grounded
//      (UPDATE+0x98 responseByteFA != 0) during extrapolation stops stationary remote soldiers from
//      sinking into building floors and snapping back up.
//   2. Ring-underflow forward warp: when predictTime < m_updates[m_tail].time (common under 30Hz /
//      packet bunching in a 4-slot ring), retail findEmbracingIndices() fails and snaps the soldier
//      100-200ms forward to m_head. Clamping `now` to the ring tail holds the oldest valid sample.
//   3. Unwrapped / bunched yawRate: retail computes (newest->facing - prev->facing) / (ringDt/1000)
//      without 360-deg wraparound or a minimum dt floor, spiking physics rotationalSpeed across seams.
void __fastcall hookSoldierSetPredState(void* thisPtr, void* edx, void* soldier,
                                        const void* update1, const void* update2, float fraction);

void __fastcall hookSoldierPredict(void* netObjThis, void* /*edx*/, float now) {
    if (!g_origSoldierPredict) return;
    if (!netObjThis || !g_exeBase || !std::isfinite(now)) {
        g_origSoldierPredict(netObjThis, now);
        return;
    }

    auto* edi = static_cast<uint8_t*>(netObjThis);
    // Verified retail offsets relative to INetworkableObject* (0x0062D137..0x0062D26E):
    //   -0x20 m_forceFullUpdate, -0x18 m_count, -0x14 m_head, -0x10 m_tail,
    //   +0x08 m_object (Soldier*), +0x18 m_updates (stride 0xA0)
    if (*(edi - 0x20) != 0) {
        g_origSoldierPredict(netObjThis, now);
        return;
    }

    const uint32_t count = *reinterpret_cast<const uint32_t*>(edi - 0x18);
    const uint32_t head = *reinterpret_cast<const uint32_t*>(edi - 0x14);
    const uint32_t tail = *reinterpret_cast<const uint32_t*>(edi - 0x10);
    uint8_t* updates = *reinterpret_cast<uint8_t**>(edi + 0x18);
    uint8_t* netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
    if (!updates || head >= 4u || !netMgr) {
        g_origSoldierPredict(netObjThis, now);
        return;
    }

    // Mode 1 (32-slot Hermite + kinematic damped extrap) and Mode 2 (+ adaptive matched interp window)
    if (g_cfg.infantryInterpMode >= 1 && g_fnSoldierPredictSetTrans && g_origSoldierSetPred) {
        uint8_t* soldier = *reinterpret_cast<uint8_t**>(edi + 0x08);
        // Keep vehicle passengers and ragdolls on retail path (zero side effects)
        if (soldier &&
            *reinterpret_cast<void* const*>(soldier + 0x28) == nullptr &&
            *reinterpret_cast<void* const*>(soldier + 0x254) == nullptr &&
            count >= 1u && count <= 4u && tail < 4u) {

            // 1. Ingest all unseen retail 4-slot ring entries (oldest -> newest) into our 32-slot side ring
            SoldierExtTrack* tr = findOrAllocSoldierExtTrack(netObjThis, soldier);
            const double wallMs = nowWallMs();
            const float prevNewestBefore = tr->newestTimeMs;
            // Collect indices from oldest to newest
            uint32_t order[4] = {};
            uint32_t nValid = 0;
            for (uint32_t step = count; step > 0u; --step) {
                const uint32_t idx = (head + 4u - (step - 1u)) & 3u;
                const uint8_t* r = updates + static_cast<size_t>(idx) * 0xA0u;
                const float rt = *reinterpret_cast<const float*>(r + 0x00);
                if (std::isfinite(rt)) {
                    order[nValid++] = idx;
                }
            }
            // Insertion sort by timestamp in case of ring wrap edge
            for (uint32_t a = 1; a < nValid; ++a) {
                uint32_t key = order[a];
                float kt = *reinterpret_cast<const float*>(updates + static_cast<size_t>(key) * 0xA0u);
                int b = static_cast<int>(a) - 1;
                while (b >= 0 && *reinterpret_cast<const float*>(updates + static_cast<size_t>(order[b]) * 0xA0u) > kt) {
                    order[b + 1] = order[b];
                    --b;
                }
                order[b + 1] = key;
            }
            for (uint32_t k = 0; k < nValid; ++k) {
                pushSoldierExtSnapshot(*tr, updates + static_cast<size_t>(order[k]) * 0xA0u, wallMs);
            }

            if (tr->count >= 1u) {
                const bool freshArrival = (tr->newestTimeMs > prevNewestBefore + 0.01f);
                if (g_cfg.infantryInterpMode == 2) {
                    updateAdaptiveInterpController(netMgr, now, tr->newestTimeMs, wallMs, freshArrival);
                }

                // Match retail preamble: m_next = m_head, update physics positional & rotational speed
                *reinterpret_cast<uint32_t*>(edi - 0x04) = head;
                const SoldierUpdateSnapshot& newest = extRingAtOffset(*tr, 0u);
                uint8_t* phys = *reinterpret_cast<uint8_t**>(soldier + 0x44);
                if (phys) {
                    float yawRate = 0.0f;
                    if (tr->count >= 2u) {
                        for (uint32_t age = 1u; age < tr->count; ++age) {
                            const SoldierUpdateSnapshot& cand = extRingAtOffset(*tr, age);
                            const float span = newest.timeMs() - cand.timeMs();
                            if (std::isfinite(span) && span >= 5.0f && span < 500.0f &&
                                isFiniteAngle(newest.facing()) && isFiniteAngle(cand.facing())) {
                                yawRate = wrapAngle180(newest.facing() - cand.facing()) / (span * 0.001f);
                                break;
                            }
                        }
                    }
                    auto** physVt = *reinterpret_cast<void***>(phys);
                    if (reinterpret_cast<FnPhysNodeIsMobile>(physVt[0x130 / 4])(phys)) {
                        float spd[3] = {newest.vel()[0], newest.vel()[1], newest.vel()[2]};
                        if (newest.grounded() != 0 && std::isfinite(spd[1]) && spd[1] < 0.0f) {
                            spd[1] = 0.0f;
                        }
                        reinterpret_cast<FnPhysNodeSetVec3>(physVt[0x64 / 4])(phys, spd);
                        const float rotSpd[3] = {0.0f, yawRate, 0.0f};
                        reinterpret_cast<FnPhysNodeSetVec3>(physVt[0x68 / 4])(phys, rotSpd);
                    }
                }

                const uint32_t interpMsU32 = *reinterpret_cast<const uint32_t*>(
                    netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
                const float extrapMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
                    netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff));
                // Rewind-parity offset (+20ms when interpMs > 1 tick):
                // Retail server SoldierPhysicsNode::getLatencyCompensatedTransformation(L) increments
                // m_latencyIndex after writing tick N, so it always rewinds by (L - 33.33ms), and
                // client BF2FrameInterpolator adds ~16.7ms half-tick render delay (offset by ~30ms
                // ActionBuffer lead -> net ~20ms behind server hitbox). Advancing predictTime by
                // +20ms aligns rendered infantry directly onto the server's lag-compensated hitbox.
                const double rewindParityMs = (interpMsU32 > 34u) ? 20.0 : 0.0;
                const float predictTime = static_cast<float>(
                    static_cast<double>(now) - static_cast<double>(interpMsU32) + rewindParityMs);

                float outPos[3] = {newest.pos()[0], newest.pos()[1], newest.pos()[2]};
                int32_t outPredState = 0; // 0=snap/settle, 1=extrap, 2=interp
                const void* stateU1 = nullptr;
                const void* stateU2 = newest.raw;
                float stateFrac = 0.0f;

                if (predictTime > newest.timeMs()) {
                    const float overMs = predictTime - newest.timeMs();
                    // Retail ClientConnection::packetAcked overwrites m_extrapolationTime to match
                    // m_interpolationTime (~140-160ms), causing violent 50-70cm backward snaps on
                    // ordinary jitter spikes or single dropped packets. Since we already apply
                    // exponential velocity damping past 95ms, floor the snap ceiling at 300ms.
                    const float effectiveExtrapMs = std::max(extrapMs, 300.0f);
                    if (overMs <= effectiveExtrapMs) {
                        // Kinematic damped extrapolation using 32-slot history
                        float vx = newest.vel()[0];
                        float vy = newest.vel()[1];
                        float vz = newest.vel()[2];
                        if (!std::isfinite(vx) || !std::isfinite(vy) || !std::isfinite(vz)) {
                            vx = vy = vz = 0.0f;
                        }
                        if (newest.grounded() != 0 && vy < 0.0f) {
                            vy = 0.0f;
                            g_remoteSoldierSinkClamps.fetch_add(1, std::memory_order_relaxed);
                        }

                        // Estimate horizontal acceleration & detect stop/deceleration from recent history
                        float ax = 0.0f, az = 0.0f;
                        bool decelerating = false;
                        if (tr->count >= 2u) {
                            for (uint32_t age = 1u; age < std::min<uint32_t>(tr->count, 4u); ++age) {
                                const SoldierUpdateSnapshot& prev = extRingAtOffset(*tr, age);
                                const float dtMs = newest.timeMs() - prev.timeMs();
                                if (dtMs >= 20.0f && dtMs <= 250.0f) {
                                    const float dtSec = dtMs * 0.001f;
                                    const float pvx = prev.vel()[0];
                                    const float pvz = prev.vel()[2];
                                    // Also check finite-difference velocity in case positionalSpeed lagged
                                    const float fdvx = (newest.pos()[0] - prev.pos()[0]) / dtSec;
                                    const float fdvz = (newest.pos()[2] - prev.pos()[2]) / dtSec;
                                    const float fdSpd = std::sqrt(fdvx * fdvx + fdvz * fdvz);
                                    const float curSpd = std::sqrt(vx * vx + vz * vz);
                                    const float prevSpd = std::sqrt(pvx * pvx + pvz * pvz);

                                    if (std::isfinite(fdSpd) && fdSpd < 12.0f && curSpd < 12.0f) {
                                        ax = (vx - pvx) / dtSec;
                                        az = (vz - pvz) / dtSec;
                                        const float aMag = std::sqrt(ax * ax + az * az);
                                        if (aMag > 14.0f) {
                                            const float sc = 14.0f / aMag;
                                            ax *= sc;
                                            az *= sc;
                                        }
                                        // Detect deceleration or sharp direction change
                                        const float dotVA = vx * ax + vz * az;
                                        if (dotVA < -1.5f || (prevSpd > 1.0f && curSpd < prevSpd * 0.80f)) {
                                            decelerating = true;
                                        }
                                    }
                                    break;
                                }
                            }
                        }

                        const float dtSec = overMs * 0.001f;
                        // Compute effective displacement dt with velocity damping:
                        //  - Decelerating/stopping: exponential damping tau=65ms prevents overshoot on stops/corner-peeks
                        //  - Steady/accelerating: full linear up to 95ms, gentle exponential damping (tau=160ms) beyond
                        float effDt = dtSec;
                        if (decelerating) {
                            constexpr float kTauDecel = 0.065f;
                            effDt = kTauDecel * (1.0f - std::exp(-dtSec / kTauDecel));
                        } else if (dtSec > 0.095f) {
                            constexpr float kTauLong = 0.160f;
                            const float extra = dtSec - 0.095f;
                            effDt = 0.095f + kTauLong * (1.0f - std::exp(-extra / kTauLong));
                        }

                        float dx = vx * effDt;
                        float dy = vy * effDt;
                        float dz = vz * effDt;

                        // Clamped forward acceleration term on burst-starts (prevents start-of-sprint lag)
                        if (!decelerating && (ax != 0.0f || az != 0.0f)) {
                            const float curSpd = std::sqrt(vx * vx + vz * vz);
                            const float dotVA = vx * ax + vz * az;
                            if (dotVA > 0.5f && curSpd < 5.5f) {
                                const float dtAcc = std::min(dtSec, 0.060f);
                                const float addX = 0.5f * ax * dtAcc * dtAcc;
                                const float addZ = 0.5f * az * dtAcc * dtAcc;
                                const float addMag = std::sqrt(addX * addX + addZ * addZ);
                                if (addMag > 0.0f && addMag <= 0.20f) {
                                    dx += addX;
                                    dz += addZ;
                                }
                            }
                        }

                        outPos[0] = newest.pos()[0] + dx;
                        outPos[1] = newest.pos()[1] + dy;
                        outPos[2] = newest.pos()[2] + dz;
                        outPredState = 1;
                        tr->hasExtrapAnchor = true;
                        tr->extrapAnchorPos[0] = outPos[0];
                        tr->extrapAnchorPos[1] = outPos[1];
                        tr->extrapAnchorPos[2] = outPos[2];
                        tr->extrapSettleStartMs = predictTime;
                        g_remoteSoldierExtraps.fetch_add(1, std::memory_order_relaxed);
                        g_remoteSoldierDampedExtraps.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        // Past extrapMs: smooth 120ms cubic settle toward newest.pos() instead of violent 1-frame warp
                        if (tr->hasExtrapAnchor) {
                            const float settleMs = std::max(0.0f, predictTime - tr->extrapSettleStartMs);
                            constexpr float kSettleDurMs = 120.0f;
                            if (settleMs < kSettleDurMs) {
                                const float u = settleMs / kSettleDurMs;
                                const float s = u * u * (3.0f - 2.0f * u);
                                outPos[0] = tr->extrapAnchorPos[0] + (newest.pos()[0] - tr->extrapAnchorPos[0]) * s;
                                outPos[1] = tr->extrapAnchorPos[1] + (newest.pos()[1] - tr->extrapAnchorPos[1]) * s;
                                outPos[2] = tr->extrapAnchorPos[2] + (newest.pos()[2] - tr->extrapAnchorPos[2]) * s;
                                g_remoteSoldierSmoothSettles.fetch_add(1, std::memory_order_relaxed);
                            } else {
                                tr->hasExtrapAnchor = false;
                            }
                        }
                        outPredState = 0;
                    }
                } else {
                    // Search our 32-slot side ring for exact bracketing pair [lo, hi]
                    tr->hasExtrapAnchor = false;
                    const SoldierUpdateSnapshot* loSnap = nullptr;
                    const SoldierUpdateSnapshot* hiSnap = nullptr;
                    const SoldierUpdateSnapshot& oldest = extRingAtOffset(*tr, tr->count - 1u);

                    if (predictTime <= oldest.timeMs()) {
                        // Clamp smoothly to oldest available sample (never snap forward to newest!)
                        loSnap = &oldest;
                        hiSnap = (tr->count >= 2u) ? &extRingAtOffset(*tr, tr->count - 2u) : &oldest;
                        outPos[0] = oldest.pos()[0];
                        outPos[1] = oldest.pos()[1];
                        outPos[2] = oldest.pos()[2];
                        outPredState = 2;
                        stateU1 = loSnap->raw;
                        stateU2 = hiSnap->raw;
                        stateFrac = 0.0f;
                        g_remoteSoldierUnderflows.fetch_add(1, std::memory_order_relaxed);
                    } else {
                        for (uint32_t age = 0u; age + 1u < tr->count; ++age) {
                            const SoldierUpdateSnapshot& hi = extRingAtOffset(*tr, age);
                            const SoldierUpdateSnapshot& lo = extRingAtOffset(*tr, age + 1u);
                            if (lo.timeMs() <= predictTime && predictTime <= hi.timeMs()) {
                                loSnap = &lo;
                                hiSnap = &hi;
                                break;
                            }
                        }
                        if (loSnap && hiSnap) {
                            const float spanMs = hiSnap->timeMs() - loSnap->timeMs();
                            if (spanMs > 0.5f && spanMs < 500.0f) {
                                const float u = std::clamp((predictTime - loSnap->timeMs()) / spanMs, 0.0f, 1.0f);
                                const float dtSec = spanMs * 0.001f;

                                // Check teleport guard (> 4.0m between consecutive snapshots -> linear/snap)
                                const float dpx = hiSnap->pos()[0] - loSnap->pos()[0];
                                const float dpy = hiSnap->pos()[1] - loSnap->pos()[1];
                                const float dpz = hiSnap->pos()[2] - loSnap->pos()[2];
                                const float distSq = dpx * dpx + dpy * dpy + dpz * dpz;

                                if (distSq < 16.0f && dtSec >= 0.015f) {
                                    // Clamped Cubic Hermite interpolation on X/Z, linear on Y (avoids vertical bounce)
                                    const float u2 = u * u;
                                    const float u3 = u2 * u;
                                    const float h00 = 2.0f * u3 - 3.0f * u2 + 1.0f;
                                    const float h10 = u3 - 2.0f * u2 + u;
                                    const float h01 = -2.0f * u3 + 3.0f * u2;
                                    const float h11 = u3 - u2;

                                    // Clamp endpoint tangents to monotonic Fritsch-Carlson bounds so Hermite never overshoots stops
                                    auto clampTangent = [](float vDt, float dp) -> float {
                                        if (std::fabs(dp) < 1e-4f) return 0.0f;
                                        if (vDt * dp <= 0.0f) return 0.0f;
                                        const float maxT = 2.2f * std::fabs(dp);
                                        return std::clamp(vDt, -maxT, maxT);
                                    };
                                    const float m0x = clampTangent(loSnap->vel()[0] * dtSec, dpx);
                                    const float m1x = clampTangent(hiSnap->vel()[0] * dtSec, dpx);
                                    const float m0z = clampTangent(loSnap->vel()[2] * dtSec, dpz);
                                    const float m1z = clampTangent(hiSnap->vel()[2] * dtSec, dpz);

                                    outPos[0] = h00 * loSnap->pos()[0] + h10 * m0x + h01 * hiSnap->pos()[0] + h11 * m1x;
                                    outPos[1] = loSnap->pos()[1] + dpy * u;
                                    outPos[2] = h00 * loSnap->pos()[2] + h10 * m0z + h01 * hiSnap->pos()[2] + h11 * m1z;
                                    g_remoteSoldierHermiteInterps.fetch_add(1, std::memory_order_relaxed);
                                } else {
                                    outPos[0] = loSnap->pos()[0] + dpx * u;
                                    outPos[1] = loSnap->pos()[1] + dpy * u;
                                    outPos[2] = loSnap->pos()[2] + dpz * u;
                                }
                                outPredState = 2;
                                stateU1 = loSnap->raw;
                                stateU2 = hiSnap->raw;
                                stateFrac = u;
                            }
                        }
                    }
                }

                // Visual-only exponential decay on non-teleport correction discontinuities (jitter/extrap snap-back)
                if (tr->hasPrevOut) {
                    const float stepDtMs = std::clamp(predictTime - tr->prevPredTimeMs, 1.0f, 100.0f);
                    const float jumpX = outPos[0] - tr->prevOutPos[0];
                    const float jumpY = outPos[1] - tr->prevOutPos[1];
                    const float jumpZ = outPos[2] - tr->prevOutPos[2];
                    const float jumpDist = std::sqrt(jumpX * jumpX + jumpY * jumpY + jumpZ * jumpZ);
                    // Expected max physical step in stepDtMs at sprint speed (~6 m/s) + small margin
                    const float maxPhysStep = 6.5f * (stepDtMs * 0.001f) + 0.06f;
                    if (jumpDist >= 2.5f) {
                        // True teleport / respawn: clear residual immediately
                        tr->errOffset[0] = tr->errOffset[1] = tr->errOffset[2] = 0.0f;
                    } else if (jumpDist > maxPhysStep) {
                        // Absorb the excess discontinuity into decaying error offset so crosshair never jolts
                        const float excessFrac = (jumpDist - maxPhysStep) / jumpDist;
                        tr->errOffset[0] -= jumpX * excessFrac;
                        tr->errOffset[1] -= jumpY * excessFrac;
                        tr->errOffset[2] -= jumpZ * excessFrac;
                        // Clamp total residual <= 0.45m so visuals never drift far from truth
                        const float eMag = std::sqrt(tr->errOffset[0] * tr->errOffset[0] +
                                                     tr->errOffset[1] * tr->errOffset[1] +
                                                     tr->errOffset[2] * tr->errOffset[2]);
                        if (eMag > 0.45f) {
                            const float sc = 0.45f / eMag;
                            tr->errOffset[0] *= sc;
                            tr->errOffset[1] *= sc;
                            tr->errOffset[2] *= sc;
                        }
                        g_remoteSoldierErrSmooths.fetch_add(1, std::memory_order_relaxed);
                    }
                    // Decay residual smoothly (tau = 45ms)
                    const float decay = std::exp(-stepDtMs / 45.0f);
                    tr->errOffset[0] *= decay;
                    tr->errOffset[1] *= decay;
                    tr->errOffset[2] *= decay;
                    if (std::fabs(tr->errOffset[0]) + std::fabs(tr->errOffset[1]) + std::fabs(tr->errOffset[2]) < 0.002f) {
                        tr->errOffset[0] = tr->errOffset[1] = tr->errOffset[2] = 0.0f;
                    }
                }

                const float finalPos[3] = {
                    outPos[0] + tr->errOffset[0],
                    outPos[1] + tr->errOffset[1],
                    outPos[2] + tr->errOffset[2],
                };
                tr->prevOutPos[0] = finalPos[0];
                tr->prevOutPos[1] = finalPos[1];
                tr->prevOutPos[2] = finalPos[2];
                tr->prevPredTimeMs = predictTime;
                tr->hasPrevOut = true;

                // Build transform matrix (identity + translation; setPredictedState updates exact rotation)
                float mat[16] = {
                    1.0f, 0.0f, 0.0f, 0.0f,
                    0.0f, 1.0f, 0.0f, 0.0f,
                    0.0f, 0.0f, 1.0f, 0.0f,
                    finalPos[0], finalPos[1], finalPos[2], 1.0f,
                };
                g_fnSoldierPredictSetTrans(soldier, mat);
                *reinterpret_cast<int32_t*>(edi + 0x10) = outPredState;

                // Apply predicted soldier state (facing, look, pose, stamina, weapon, ladder) via our hook
                hookSoldierSetPredState(edi - 0x3C, nullptr, soldier, stateU1, stateU2, stateFrac);
                return;
            }
        }
    }

    auto recPtr = [updates](uint32_t idx) -> uint8_t* {
        return updates + static_cast<size_t>(idx & 3u) * 0xA0u;
    };
    auto recTime = [&](uint32_t idx) -> float {
        return *reinterpret_cast<const float*>(recPtr(idx) + 0x00);
    };

    uint8_t* newest = recPtr(head);
    const float newestTime = recTime(head);
    const uint32_t interpMsU32 = *reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
    const float extrapMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff));

    const double predictTime = static_cast<double>(now) - static_cast<double>(interpMsU32);
    float effectiveNow = now;
    bool clampedUnderflow = false;
    bool clampedSink = false;
    float* pVy = nullptr;
    float savedVy = 0.0f;

    if (std::isfinite(predictTime) && std::isfinite(newestTime)) {
        if (predictTime > static_cast<double>(newestTime)) {
            const double over = predictTime - static_cast<double>(newestTime);
            if (std::isfinite(over) && over <= static_cast<double>(extrapMs)) {
                g_remoteSoldierExtraps.fetch_add(1, std::memory_order_relaxed);
                const uint8_t grounded = *(newest + 0x98); // responseByteFA
                pVy = reinterpret_cast<float*>(newest + 0x18); // positionalSpeed.y
                savedVy = *pVy;
                if (grounded != 0 && std::isfinite(savedVy) && savedVy < 0.0f) {
                    *pVy = 0.0f;
                    clampedSink = true;
                }
            }
        } else if (count >= 2u && count <= 4u && tail < 4u) {
            float clampedNow = now;
            if (computeUnderflowClampedNow(now, interpMsU32, count, tail, head, recTime, clampedNow)) {
                effectiveNow = clampedNow;
                clampedUnderflow = true;
            }
        }
    }

    g_origSoldierPredict(netObjThis, effectiveNow);

    if (clampedSink && pVy) {
        *pVy = savedVy;
        g_remoteSoldierSinkClamps.fetch_add(1, std::memory_order_relaxed);
    }
    if (clampedUnderflow) {
        g_remoteSoldierUnderflows.fetch_add(1, std::memory_order_relaxed);
    }

    // Fix unwrapped 360-deg seam / sub-5ms packet-bunching spike in SoldierPhysicsNode::rotationalSpeed
    if (count >= 2u && count <= 4u) {
        const uint32_t prevIdx = (head + 3u) & 3u;
        const uint8_t* prev = recPtr(prevIdx);
        const float ringDt = newestTime - *reinterpret_cast<const float*>(prev + 0x00);
        const float newestFacing = *reinterpret_cast<const float*>(newest + 0x44);
        const float prevFacing = *reinterpret_cast<const float*>(prev + 0x44);
        if (std::isfinite(ringDt) && ringDt > 0.0f &&
            isFiniteAngle(newestFacing) && isFiniteAngle(prevFacing)) {
            const float rawDiff = newestFacing - prevFacing;
            if (std::fabs(rawDiff) > 180.0f || ringDt < 5.0f) {
                uint8_t* soldier = *reinterpret_cast<uint8_t**>(edi + 0x08);
                uint8_t* phys = soldier ? *reinterpret_cast<uint8_t**>(soldier + 0x44) : nullptr;
                if (phys) {
                    auto** physVt = *reinterpret_cast<void***>(phys);
                    if (reinterpret_cast<FnPhysNodeIsMobile>(physVt[0x130 / 4])(phys)) {
                        float yawRate = 0.0f;
                        if (ringDt >= 5.0f) {
                            yawRate = wrapAngle180(rawDiff) / (ringDt * 0.001f);
                        } else {
                            for (uint32_t step = 2; step < count; ++step) {
                                const uint8_t* cand = recPtr((head + 4u - step) & 3u);
                                const float span = newestTime - *reinterpret_cast<const float*>(cand + 0x00);
                                const float candFacing = *reinterpret_cast<const float*>(cand + 0x44);
                                if (std::isfinite(span) && span >= 5.0f && span < 500.0f &&
                                    isFiniteAngle(candFacing)) {
                                    yawRate = wrapAngle180(newestFacing - candFacing) / (span * 0.001f);
                                    break;
                                }
                            }
                        }
                        const float rotSpd[3] = {0.0f, yawRate, 0.0f};
                        reinterpret_cast<FnPhysNodeSetVec3>(physVt[0x68 / 4])(phys, rotSpd);
                        g_remoteSoldierYawClamps.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
    }
}

// SimpleObjectNetworkable::predict (0x0062F7D0, thisPtr = INetworkableObject* at +0x3C):
// Fixes FOUR verified retail PRBF2.exe bugs on remote vehicles & physics objects:
//   1. Ring-underflow forward warp: predictTime < m_records[m_tail].time fails findEmbracingIndices
//      and snaps forward 100-200ms to m_head. Fixed by clamping to the tail sample.
//   2. Unprotected finite-difference velocity: retail overwrites rec.vec38 using (rec - prev)/span
//      for ANY span > 0.0f, exploding velocity on sub-ms packet bunching or teleports. Fixed by
//      picking the newest prior ring slot with 5ms <= span < 500ms and rejecting >600 m/s teleports.
//   3. Missing rotational extrapolation: retail holds static rec.rotation during extrapolation. Fixed
//      with capped geodesic shortest-arc quaternion extrapolation along prevRec -> rec.
//   4. Missing post-extrapMs settle: retail returns without touching transform past extrapMs,
//      leaving stopped vehicles stranded at extrapolated overshoot. Fixed with a smooth 120ms cubic
//      settle back to confirmed server rec.position/rotation and a clean m_dword10 = 0 lock.
// 32-slot side-table ring for SimpleObjectNetworkable (remote vehicles & physics objects):
// Brings remote vehicles (and 1P gunner/passenger hulls on remote-driven vehicles) to full
// parity with enhanced infantry prediction:
//   - 32-slot (1,067ms) history ring: eliminates 4-slot underflows under Mode 2 adaptive interp
//   - Fritsch-Carlson clamped Cubic Hermite position + geodesic SLERP rotation interpolation
//   - Kinematic damped extrapolation + 300ms snap ceiling + 120ms cubic post-extrap settle
//   - +20ms server rewind-parity offset matching PhysicsNode::getLatencyCompensatedTransformation
//     (which shares SoldierPhysicsNode's verified -33.33ms m_latencyIndex off-by-one bug)
//   - 45ms visual-only discontinuity smoothing (clamped <= 1.5m; instant snap >= 6.0m teleports)
constexpr size_t kVehExtRingSize = 32;
constexpr size_t kVehExtTrackSlots = 128;

struct VehExtSnapshot {
    float timeMs = 0.0f;
    float pos[3] = {0.0f, 0.0f, 0.0f};
    float vel[3] = {0.0f, 0.0f, 0.0f};
    Quat4 rot = {0.0f, 0.0f, 0.0f, 1.0f};
};

struct VehExtTrack {
    void* netObjThis = nullptr;
    void* obj = nullptr;
    uint32_t lastUseSeq = 0;
    VehExtSnapshot ring[kVehExtRingSize] = {};
    uint32_t count = 0;
    uint32_t head = 0;
    float newestTimeMs = -1e9f;

    bool hasPrevOut = false;
    float prevOutPos[3] = {0.0f, 0.0f, 0.0f};
    float prevPredTimeMs = 0.0f;
    float errOffset[3] = {0.0f, 0.0f, 0.0f};
};

VehExtTrack g_vehExtTracks[kVehExtTrackSlots] = {};
uint32_t g_vehExtSeq = 0;

void resetVehExtTrack(VehExtTrack& tr, void* netObj, void* obj) {
    tr.netObjThis = netObj;
    tr.obj = obj;
    tr.count = 0;
    tr.head = 0;
    tr.newestTimeMs = -1e9f;
    tr.hasPrevOut = false;
    tr.errOffset[0] = tr.errOffset[1] = tr.errOffset[2] = 0.0f;
}

VehExtTrack* findOrAllocVehExtTrack(void* netObjThis, void* obj) {
    ++g_vehExtSeq;
    VehExtTrack* freeSlot = nullptr;
    VehExtTrack* oldest = &g_vehExtTracks[0];
    for (auto& tr : g_vehExtTracks) {
        if (tr.netObjThis == netObjThis) {
            if (tr.obj != obj) resetVehExtTrack(tr, netObjThis, obj);
            tr.lastUseSeq = g_vehExtSeq;
            return &tr;
        }
        if (!tr.netObjThis && !freeSlot) freeSlot = &tr;
        if (tr.lastUseSeq < oldest->lastUseSeq) oldest = &tr;
    }
    VehExtTrack* chosen = freeSlot ? freeSlot : oldest;
    resetVehExtTrack(*chosen, netObjThis, obj);
    chosen->lastUseSeq = g_vehExtSeq;
    return chosen;
}

const VehExtSnapshot& vehExtAtOffset(const VehExtTrack& tr, uint32_t ageFromHead) {
    return tr.ring[(tr.head + kVehExtRingSize - (ageFromHead % kVehExtRingSize)) % kVehExtRingSize];
}

void pushVehExtSnapshot(VehExtTrack& tr, float t, const float* pos, const Quat4& rot) {
    if (!std::isfinite(t) || !isFiniteVec3(pos) || !isFiniteQuat(rot)) return;
    if (tr.count > 0 && t < tr.newestTimeMs - 500.0f) {
        resetVehExtTrack(tr, tr.netObjThis, tr.obj);
    }
    if (tr.count > 0 && t <= tr.newestTimeMs + 0.01f) return;

    // Derive spike-guarded finite-difference velocity against most recent clean prior sample
    float vx = 0.0f, vy = 0.0f, vz = 0.0f;
    constexpr float kMaxVehSpdSq = 600.0f * 600.0f;
    for (uint32_t age = 0u; age < tr.count; ++age) {
        const VehExtSnapshot& prev = vehExtAtOffset(tr, age);
        const float span = t - prev.timeMs;
        if (span < 5.0f) continue;
        if (span >= 500.0f) break;
        const float invSec = 1000.0f / span;
        const float candVx = (pos[0] - prev.pos[0]) * invSec;
        const float candVy = (pos[1] - prev.pos[1]) * invSec;
        const float candVz = (pos[2] - prev.pos[2]) * invSec;
        const float v2 = candVx * candVx + candVy * candVy + candVz * candVz;
        if (std::isfinite(v2) && v2 <= kMaxVehSpdSq) {
            vx = candVx; vy = candVy; vz = candVz;
        }
        break;
    }

    const uint32_t nextIdx = (tr.count == 0) ? 0u : ((tr.head + 1u) % kVehExtRingSize);
    auto& dst = tr.ring[nextIdx];
    dst.timeMs = t;
    dst.pos[0] = pos[0]; dst.pos[1] = pos[1]; dst.pos[2] = pos[2];
    dst.vel[0] = vx;     dst.vel[1] = vy;     dst.vel[2] = vz;
    dst.rot = rot;
    tr.head = nextIdx;
    if (tr.count < kVehExtRingSize) ++tr.count;
    tr.newestTimeMs = t;
}

void __fastcall hookSimpleObjPredict(void* netObjThis, void* /*edx*/, float now) {
    if (!netObjThis || !g_exeBase || !g_fnQuatToMat || !g_fnSetSleepinessRec || !std::isfinite(now)) {
        if (g_origSimpleObjPredict) g_origSimpleObjPredict(netObjThis, now);
        return;
    }

    auto* esi = static_cast<uint8_t*>(netObjThis);
    // Verified retail offsets relative to INetworkableObject* (0x0062F7DB..0x0062FC74):
    //   -0x34 m_networkableInfo, -0x20 m_forceFullUpdate, -0x18 m_count,
    //   -0x14 m_head, -0x10 m_tail, -0x04 m_next,
    //   +0x08 m_object, +0x0C m_keepAwakeByte, +0x10 m_dword10,
    //   +0x18 m_predictTime, +0x1C m_records (stride 0xBC = 188B)
    const uint32_t head = *reinterpret_cast<const uint32_t*>(esi - 0x14) & 3u;
    *reinterpret_cast<uint32_t*>(esi - 0x04) = head; // m_next = m_head (always before gates)

    if (*(esi - 0x20) != 0) { // m_forceFullUpdate
        return;
    }

    uint8_t* obj = *reinterpret_cast<uint8_t**>(esi + 0x08);
    uint8_t* recordsBase = *reinterpret_cast<uint8_t**>(esi + 0x1C);
    void* netInfo = *reinterpret_cast<void**>(esi - 0x34);
    uint8_t* netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
    if (!obj || !recordsBase || !netInfo || !netMgr) {
        if (g_origSimpleObjPredict) g_origSimpleObjPredict(netObjThis, now);
        return;
    }

    auto** infoVt = *reinterpret_cast<void***>(netInfo);
    using FnGetMode = uint32_t(__thiscall*)(void*);
    uint32_t mode = reinterpret_cast<FnGetMode>(infoVt[0x24 / 4])(netInfo);
    const uint32_t globalMode = *reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_GlobalPredModeOff);
    if (mode == 1u && globalMode == 2u) {
        mode = 2u;
    }
    if (mode != 1u) {
        // Delegate PMNone (0) and disabled/other modes verbatim to retail
        if (g_origSimpleObjPredict) g_origSimpleObjPredict(netObjThis, now);
        return;
    }

    auto recPtr = [recordsBase](uint32_t idx) -> uint8_t* {
        return recordsBase + static_cast<size_t>(idx & 3u) * 0xBCu;
    };
    auto recTime = [&](uint32_t idx) -> float {
        return *reinterpret_cast<const float*>(recPtr(idx) + 0x00);
    };
    auto recPos = [&](uint32_t idx) -> const float* {
        return reinterpret_cast<const float*>(recPtr(idx) + 0x0C);
    };
    auto recRot = [&](uint32_t idx) -> Quat4 {
        return *reinterpret_cast<const Quat4*>(recPtr(idx) + 0x18);
    };

    uint8_t* rec = recPtr(head);
    uint8_t* comp = *reinterpret_cast<uint8_t**>(obj + 0x44);

    // Reconcile physics sleepiness identically to retail (0x0062F801..0x0062F85E)
    bool compMobile = false;
    void** compVt = nullptr;
    if (comp) {
        compVt = *reinterpret_cast<void***>(comp);
        compMobile = reinterpret_cast<FnPhysNodeIsMobile>(compVt[0x130 / 4])(comp);
        if (compMobile) {
            if (*(rec + 0x9C) != 0 || *(esi + 0x0C) != 0) {
                const int sleepiness = reinterpret_cast<FnPhysNodeGetInt>(compVt[0x124 / 4])(comp);
                if (sleepiness != -1) {
                    g_fnSetSleepinessRec(obj, -1);
                }
            } else {
                reinterpret_cast<FnPhysNodeVoid>(compVt[0x12C / 4])(comp);
            }
        }
    }

    const uint32_t count = *reinterpret_cast<const uint32_t*>(esi - 0x18);
    const uint32_t interpMsU32 = *reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
    const float extrapMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff));
    const float effectiveExtrapMs = std::max(extrapMs, 300.0f);

    // Server PhysicsNode::getLatencyCompensatedTransformation shares SoldierPhysicsNode's
    // -33.33ms m_latencyIndex off-by-one bug + BF2FrameInterpolator's -16.7ms half-tick lag.
    const double rewindParityMs = (interpMsU32 > 34u) ? 20.0 : 0.0;
    const float predictTime = static_cast<float>(
        static_cast<double>(now) - static_cast<double>(interpMsU32) + rewindParityMs);
    *reinterpret_cast<float*>(esi + 0x18) = predictTime; // m_predictTime

    if (!std::isfinite(predictTime) || count == 0u || count > 4u) return;

    // Ingest retail 4-slot ring oldest -> newest into 32-slot side ring
    VehExtTrack* tr = findOrAllocVehExtTrack(netObjThis, obj);
    uint32_t order[4] = {};
    uint32_t nValid = 0;
    for (uint32_t step = count; step > 0u; --step) {
        const uint32_t idx = (head + 4u - (step - 1u)) & 3u;
        if (std::isfinite(recTime(idx))) order[nValid++] = idx;
    }
    for (uint32_t a = 1; a < nValid; ++a) {
        uint32_t key = order[a];
        float kt = recTime(key);
        int b = static_cast<int>(a) - 1;
        while (b >= 0 && recTime(order[b]) > kt) {
            order[b + 1] = order[b];
            --b;
        }
        order[b + 1] = key;
    }
    for (uint32_t k = 0; k < nValid; ++k) {
        pushVehExtSnapshot(*tr, recTime(order[k]), recPos(order[k]), recRot(order[k]));
    }
    if (tr->count == 0u) return;

    const VehExtSnapshot& newest = vehExtAtOffset(*tr, 0u);

    // Derive spike-guarded velocity & clean previous sample from 32-slot ring
    float* velDst = reinterpret_cast<float*>(rec + 0x38);
    velDst[0] = newest.vel[0];
    velDst[1] = newest.vel[1];
    velDst[2] = newest.vel[2];

    const VehExtSnapshot* validPrev = nullptr;
    float validPrevSpan = 0.0f;
    constexpr float kMinVelSpanMs = 5.0f;
    if (tr->count >= 2u) {
        bool sawBunched = false;
        for (uint32_t age = 1u; age < tr->count; ++age) {
            const VehExtSnapshot& cand = vehExtAtOffset(*tr, age);
            const float span = newest.timeMs - cand.timeMs;
            if (span > 0.0f && span < kMinVelSpanMs) {
                sawBunched = true;
                continue;
            }
            if (span >= kMinVelSpanMs && span < 500.0f) {
                validPrev = &cand;
                validPrevSpan = span;
                break;
            }
            if (span >= 500.0f) break;
        }
        if (sawBunched) g_vehicleVelClamps.fetch_add(1, std::memory_order_relaxed);
    }

    // Mirror retail physics node motion updates (0x0062F961..0x0062FA3B)
    if (comp && compMobile) {
        const float zero[3] = {0.0f, 0.0f, 0.0f};
        reinterpret_cast<FnPhysNodeSetVec3>(compVt[0x64 / 4])(comp, velDst);
        reinterpret_cast<FnPhysNodeSetVec3>(compVt[0x74 / 4])(comp, zero);
        reinterpret_cast<FnPhysNodeSetVec3>(compVt[0x68 / 4])(comp, reinterpret_cast<const float*>(rec + 0x5C));
        reinterpret_cast<FnPhysNodeSetVec3>(compVt[0x78 / 4])(comp, zero);
        reinterpret_cast<FnPhysNodeSetVec3>(compVt[0x80 / 4])(comp, zero);
        reinterpret_cast<FnPhysNodeSetVec3>(compVt[0x7C / 4])(comp, zero);
    }

    float outPos[3] = {newest.pos[0], newest.pos[1], newest.pos[2]};
    Quat4 outRot = newest.rot;
    int32_t outPredState = 0;
    bool skipIdleWrite = false;

    if (predictTime <= newest.timeMs) {
        if (tr->count >= 2u) {
            const VehExtSnapshot& oldest = vehExtAtOffset(*tr, tr->count - 1u);
            if (predictTime < oldest.timeMs) {
                outPos[0] = oldest.pos[0];
                outPos[1] = oldest.pos[1];
                outPos[2] = oldest.pos[2];
                outRot = oldest.rot;
                outPredState = 2;
                g_vehicleUnderflows.fetch_add(1, std::memory_order_relaxed);
            } else {
                const VehExtSnapshot* loSnap = nullptr;
                const VehExtSnapshot* hiSnap = nullptr;
                for (uint32_t age = 0u; age + 1u < tr->count; ++age) {
                    const VehExtSnapshot& hi = vehExtAtOffset(*tr, age);
                    const VehExtSnapshot& lo = vehExtAtOffset(*tr, age + 1u);
                    if (lo.timeMs <= predictTime && predictTime <= hi.timeMs) {
                        loSnap = &lo;
                        hiSnap = &hi;
                        break;
                    }
                }
                if (loSnap && hiSnap) {
                    const float span = hiSnap->timeMs - loSnap->timeMs;
                    if (span > 0.0f && span < 500.0f) {
                        const float u = (span <= 1.0f) ? 1.0f : std::clamp((predictTime - loSnap->timeMs) / span, 0.0f, 1.0f);
                        const float dtSec = span * 0.001f;
                        const float dpx = hiSnap->pos[0] - loSnap->pos[0];
                        const float dpy = hiSnap->pos[1] - loSnap->pos[1];
                        const float dpz = hiSnap->pos[2] - loSnap->pos[2];
                        const float distSq = dpx * dpx + dpy * dpy + dpz * dpz;

                        outRot = slerpQuat(loSnap->rot, hiSnap->rot, u);
                        // Fritsch-Carlson clamped Cubic Hermite for smooth vehicle curves & suspension
                        if (distSq < 100.0f && dtSec >= 0.015f) {
                            const float u2 = u * u;
                            const float u3 = u2 * u;
                            const float h00 = 2.0f * u3 - 3.0f * u2 + 1.0f;
                            const float h10 = u3 - 2.0f * u2 + u;
                            const float h01 = -2.0f * u3 + 3.0f * u2;
                            const float h11 = u3 - u2;
                            auto clampT = [](float vDt, float dp) -> float {
                                if (std::fabs(dp) < 1e-4f || vDt * dp <= 0.0f) return 0.0f;
                                const float maxT = 2.2f * std::fabs(dp);
                                return std::clamp(vDt, -maxT, maxT);
                            };
                            for (int a = 0; a < 3; ++a) {
                                const float dp = hiSnap->pos[a] - loSnap->pos[a];
                                const float m0 = clampT(loSnap->vel[a] * dtSec, dp);
                                const float m1 = clampT(hiSnap->vel[a] * dtSec, dp);
                                outPos[a] = h00 * loSnap->pos[a] + h10 * m0 + h01 * hiSnap->pos[a] + h11 * m1;
                            }
                            g_vehicleHermiteInterps.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            outPos[0] = loSnap->pos[0] + dpx * u;
                            outPos[1] = loSnap->pos[1] + dpy * u;
                            outPos[2] = loSnap->pos[2] + dpz * u;
                        }
                        outPredState = 2;
                        g_vehicleInterps.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
    } else {
        // Extrapolation with deceleration damping + 300ms snap ceiling + 120ms cubic settle
        const float over = predictTime - newest.timeMs;
        const float baseSpan = validPrev ? std::clamp(validPrevSpan, 33.0f, 100.0f) : 50.0f;
        bool decelerating = false;
        if (validPrev && validPrevSpan >= 20.0f) {
            const float curSpd2 = velDst[0] * velDst[0] + velDst[1] * velDst[1] + velDst[2] * velDst[2];
            const float prevSpd2 = validPrev->vel[0] * validPrev->vel[0] +
                                   validPrev->vel[1] * validPrev->vel[1] +
                                   validPrev->vel[2] * validPrev->vel[2];
            if (prevSpd2 > 4.0f && curSpd2 < prevSpd2 * 0.72f) {
                decelerating = true;
            }
        }
        auto dampedMs = [&](float dtMs) -> float {
            if (decelerating) {
                constexpr float kTauDecelMs = 75.0f;
                return kTauDecelMs * (1.0f - std::exp(-dtMs / kTauDecelMs));
            }
            const float d = (dtMs <= baseSpan) ? dtMs : (baseSpan + (dtMs - baseSpan) * 0.55f);
            return std::min(d, effectiveExtrapMs);
        };

        constexpr float kSettleMs = 120.0f;
        if (over <= effectiveExtrapMs) {
            const float effMs = dampedMs(over);
            const float dtSec = effMs * 0.001f;
            outPos[0] = newest.pos[0] + velDst[0] * dtSec;
            outPos[1] = newest.pos[1] + velDst[1] * dtSec;
            outPos[2] = newest.pos[2] + velDst[2] * dtSec;
            bool didRot = false;
            if (validPrev && validPrevSpan >= kMinVelSpanMs) {
                const float rotFrac = std::min(effMs / validPrevSpan, 1.5f);
                outRot = extrapolateQuat(validPrev->rot, newest.rot, rotFrac, 0.45f, didRot);
            }
            outPredState = 1;
            g_vehicleExtraps.fetch_add(1, std::memory_order_relaxed);
            if (didRot) g_vehicleRotExtraps.fetch_add(1, std::memory_order_relaxed);
        } else if (over < effectiveExtrapMs + kSettleMs) {
            const float peakEffMs = dampedMs(effectiveExtrapMs);
            const float u = std::clamp(1.0f - (over - effectiveExtrapMs) / kSettleMs, 0.0f, 1.0f);
            const float smooth = u * u * (3.0f - 2.0f * u);
            const float effMs = peakEffMs * smooth;
            const float dtSec = effMs * 0.001f;
            outPos[0] = newest.pos[0] + velDst[0] * dtSec;
            outPos[1] = newest.pos[1] + velDst[1] * dtSec;
            outPos[2] = newest.pos[2] + velDst[2] * dtSec;
            bool didRot = false;
            if (validPrev && validPrevSpan >= kMinVelSpanMs) {
                const float rotFrac = std::min(effMs / validPrevSpan, 1.5f);
                outRot = extrapolateQuat(validPrev->rot, newest.rot, rotFrac, 0.45f, didRot);
            }
            outPredState = 1;
            g_vehicleSettles.fetch_add(1, std::memory_order_relaxed);
        } else {
            auto* predState = reinterpret_cast<int32_t*>(esi + 0x10);
            if (*predState == 0 &&
                std::fabs(tr->errOffset[0]) + std::fabs(tr->errOffset[1]) + std::fabs(tr->errOffset[2]) < 0.002f) {
                skipIdleWrite = true;
            } else {
                g_vehicleSettles.fetch_add(1, std::memory_order_relaxed);
            }
            outPredState = 0;
        }
    }

    if (skipIdleWrite) return;

    // Smooth visual-only decay on non-teleport correction discontinuities (45ms tau)
    if (tr->hasPrevOut) {
        const float stepDtMs = std::clamp(predictTime - tr->prevPredTimeMs, 1.0f, 100.0f);
        const float jx = outPos[0] - tr->prevOutPos[0];
        const float jy = outPos[1] - tr->prevOutPos[1];
        const float jz = outPos[2] - tr->prevOutPos[2];
        const float jDist = std::sqrt(jx * jx + jy * jy + jz * jz);
        const float curSpd = std::sqrt(velDst[0] * velDst[0] + velDst[1] * velDst[1] + velDst[2] * velDst[2]);
        const float maxPhysStep = std::max(curSpd * 1.35f, 8.0f) * (stepDtMs * 0.001f) + 0.12f;
        if (jDist >= 6.0f) {
            tr->errOffset[0] = tr->errOffset[1] = tr->errOffset[2] = 0.0f;
        } else if (jDist > maxPhysStep) {
            const float excessFrac = (jDist - maxPhysStep) / jDist;
            tr->errOffset[0] -= jx * excessFrac;
            tr->errOffset[1] -= jy * excessFrac;
            tr->errOffset[2] -= jz * excessFrac;
            const float eMag = std::sqrt(tr->errOffset[0] * tr->errOffset[0] +
                                         tr->errOffset[1] * tr->errOffset[1] +
                                         tr->errOffset[2] * tr->errOffset[2]);
            if (eMag > 1.5f) {
                const float sc = 1.5f / eMag;
                tr->errOffset[0] *= sc;
                tr->errOffset[1] *= sc;
                tr->errOffset[2] *= sc;
            }
            g_vehicleErrSmooths.fetch_add(1, std::memory_order_relaxed);
        }
        const float decay = std::exp(-stepDtMs / 45.0f);
        tr->errOffset[0] *= decay;
        tr->errOffset[1] *= decay;
        tr->errOffset[2] *= decay;
        if (std::fabs(tr->errOffset[0]) + std::fabs(tr->errOffset[1]) + std::fabs(tr->errOffset[2]) < 0.002f) {
            tr->errOffset[0] = tr->errOffset[1] = tr->errOffset[2] = 0.0f;
        }
    }

    const float finalPos[3] = {
        outPos[0] + tr->errOffset[0],
        outPos[1] + tr->errOffset[1],
        outPos[2] + tr->errOffset[2],
    };
    tr->prevOutPos[0] = finalPos[0];
    tr->prevOutPos[1] = finalPos[1];
    tr->prevOutPos[2] = finalPos[2];
    tr->prevPredTimeMs = predictTime;
    tr->hasPrevOut = true;

    applyObjectTransform(obj, outRot, finalPos);
    *reinterpret_cast<int32_t*>(esi + 0x10) = outPredState;
}

// GenericProjectileNetworkable::predict (0x00637120, thisPtr = INetworkableObject* at +0x3C):
// Fixes TWO runtime bugs (paired with 6-byte NOP at 0x00637691 removing bogus newest-prev<500 check):
//   1. Ring-underflow forward warp: clamps `now` to the oldest ring sample when predictTime < tail,
//      preventing 100-200ms forward warps on rockets, shells, grenades, and ATGMs while preserving
//      localProjectile blend initialization (`m_predictTime` at esi + 0x1C).
//   2. Sub-5ms packet-bunching velocity spike during extrapolation: substitutes the most recent
//      earlier ring sample with 5ms <= span < 500ms (or zeroes deltaTime) during g_origProjPredict
//      and restores `prev` immediately after.
void __fastcall hookProjectilePredict(void* netObjThis, void* /*edx*/, float now) {
    if (!g_origProjPredict) return;
    if (!netObjThis || !g_exeBase || !std::isfinite(now)) {
        g_origProjPredict(netObjThis, now);
        return;
    }

    auto* esi = static_cast<uint8_t*>(netObjThis);
    // Verified retail offsets relative to INetworkableObject* (0x0063712B..0x006376C5):
    //   -0x34 m_networkableInfo, -0x20 m_forceFullUpdate, -0x18 m_count,
    //   -0x14 m_head, -0x10 m_tail, +0x18 m_records (stride 0x50 = 80B), +0x1C m_predictTime
    if (*(esi - 0x20) != 0) {
        g_origProjPredict(netObjThis, now);
        return;
    }

    void* netInfo = *reinterpret_cast<void**>(esi - 0x34);
    uint8_t* records = *reinterpret_cast<uint8_t**>(esi + 0x18);
    uint8_t* netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
    const uint32_t count = *reinterpret_cast<const uint32_t*>(esi - 0x18);
    const uint32_t head = *reinterpret_cast<const uint32_t*>(esi - 0x14);
    const uint32_t tail = *reinterpret_cast<const uint32_t*>(esi - 0x10);
    if (!netInfo || !records || !netMgr || count < 2u || count > 4u || head >= 4u || tail >= 4u) {
        g_origProjPredict(netObjThis, now);
        return;
    }

    auto** infoVt = *reinterpret_cast<void***>(netInfo);
    using FnGetMode = uint32_t(__thiscall*)(void*);
    if (reinterpret_cast<FnGetMode>(infoVt[0x24 / 4])(netInfo) != 1u) {
        g_origProjPredict(netObjThis, now);
        return;
    }

    auto recPtr = [records](uint32_t idx) -> uint8_t* {
        return records + static_cast<size_t>(idx & 3u) * 0x50u;
    };
    auto recTime = [&](uint32_t idx) -> float {
        return *reinterpret_cast<const float*>(recPtr(idx) + 0x00);
    };

    const uint32_t interpMsU32 = *reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
    const float extrapMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff));
    const float newestTime = recTime(head);
    const double predictTime = static_cast<double>(now) - static_cast<double>(interpMsU32);

    if (std::isfinite(predictTime) && std::isfinite(newestTime)) {
        if (predictTime <= static_cast<double>(newestTime)) {
            float clampedNow = now;
            if (computeUnderflowClampedNow(now, interpMsU32, count, tail, head, recTime, clampedNow)) {
                auto* pPredictTime = reinterpret_cast<float*>(esi + 0x1C);
                const bool wasUninit = (*pPredictTime < 0.0f);
                g_origProjPredict(netObjThis, clampedNow);
                if (wasUninit && *pPredictTime == clampedNow) {
                    *pPredictTime = now;
                }
                g_projUnderflows.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        } else {
            const double over = predictTime - static_cast<double>(newestTime);
            const double effectiveExtrapMs = std::max<double>(static_cast<double>(extrapMs), 300.0);
            if (std::isfinite(over) && over <= effectiveExtrapMs) {
                uint8_t* prev = recPtr((head + 3u) & 3u);
                const float prevTime = *reinterpret_cast<const float*>(prev + 0x00);
                const float rawSpan = newestTime - prevTime;
                if (std::isfinite(rawSpan) && rawSpan > 0.0f && rawSpan < 5.0f) {
                    float savedPos[3];
                    auto* prevPos = reinterpret_cast<float*>(prev + 0x08);
                    savedPos[0] = prevPos[0];
                    savedPos[1] = prevPos[1];
                    savedPos[2] = prevPos[2];

                    bool foundClean = false;
                    for (uint32_t step = 2; step < count; ++step) {
                        const uint8_t* cand = recPtr((head + 4u - step) & 3u);
                        const float candTime = *reinterpret_cast<const float*>(cand + 0x00);
                        const float span = newestTime - candTime;
                        const float* candPos = reinterpret_cast<const float*>(cand + 0x08);
                        if (std::isfinite(span) && span >= 5.0f && span < 500.0f && isFiniteVec3(candPos)) {
                            *reinterpret_cast<float*>(prev + 0x00) = candTime;
                            prevPos[0] = candPos[0];
                            prevPos[1] = candPos[1];
                            prevPos[2] = candPos[2];
                            foundClean = true;
                            break;
                        }
                    }
                    if (!foundClean) {
                        *reinterpret_cast<float*>(prev + 0x00) = newestTime; // zero velocity instead of 5000x spike
                    }

                    g_origProjPredict(netObjThis, now);

                    *reinterpret_cast<float*>(prev + 0x00) = prevTime;
                    prevPos[0] = savedPos[0];
                    prevPos[1] = savedPos[1];
                    prevPos[2] = savedPos[2];
                    g_projVelClamps.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            }
        }
    }

    g_origProjPredict(netObjThis, now);
}

// SoldierNetworkable::setPredictedState (0x0062CF90): retail overwrites remote soldier facing and
// look angles with un-interpolated update2 values and re-runs updateTransformation, snapping remote
// infantry at 20 Hz and discarding smooth yaw (while predict() also lacked 360-deg angle wrap).
void __fastcall hookSoldierSetPredState(void* thisPtr, void* /*edx*/, void* soldier,
                                        const void* update1, const void* update2, float fraction) {
    g_origSoldierSetPred(thisPtr, soldier, update1, update2, fraction);

    if (!soldier || !update1 || !update2 || !g_fnSoldierUpdateTrans || !g_fnSoldierUpdateCam) {
        return;
    }
    if (!(fraction >= 0.0f && fraction < 1.0f - 1e-6f)) {
        return;
    }

    const auto* u1 = static_cast<const uint8_t*>(update1);
    const auto* u2 = static_cast<const uint8_t*>(update2);
    auto* s = static_cast<uint8_t*>(soldier);

    // UPDATE offsets verified at 0x0062CFC5..0x0062CFE3:
    //   +0x44 facingDegrees       -> Soldier+0x224
    //   +0x48 lookLeftRightAngle  -> Soldier+0x240
    //   +0x50 lookUpDownAngle     -> Soldier+0x238
    const float f0 = *reinterpret_cast<const float*>(u1 + 0x44);
    const float f1 = *reinterpret_cast<const float*>(u2 + 0x44);
    const float lr0 = *reinterpret_cast<const float*>(u1 + 0x48);
    const float lr1 = *reinterpret_cast<const float*>(u2 + 0x48);
    const float ud0 = *reinterpret_cast<const float*>(u1 + 0x50);
    const float ud1 = *reinterpret_cast<const float*>(u2 + 0x50);

    if (!isFiniteAngle(f0) || !isFiniteAngle(f1) ||
        !isFiniteAngle(lr0) || !isFiniteAngle(lr1) ||
        !isFiniteAngle(ud0) || !isFiniteAngle(ud1)) {
        return;
    }

    if (f0 == f1 && lr0 == lr1 && ud0 == ud1) {
        return; // Unchanged angles; retail already applied exact angles and pose
    }

    bool wrapped = false;
    const float diff = wrapAngleDiff180(f1 - f0, wrapped);
    *reinterpret_cast<float*>(s + 0x224) = wrapAngle180(f0 + diff * fraction);
    *reinterpret_cast<float*>(s + 0x240) = lr0 + (lr1 - lr0) * fraction;
    *reinterpret_cast<float*>(s + 0x238) = ud0 + (ud1 - ud0) * fraction;

    g_fnSoldierUpdateTrans(soldier);
    g_fnSoldierUpdateCam(soldier);

    g_remoteSoldierInterps.fetch_add(1, std::memory_order_relaxed);
    if (wrapped) {
        g_remoteSoldierSeamWraps.fetch_add(1, std::memory_order_relaxed);
    }
}

// ---------------------------------------------------------------------------
// Layer 1 & Layer 2 Helpers (Local Soldier Recoil Replay & Visual Snap Smoothing)
// ---------------------------------------------------------------------------

void* getLocalHumanPlayerNet() {
    if (!g_exeBase) return nullptr;
    void* pm = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_PlayerManager);
    if (!pm) return nullptr;
    auto** vt = *reinterpret_cast<void***>(pm);
    using FnGetLocal = void*(__thiscall*)(void*);
    return reinterpret_cast<FnGetLocal>(vt[0x30 / 4])(pm);
}

bool isPlayerAliveNet(void* player) {
    if (!player) return false;
    auto** vt = *reinterpret_cast<void***>(player);
    using FnGetBool = uint8_t(__thiscall*)(void*);
    return reinterpret_cast<FnGetBool>(vt[0x68 / 4])(player) != 0;
}

void* getPlayerVehicleNet(void* player) {
    if (!player) return nullptr;
    auto** vt = *reinterpret_cast<void***>(player);
    using FnGetPtr = void*(__thiscall*)(void*);
    return reinterpret_cast<FnGetPtr>(vt[0x44 / 4])(player);
}

void* getPlayerDefaultVehicleNet(void* player) {
    if (!player) return nullptr;
    auto** vt = *reinterpret_cast<void***>(player);
    using FnGetPtr = void*(__thiscall*)(void*);
    return reinterpret_cast<FnGetPtr>(vt[0xA0 / 4])(player);
}

void* getPlayerActionBufferNet(void* player) {
    if (!player) return nullptr;
    auto** vt = *reinterpret_cast<void***>(player);
    using FnGetPtr = void*(__thiscall*)(void*);
    return reinterpret_cast<FnGetPtr>(vt[0x94 / 4])(player);
}

void* getPlayerCameraObjNet(void* player) {
    if (!player || !g_exeBase) return nullptr;
    auto** vt = *reinterpret_cast<void***>(player);
    using FnGetPtr = void*(__thiscall*)(void*);
    void* cam = reinterpret_cast<FnGetPtr>(vt[0x17C / 4])(player);
    if (!cam) return nullptr;
    const uint32_t iidObj = *reinterpret_cast<const uint32_t*>(g_exeBase + proffsets::exe::kGlobal_IID_IObject);
    auto** camVt = *reinterpret_cast<void***>(cam);
    using FnQI = void*(__thiscall*)(void*, uint32_t);
    return reinterpret_cast<FnQI>(camVt[0x0C / 4])(cam, iidObj);
}

int32_t getCurrentInputIndexNet() {
    if (!g_exeBase) return -1;
    void* game = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_GameClient);
    if (!game) return -1;
    auto** vt = *reinterpret_cast<void***>(game);
    using FnGetIdx = int32_t(__thiscall*)(void*);
    return reinterpret_cast<FnGetIdx>(vt[0x68 / 4])(game);
}

int32_t getGameStatusNet() {
    if (!g_exeBase) return 0;
    void* gl = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_GameLogic);
    if (!gl) return 0;
    auto** vt = *reinterpret_cast<void***>(gl);
    using FnGetStatus = int32_t(__thiscall*)(void*);
    return reinterpret_cast<FnGetStatus>(vt[0x158 / 4])(gl);
}

uint32_t getWorldTickCountNet() {
    if (!g_exeBase) return 0;
    return *reinterpret_cast<const uint32_t*>(g_exeBase + proffsets::exe::kGlobal_WorldPrefTickCount);
}

void* getSoldierActiveRecoilFace(void* soldier) {
    if (!soldier || !g_exeBase) return nullptr;
    auto* sb = static_cast<uint8_t*>(soldier);
    // Verify template classId == CID_SoldierTemplate
    void* tmpl = *reinterpret_cast<void* const*>(sb + 0x14);
    if (!tmpl) return nullptr;
    auto** tVt = *reinterpret_cast<void***>(tmpl);
    using FnGetCid = uint32_t(__thiscall*)(void*);
    const uint32_t cidSoldier = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_CID_SoldierTemplate);
    if (reinterpret_cast<FnGetCid>(tVt[0x10 / 4])(tmpl) != cidSoldier) return nullptr;

    // Matches Soldier::getYawRecoil (0x005A5F40): activeItemIndex at +0x1E0,
    // IItemContainerObject face at +0x158 (getItem vslot +0x14),
    // IWeaponObject via queryInterface(IID_IWeaponObject), m_recoilComp at +0x28 (0x005E08E0).
    const int32_t activeIdx = *reinterpret_cast<const int32_t*>(sb + 0x1E0);
    if (activeIdx < 0) return nullptr;
    void* itemContainer = sb + 0x158;
    auto** icVt = *reinterpret_cast<void***>(itemContainer);
    using FnGetItem = void*(__thiscall*)(void*, int32_t);
    void* item = reinterpret_cast<FnGetItem>(icVt[0x14 / 4])(itemContainer, activeIdx);
    if (!item) return nullptr;

    const uint32_t iidWeapon = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_IID_IWeaponObject);
    auto** itemVt = *reinterpret_cast<void***>(item);
    using FnQI = void*(__thiscall*)(void*, uint32_t);
    void* weaponFace = reinterpret_cast<FnQI>(itemVt[0x0C / 4])(item, iidWeapon);
    if (!weaponFace) return nullptr;
    return *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(weaponFace) + 0x28);
}

void resolveRhooksRecoilCacheOnce(bool finalCheck) {
    if (g_rhooksCacheChecked || !g_exeBase) return;

    const uint8_t* callSite = reinterpret_cast<const uint8_t*>(
        g_exeBase + proffsets::exe::kCallSite_Recoil_PitchCall);
    if (!isReadable(callSite, 5) || callSite[0] != 0xE8) {
        if (finalCheck) g_rhooksCacheChecked = true;
        return;
    }

    int32_t rel = 0;
    std::memcpy(&rel, callSite + 1, sizeof(rel));
    const uintptr_t targetAddr = reinterpret_cast<uintptr_t>(callSite + 5) + static_cast<intptr_t>(rel);
    const uintptr_t vanillaAddr = g_exeBase + proffsets::exe::kFn_SoldierRecoil_GetRecoil;
    if (targetAddr == vanillaAddr) {
        // Vanilla BF2 path (or rhooks.dll hasn't patched yet; retry once on first replay if !finalCheck)
        if (finalCheck) g_rhooksCacheChecked = true;
        return;
    }

    g_rhooksCacheChecked = true;

    // Verify rhooks.dll getRecoil replacement at +0xD0 (0x10005250 - 0x10005180):
    //   BA <pitchCache:4>   mov edx, &pitchCache[32]
    //   B8 <yawCache:4>     mov eax, &yawCache[32]
    //   0F 44 C2            cmove eax, edx
    const uint8_t* probe = reinterpret_cast<const uint8_t*>(targetAddr + 0xD0);
    if (!isReadable(probe, 13)) return;
    if (probe[0] != 0xBA || probe[5] != 0xB8 ||
        probe[10] != 0x0F || probe[11] != 0x44 || probe[12] != 0xC2) {
        if (g_logFn) {
            g_logFn("fix_recoil_replay: rhooks recoil hook detected at 0x%08X but cache signature unrecognized; skipping cache sync",
                    static_cast<unsigned>(targetAddr));
        }
        return;
    }

    uintptr_t pitchAddr = 0;
    uintptr_t yawAddr = 0;
    std::memcpy(&pitchAddr, probe + 1, sizeof(pitchAddr));
    std::memcpy(&yawAddr, probe + 6, sizeof(yawAddr));
    auto* pitchPtr = reinterpret_cast<float*>(pitchAddr);
    auto* yawPtr = reinterpret_cast<float*>(yawAddr);
    if (!isReadable(pitchPtr, 32 * sizeof(float)) || !isReadable(yawPtr, 32 * sizeof(float))) {
        return;
    }

    g_rhooksPitchCache = pitchPtr;
    g_rhooksYawCache = yawPtr;
    if (g_logFn) {
        g_logFn("fix_recoil_replay: synced with rhooks recoil cache (pitch=%p yaw=%p)",
                static_cast<void*>(g_rhooksPitchCache), static_cast<void*>(g_rhooksYawCache));
    }
}

void resetRecoilShotHistory(void* newComp) {
    g_recoilTrackedComp = newComp;
    for (auto& s : g_recoilShots) {
        s = RecoilShotRecord{};
    }
}

// Find newest recorded shot whose aligned m_recoilTicks[i] <= queryTick (within 32 ticks).
const RecoilShotRecord* findActiveShotForTick(const uint32_t* recoilTicks, uint32_t queryTick) {
    const RecoilShotRecord* best = nullptr;
    for (int i = 0; i < 10; ++i) {
        const RecoilShotRecord& rec = g_recoilShots[i];
        if (!rec.valid) continue;
        const uint32_t shotTick = recoilTicks[i];
        const uint32_t age = queryTick - shotTick; // unsigned wrap filters future ticks
        if (age >= 32u) continue;
        if (!best || rec.fireInputIndex > best->fireInputIndex) {
            best = &rec;
        }
    }
    return best;
}

// SoldierBasedRecoilComp::postFire (0x006092B0): record each local soldier shot keyed by inputIndex
// so GameClient::handleControlObjectState can remap m_recoilTicks[] and rhooks' 32-tick cache onto
// exact server-aligned ticks when network jitter shifts WorldPref::mTickCount.
void __fastcall hookRecoilPostFire(void* recoilFace, void* /*edx*/, void* event) {
    int32_t oldIdx = -1;
    uint32_t oldTick = 0;
    if (recoilFace) {
        auto* rf = static_cast<const uint8_t*>(recoilFace);
        oldIdx = *reinterpret_cast<const int32_t*>(rf + 0x78);
        if (oldIdx >= 0 && oldIdx < 10) {
            oldTick = *reinterpret_cast<const uint32_t*>(rf + 0x50 + static_cast<size_t>(oldIdx) * 4u);
        }
    }

    g_origRecoilPostFire(recoilFace, event);

    if (!recoilFace || !g_exeBase) return;
    auto* rf = static_cast<const uint8_t*>(recoilFace);
    const int32_t newIdx = *reinterpret_cast<const int32_t*>(rf + 0x78);
    if (newIdx < 0 || newIdx >= 10) return;
    const uint32_t newTick = *reinterpret_cast<const uint32_t*>(rf + 0x50 + static_cast<size_t>(newIdx) * 4u);
    if (newIdx == oldIdx && newTick == oldTick) return;

    void* localPlayer = getLocalHumanPlayerNet();
    if (!localPlayer) return;
    void* localDefVeh = getPlayerDefaultVehicleNet(localPlayer);
    void* localVeh = getPlayerVehicleNet(localPlayer);
    if (!localDefVeh && !localVeh) return;

    // Walk m_initObject (recoilFace - 0x04) parent chain to verify this shot belongs to the local player
    void* ownerObj = *reinterpret_cast<void* const*>(rf - 0x04);
    bool isLocal = false;
    for (int hop = 0; hop < 8 && ownerObj; ++hop) {
        if (ownerObj == localDefVeh || ownerObj == localVeh) {
            isLocal = true;
            break;
        }
        ownerObj = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(ownerObj) + 0x28);
    }
    if (!isLocal) return;

    // Record active recoil window so Layer 2 aim snap smoothing only runs on real post-fire
    // recoil reconciliations (never introducing post-stop aim drift during non-firing mouse look).
    LARGE_INTEGER shotLi{};
    QueryPerformanceCounter(&shotLi);
    if (g_visQpcFreq <= 0) {
        LARGE_INTEGER freqLi{};
        QueryPerformanceFrequency(&freqLi);
        g_visQpcFreq = (freqLi.QuadPart > 0) ? freqLi.QuadPart : 1;
    }
    g_lastRecoilShotQpc = shotLi.QuadPart;
    g_lastRecoilShotSoldier = (localVeh && localVeh == localDefVeh) ? localVeh : localDefVeh;

    if (!g_cfg.fixRecoilReplay) return;

    const int32_t fireIdx = getCurrentInputIndexNet();
    const float pitchRecoil = *reinterpret_cast<const float*>(rf + 0x80);
    const float yawRecoil = *reinterpret_cast<const float*>(rf + 0x84);
    if (!std::isfinite(pitchRecoil) || !std::isfinite(yawRecoil)) return;

    if (g_recoilTrackedComp != recoilFace) {
        resetRecoilShotHistory(recoilFace);
    }
    RecoilShotRecord& rec = g_recoilShots[newIdx];
    rec.valid = true;
    rec.fireInputIndex = fireIdx;
    rec.pitchRecoil = pitchRecoil;
    rec.yawRecoil = yawRecoil;
    rec.serverTickLocked = false;
    rec.lockedServerTick = newTick;
    g_recoilShotsRecorded.fetch_add(1, std::memory_order_relaxed);
}

// Vanilla fallback (when rhooks.dll is absent): fix retail replay order inversion where
// handleInput(..., flags=4) reads m_pitchRecoil/m_yawRecoil BEFORE updateComponent(..., flags=4)
// recalculates them for the replayed shot tick.
float __fastcall hookRecoilGetRecoil(void* recoilBase, void* /*edx*/, float recoil) {
    if (g_inRecoilReplay && recoilBase) {
        void* recoilFace = static_cast<uint8_t*>(recoilBase) + 0x10;
        if (recoilFace == g_recoilTrackedComp) {
            const uint32_t tickNow = getWorldTickCountNet();
            const auto* ticks = reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(recoilBase) + 0x60);
            if (const RecoilShotRecord* best = findActiveShotForTick(ticks, tickNow)) {
                const uintptr_t retAddr = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
                const uintptr_t pitchRet = g_exeBase + proffsets::exe::kCallSite_Recoil_PitchCall + 5u;
                const uintptr_t yawRet = g_exeBase + proffsets::exe::kCallSite_Recoil_YawCall + 5u;
                if (retAddr == pitchRet) {
                    recoil = best->pitchRecoil;
                    g_recoilVanillaOverrides.fetch_add(1, std::memory_order_relaxed);
                } else if (retAddr == yawRet) {
                    recoil = best->yawRecoil;
                    g_recoilVanillaOverrides.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
    return g_origRecoilGetRecoil(recoilBase, recoil);
}

// GameClient::handleControlObjectState (0x004D4B30): align SoldierBasedRecoilComp::m_recoilTicks[]
// and rhooks.dll's 32-tick replay cache to the exact server-clock ticks of the unacked inputs about
// to be replayed, eliminating +/-31% / +/-55% recoil kick skips and double-applications on tick shifts.
bool __fastcall hookHandleControlObjectState(void* gameClientIface, void* /*edx*/, void* stream,
                                             uint32_t networkableId, int ackIndex,
                                             uint32_t serverTick, float deltaTime) {
    void* activeRecoilFace = nullptr;
    uint32_t replayCount = 0;

    if (g_cfg.fixRecoilReplay && g_exeBase && g_recoilTrackedComp && getGameStatusNet() == 1) {
        void* localPlayer = getLocalHumanPlayerNet();
        if (localPlayer) {
            void* soldier = getPlayerVehicleNet(localPlayer);
            void* liveRecoil = getSoldierActiveRecoilFace(soldier);
            if (!liveRecoil) {
                void* defVeh = getPlayerDefaultVehicleNet(localPlayer);
                if (defVeh && defVeh != soldier) {
                    liveRecoil = getSoldierActiveRecoilFace(defVeh);
                }
            }
            if (liveRecoil && liveRecoil == g_recoilTrackedComp) {
                activeRecoilFace = liveRecoil;
                void* actionBuf = getPlayerActionBufferNet(localPlayer);
                if (actionBuf && isReadable(actionBuf, 0x10)) {
                    const auto* ab = static_cast<const uint8_t*>(actionBuf);
                    const uint8_t* head = *reinterpret_cast<const uint8_t* const*>(ab + 0x04);
                    const uint32_t listSize = *reinterpret_cast<const uint32_t*>(ab + 0x08);

                    // Read-only walk matching ActionBuffer::removeOlderThanIndex(ackIndex) + popFront()
                    int32_t replayIndices[64];
                    if (head && listSize > 0 && listSize <= 256 && isReadable(head, 12)) {
                        const uint8_t* node = *reinterpret_cast<const uint8_t* const*>(head + 0x00);
                        if (node && node != head && isReadable(node, 12)) {
                            const int32_t frontIdx = *reinterpret_cast<const int32_t*>(node + 0x08);
                            uint32_t guard = 0;
                            if (ackIndex >= frontIdx) {
                                while (node && node != head && guard <= listSize) {
                                    if (!isReadable(node, 12)) { node = head; break; }
                                    if (*reinterpret_cast<const int32_t*>(node + 0x08) == ackIndex) break;
                                    node = *reinterpret_cast<const uint8_t* const*>(node + 0x00);
                                    ++guard;
                                }
                            }
                            if (node && node != head && isReadable(node, 12)) {
                                // `node` will be popped by popFront() (corresponds to serverTick);
                                // remaining nodes will replay at serverTick+1 .. serverTick+K.
                                node = *reinterpret_cast<const uint8_t* const*>(node + 0x00);
                                while (node && node != head && replayCount < 64 && guard <= listSize + 1) {
                                    if (!isReadable(node, 12)) break;
                                    replayIndices[replayCount++] = *reinterpret_cast<const int32_t*>(node + 0x08);
                                    node = *reinterpret_cast<const uint8_t* const*>(node + 0x00);
                                    ++guard;
                                }
                            }
                        }
                    }

                    auto* rf = static_cast<uint8_t*>(activeRecoilFace);
                    auto* recoilTicks = reinterpret_cast<uint32_t*>(rf + 0x50);

                    for (int slot = 0; slot < 10; ++slot) {
                        RecoilShotRecord& rec = g_recoilShots[slot];
                        if (!rec.valid) continue;

                        // Retire long-expired shot records (> 64 ticks behind ackIndex) or stale
                        // records left over after a map change / reconnect resets ackIndex to 0.
                        if ((ackIndex - rec.fireInputIndex) > 64 || (rec.fireInputIndex - ackIndex) > 256) {
                            rec.valid = false;
                            continue;
                        }

                        uint32_t alignedTick = recoilTicks[slot];
                        bool mapped = false;

                        for (uint32_t j = 0; j < replayCount; ++j) {
                            if (replayIndices[j] == rec.fireInputIndex) {
                                alignedTick = serverTick + j + 1u;
                                mapped = true;
                                break;
                            }
                        }

                        if (!mapped) {
                            if (rec.fireInputIndex == ackIndex) {
                                rec.serverTickLocked = true;
                                rec.lockedServerTick = serverTick;
                                alignedTick = serverTick;
                                mapped = true;
                            } else if (rec.fireInputIndex < ackIndex) {
                                if (!rec.serverTickLocked) {
                                    const uint32_t diff = static_cast<uint32_t>(ackIndex - rec.fireInputIndex);
                                    rec.lockedServerTick = serverTick - diff;
                                    rec.serverTickLocked = true;
                                }
                                alignedTick = rec.lockedServerTick;
                                mapped = true;
                            }
                        }

                        if (mapped && recoilTicks[slot] != alignedTick) {
                            recoilTicks[slot] = alignedTick;
                            g_recoilTickRemaps.fetch_add(1, std::memory_order_relaxed);
                        }
                    }

                    // Populate rhooks.dll's 32-tick replay cache for each tick about to be replayed
                    resolveRhooksRecoilCacheOnce(true);
                    if (g_rhooksPitchCache && g_rhooksYawCache && replayCount > 0) {
                        for (uint32_t step = 1; step <= replayCount; ++step) {
                            const uint32_t t = serverTick + step;
                            if (const RecoilShotRecord* best = findActiveShotForTick(recoilTicks, t)) {
                                g_rhooksPitchCache[t & 31u] = best->pitchRecoil;
                                g_rhooksYawCache[t & 31u] = best->yawRecoil;
                                g_recoilCacheSyncs.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                    }
                }
            }
        }
    }

    g_inRecoilReplay = (activeRecoilFace != nullptr);
    const bool ok = g_origHandleCtrlObjState(gameClientIface, stream, networkableId,
                                             ackIndex, serverTick, deltaTime);
    g_inRecoilReplay = false;

    // Ensure forward sim on the next tick sees the newest active shot's pitch/yaw recoil
    if (activeRecoilFace && replayCount > 0) {
        auto* rf = static_cast<uint8_t*>(activeRecoilFace);
        const auto* recoilTicks = reinterpret_cast<const uint32_t*>(rf + 0x50);
        const uint32_t endTick = serverTick + replayCount;
        if (const RecoilShotRecord* newest = findActiveShotForTick(recoilTicks, endTick)) {
            *reinterpret_cast<float*>(rf + 0x80) = newest->pitchRecoil;
            *reinterpret_cast<float*>(rf + 0x84) = newest->yawRecoil;
        }
    }

    return ok;
}

struct LocalSoldierSnapSample {
    bool valid = false;
    void* soldier = nullptr;
    float pitch = 0.0f;
    float yaw = 0.0f;
    float pos[3] = {0.0f, 0.0f, 0.0f};
};

bool trySampleLocalFootSoldier(LocalSoldierSnapSample& out) {
    out = LocalSoldierSnapSample{};
    if (!g_exeBase) return false;
    void* localPlayer = getLocalHumanPlayerNet();
    if (!localPlayer || !isPlayerAliveNet(localPlayer)) return false;

    void* vehicle = getPlayerVehicleNet(localPlayer);
    void* defVeh = getPlayerDefaultVehicleNet(localPlayer);
    if (!vehicle || vehicle != defVeh) return false; // On-foot only (excludes vehicle seats/turrets)

    const auto* sb = static_cast<const uint8_t*>(vehicle);
    if (*reinterpret_cast<void* const*>(sb + 0x28) != nullptr) return false; // Parented
    if (*reinterpret_cast<void* const*>(sb + 0x254) != nullptr) return false; // Ragdoll

    // Exclude ladders & ziplines (ISoldier::getLadderId +0x7C, getZiplineId +0x84)
    const uint32_t iidSoldier = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_IID_ISoldier);
    auto** objVt = *reinterpret_cast<void***>(vehicle);
    using FnQI = void*(__thiscall*)(void*, uint32_t);
    void* iSoldier = reinterpret_cast<FnQI>(objVt[0x0C / 4])(vehicle, iidSoldier);
    if (!iSoldier) return false;
    auto** solVt = *reinterpret_cast<void***>(iSoldier);
    using FnGetU32 = uint32_t(__thiscall*)(void*);
    if (reinterpret_cast<FnGetU32>(solVt[0x7C / 4])(iSoldier) != 0) return false; // ladderId
    if (reinterpret_cast<FnGetU32>(solVt[0x84 / 4])(iSoldier) != 0) return false; // ziplineId

    const float facing = *reinterpret_cast<const float*>(sb + 0x224);
    const float lookUpDown = *reinterpret_cast<const float*>(sb + 0x238);
    const float lookLeftRight = *reinterpret_cast<const float*>(sb + 0x240);
    if (!isFiniteAngle(facing) || !isFiniteAngle(lookUpDown) || !isFiniteAngle(lookLeftRight)) {
        return false;
    }

    using FnGetVec3 = const float*(__thiscall*)(void*);
    const float* absPos = reinterpret_cast<FnGetVec3>(objVt[0x68 / 4])(vehicle);
    if (!absPos || !std::isfinite(absPos[0]) || !std::isfinite(absPos[1]) || !std::isfinite(absPos[2])) {
        return false;
    }

    out.valid = true;
    out.soldier = vehicle;
    out.pitch = lookUpDown;
    out.yaw = facing + lookLeftRight;
    out.pos[0] = absPos[0];
    out.pos[1] = absPos[1];
    out.pos[2] = absPos[2];
    return true;
}

void clearVisualSnapError() {
    g_visErrPitch = 0.0f;
    g_visErrYaw = 0.0f;
    g_visLastSoldier = nullptr;
}

void clearVisualPosSnapError() {
    g_visPosErr[0] = g_visPosErr[1] = g_visPosErr[2] = 0.0f;
    g_visPosLastObj = nullptr;
    g_visPosLastIsVeh = false;
}

struct LocalPosSnapSample {
    bool valid = false;
    bool isVehicle = false;
    void* obj = nullptr; // unparented on-foot Soldier* OR driven/piloted root Vehicle*
    float pos[3] = {0.0f, 0.0f, 0.0f};
};

bool trySampleLocalControlObjectPos(LocalPosSnapSample& out) {
    out = LocalPosSnapSample{};
    if (!g_exeBase) return false;
    void* localPlayer = getLocalHumanPlayerNet();
    if (!localPlayer || !isPlayerAliveNet(localPlayer)) return false;
    void* veh = getPlayerVehicleNet(localPlayer);
    void* defVeh = getPlayerDefaultVehicleNet(localPlayer);
    if (!veh) return false;

    // Must be an unparented root control object (on-foot soldier OR driver/pilot vehicle root;
    // passengers/gunners in seat 2+ have m_parent != nullptr and are excluded here).
    const auto* vb = static_cast<const uint8_t*>(veh);
    if (*reinterpret_cast<void* const*>(vb + 0x28) != nullptr) return false;

    const bool isFootSoldier = (veh == defVeh);
    if (isFootSoldier) {
        if (*reinterpret_cast<void* const*>(vb + 0x254) != nullptr) return false; // ragdoll
        const uint32_t iidSoldier = *reinterpret_cast<const uint32_t*>(
            g_exeBase + proffsets::exe::kGlobal_IID_ISoldier);
        auto** objVt = *reinterpret_cast<void***>(veh);
        using FnQI = void*(__thiscall*)(void*, uint32_t);
        void* iSoldier = reinterpret_cast<FnQI>(objVt[0x0C / 4])(veh, iidSoldier);
        if (!iSoldier) return false;
        auto** solVt = *reinterpret_cast<void***>(iSoldier);
        using FnGetU32 = uint32_t(__thiscall*)(void*);
        if (reinterpret_cast<FnGetU32>(solVt[0x7C / 4])(iSoldier) != 0) return false; // ladder
        if (reinterpret_cast<FnGetU32>(solVt[0x84 / 4])(iSoldier) != 0) return false; // zipline
    } else {
        // Exclude FreeCamera / non-mobile stationary emplacements
        if (!*reinterpret_cast<void* const*>(vb + 0x44)) return false; // must have physicsNode
    }

    auto** objVt = *reinterpret_cast<void***>(veh);
    using FnGetVec3 = const float*(__thiscall*)(void*);
    const float* absPos = reinterpret_cast<FnGetVec3>(objVt[0x68 / 4])(veh);
    if (!absPos || !isFiniteVec3(absPos)) return false;

    out.valid = true;
    out.isVehicle = !isFootSoldier;
    out.obj = veh;
    out.pos[0] = absPos[0];
    out.pos[1] = absPos[1];
    out.pos[2] = absPos[2];
    return true;
}

// GhostManager::readControlObjectState (0x005B9860): measures net aim & 3D position reconciliation
// snaps across (setNetUpdate + handleControlObjectState) and feeds them into render-only decay
// offsets. Simulation state and outgoing PlayerAction packets are never modified.
bool __fastcall hookGhostReadControlObjectState(void* ghostMgr, void* /*edx*/, void* stream) {
    LocalSoldierSnapSample pre{};
    if (g_cfg.recoilSnapSmoothMs > 0) {
        trySampleLocalFootSoldier(pre);
    }
    LocalPosSnapSample prePos{};
    if (g_cfg.posSnapSmoothMs > 0) {
        trySampleLocalControlObjectPos(prePos);
    }

    const bool ok = g_origGhostReadCtrlState(ghostMgr, stream);

    if (g_cfg.posSnapSmoothMs > 0) {
        LocalPosSnapSample postPos{};
        trySampleLocalControlObjectPos(postPos);
        if (!prePos.valid || !postPos.valid || prePos.obj != postPos.obj ||
            prePos.isVehicle != postPos.isVehicle) {
            clearVisualPosSnapError();
            if (postPos.valid) {
                g_visPosLastObj = postPos.obj;
                g_visPosLastIsVeh = postPos.isVehicle;
            }
        } else {
            const float ex = prePos.pos[0] - postPos.pos[0];
            const float ey = prePos.pos[1] - postPos.pos[1];
            const float ez = prePos.pos[2] - postPos.pos[2];
            const float mag = std::sqrt(ex * ex + ey * ey + ez * ez);
            const float minThresh = postPos.isVehicle ? 0.03f : 0.02f;
            const float maxTeleport = postPos.isVehicle ? 8.0f : 3.5f;
            const float maxAccum = postPos.isVehicle ? 2.5f : 1.2f;
            if (!std::isfinite(mag) || mag > maxTeleport) {
                clearVisualPosSnapError();
                g_visPosLastObj = postPos.obj;
                g_visPosLastIsVeh = postPos.isVehicle;
            } else if (mag >= minThresh) {
                g_visPosErr[0] += ex;
                g_visPosErr[1] += ey;
                g_visPosErr[2] += ez;
                const float tot = std::sqrt(g_visPosErr[0] * g_visPosErr[0] +
                                            g_visPosErr[1] * g_visPosErr[1] +
                                            g_visPosErr[2] * g_visPosErr[2]);
                if (tot > maxAccum) {
                    const float sc = maxAccum / tot;
                    g_visPosErr[0] *= sc;
                    g_visPosErr[1] *= sc;
                    g_visPosErr[2] *= sc;
                }
                g_visPosLastObj = postPos.obj;
                g_visPosLastIsVeh = postPos.isVehicle;
                g_posSnapsSmoothed.fetch_add(1, std::memory_order_relaxed);
                if (postPos.isVehicle) g_posVehSnapsSmoothed.fetch_add(1, std::memory_order_relaxed);
                const uint32_t mm = static_cast<uint32_t>(mag * 1000.0f);
                uint32_t prevMax = g_posMaxSnapMm.load(std::memory_order_relaxed);
                while (mm > prevMax &&
                       !g_posMaxSnapMm.compare_exchange_weak(prevMax, mm, std::memory_order_relaxed)) {}
            }
        }
    }

    if (g_cfg.recoilSnapSmoothMs <= 0) return ok;

    LocalSoldierSnapSample post{};
    trySampleLocalFootSoldier(post);

    if (!pre.valid || !post.valid || pre.soldier != post.soldier) {
        clearVisualSnapError();
        if (post.valid) g_visLastSoldier = post.soldier;
        return ok;
    }

    // Only smooth aim reconciliations inside an active post-fire recoil window (<= 1.5s since
    // the local soldier's last SoldierBasedRecoilComp::postFire). Non-firing aim corrections
    // (packet jitter, prone turn clamps, vehicle exit) stay instant 1:1 with zero coasting.
    bool inRecoilWindow = false;
    if (g_lastRecoilShotQpc > 0 && g_lastRecoilShotSoldier == post.soldier) {
        LARGE_INTEGER nowLi{};
        QueryPerformanceCounter(&nowLi);
        if (g_visQpcFreq <= 0) {
            LARGE_INTEGER freqLi{};
            QueryPerformanceFrequency(&freqLi);
            g_visQpcFreq = (freqLi.QuadPart > 0) ? freqLi.QuadPart : 1;
        }
        const int64_t deltaQpc = nowLi.QuadPart - g_lastRecoilShotQpc;
        if (deltaQpc >= 0 &&
            static_cast<double>(deltaQpc) / static_cast<double>(g_visQpcFreq) <= 1.5) {
            inRecoilWindow = true;
        }
    }
    if (!inRecoilWindow) {
        g_visLastSoldier = post.soldier;
        return ok;
    }

    const float dx = post.pos[0] - pre.pos[0];
    const float dy = post.pos[1] - pre.pos[1];
    const float dz = post.pos[2] - pre.pos[2];
    if (dx * dx + dy * dy + dz * dz > 16.0f) { // > 4m teleport / respawn
        clearVisualSnapError();
        g_visLastSoldier = post.soldier;
        return ok;
    }

    bool wrapped = false;
    const float dPitch = pre.pitch - post.pitch;
    const float dYaw = wrapAngleDiff180(pre.yaw - post.yaw, wrapped);
    if (!std::isfinite(dPitch) || !std::isfinite(dYaw)) {
        clearVisualSnapError();
        return ok;
    }

    const float mag = std::hypot(dPitch, dYaw);
    if (mag > 12.0f) {
        // Large intentional rotation (spawn / teleport / admin force): snap immediately
        clearVisualSnapError();
        g_visLastSoldier = post.soldier;
        return ok;
    }

    if (mag >= 0.05f) {
        g_visErrPitch = std::clamp(g_visErrPitch + dPitch, -10.0f, 10.0f);
        g_visErrYaw = std::clamp(g_visErrYaw + dYaw, -10.0f, 10.0f);
        g_visLastSoldier = post.soldier;
        g_recoilSnapsSmoothed.fetch_add(1, std::memory_order_relaxed);

        const uint32_t mdeg = static_cast<uint32_t>(mag * 1000.0f);
        uint32_t prevMax = g_recoilMaxSnapMdeg.load(std::memory_order_relaxed);
        while (mdeg > prevMax &&
               !g_recoilMaxSnapMdeg.compare_exchange_weak(prevMax, mdeg, std::memory_order_relaxed)) {}
    }

    return ok;
}

} // namespace

// Called from frame_pacer.cpp's BF2FrameInterpolator::interpolate hook right after retail finishes
// updating the local soldier camera. Temporarily applies the decaying visual-only reconciliation
// error to cameraObject->m_relativeTransformation and pushes its original matrix onto
// BF2FrameInterpolator::m_entries so postRender() (retail or pr_opti.dll) restores it cleanly.
void applyRecoilSnapSmoothing(void* frameInterpThis, void* pushEntryFn) {
    if (g_cfg.recoilSnapSmoothMs <= 0 || !frameInterpThis || !pushEntryFn || !g_exeBase) return;

    LARGE_INTEGER nowLi{};
    QueryPerformanceCounter(&nowLi);
    if (g_visQpcFreq <= 0) {
        LARGE_INTEGER freqLi{};
        QueryPerformanceFrequency(&freqLi);
        g_visQpcFreq = (freqLi.QuadPart > 0) ? freqLi.QuadPart : 1;
    }
    double dtSec = 0.0;
    if (g_visLastQpc > 0 && nowLi.QuadPart > g_visLastQpc) {
        dtSec = static_cast<double>(nowLi.QuadPart - g_visLastQpc) / static_cast<double>(g_visQpcFreq);
        if (dtSec > 0.1) dtSec = 0.1;
    }
    g_visLastQpc = nowLi.QuadPart;

    if (g_visErrPitch == 0.0f && g_visErrYaw == 0.0f) return;

    if (dtSec > 0.0) {
        const float tauSec = static_cast<float>(g_cfg.recoilSnapSmoothMs) * 0.001f;
        const float decay = std::exp(static_cast<float>(-dtSec) / tauSec);
        g_visErrPitch *= decay;
        g_visErrYaw *= decay;
        if (std::fabs(g_visErrPitch) < 0.003f) g_visErrPitch = 0.0f;
        if (std::fabs(g_visErrYaw) < 0.003f) g_visErrYaw = 0.0f;
        if (g_visErrPitch == 0.0f && g_visErrYaw == 0.0f) return;
    }

    void* localPlayer = getLocalHumanPlayerNet();
    if (!localPlayer || !isPlayerAliveNet(localPlayer)) {
        clearVisualSnapError();
        return;
    }
    void* vehicle = getPlayerVehicleNet(localPlayer);
    void* defVeh = getPlayerDefaultVehicleNet(localPlayer);
    if (!vehicle || vehicle != defVeh || vehicle != g_visLastSoldier) {
        clearVisualSnapError();
        return;
    }
    const auto* sb = static_cast<const uint8_t*>(vehicle);
    if (*reinterpret_cast<void* const*>(sb + 0x28) != nullptr ||
        *reinterpret_cast<void* const*>(sb + 0x254) != nullptr) {
        clearVisualSnapError();
        return;
    }

    void* camObj = getPlayerCameraObjNet(localPlayer);
    if (!camObj) return;
    if (*reinterpret_cast<void* const*>(static_cast<const uint8_t*>(camObj) + 0x28) != vehicle) {
        clearVisualSnapError();
        return;
    }

    // Read Soldier's current camera angles (matching Soldier::updateCameraTransformation 0x005A8630)
    float pitchLim = 85.0f;
    const float* limits = *reinterpret_cast<const float* const*>(
        g_exeBase + proffsets::exe::kGlobal_LookAngleLimits);
    if (limits && isReadable(limits, 2 * sizeof(float)) &&
        std::isfinite(limits[1]) && limits[1] > 1.0f && limits[1] <= 90.0f) {
        pitchLim = limits[1];
    }

    const float basePitch =
        *reinterpret_cast<const float*>(sb + 0x238) +
        *reinterpret_cast<const float*>(sb + 0x23C);
    if (!std::isfinite(basePitch)) {
        clearVisualSnapError();
        return;
    }
    const float clampedPitch = std::clamp(basePitch + g_visErrPitch, -pitchLim, pitchLim);
    const float effErrPitch = clampedPitch - basePitch;
    const float effErrYaw = g_visErrYaw;

    auto** camVt = *reinterpret_cast<void***>(camObj);
    using FnGetMat = const float*(__thiscall*)(void*);
    using FnSetMat = void(__thiscall*)(void*, const float*);
    const float* origRel = reinterpret_cast<FnGetMat>(camVt[0xE4 / 4])(camObj);
    if (!origRel) return;

    struct NetFiEntry {
        void* object;
        float transform[16];
    };
    static_assert(sizeof(NetFiEntry) == 68, "BF2FrameInterpolator::Entry must be 68 bytes");

    // Avoid double-pushing camObj if it is already queued in BF2FrameInterpolator::m_entries
    auto* fiBytes = static_cast<uint8_t*>(frameInterpThis);
    auto* first = *reinterpret_cast<NetFiEntry* const*>(fiBytes + 0x20);
    auto* last = *reinterpret_cast<NetFiEntry* const*>(fiBytes + 0x24);
    bool alreadyQueued = false;
    if (first && last > first) {
        const size_t nEntries = static_cast<size_t>(last - first);
        if (nEntries <= 8192u) {
            for (const NetFiEntry* it = first; it != last; ++it) {
                if (it->object == camObj) {
                    alreadyQueued = true;
                    break;
                }
            }
        }
    }
    if (!alreadyQueued) {
        NetFiEntry entry{};
        entry.object = camObj;
        std::memcpy(entry.transform, origRel, sizeof(entry.transform));
        reinterpret_cast<FnFiPushEntryNet>(pushEntryFn)(fiBytes + 0x1C, &entry);
    }

    // Compose Rx(effErrPitch) * origRel_3x3 * Ry(effErrYaw) in BF2 row-major convention.
    // Algebraically equals Rx(pitch + errP) * Ry(yaw + errY) for standard camera matrices while
    // preserving BF2FrameInterpolator sub-tick slerp and any lean/roll in origRel.
    constexpr float kDegToRad = 0.017453292519943295f;
    const float pRad = effErrPitch * kDegToRad;
    const float yRad = effErrYaw * kDegToRad;
    const float cp = std::cos(pRad);
    const float sp = std::sin(pRad);
    const float cy = std::cos(yRad);
    const float sy = std::sin(yRad);

    // Step 1: tmp = Rx(effErrPitch) * origRel_3x3
    float t00 = origRel[0],  t01 = origRel[1],  t02 = origRel[2];
    float t10 = cp * origRel[4] + sp * origRel[8];
    float t11 = cp * origRel[5] + sp * origRel[9];
    float t12 = cp * origRel[6] + sp * origRel[10];
    float t20 = -sp * origRel[4] + cp * origRel[8];
    float t21 = -sp * origRel[5] + cp * origRel[9];
    float t22 = -sp * origRel[6] + cp * origRel[10];

    // Step 2: smoothed = tmp * Ry(effErrYaw)
    float smoothed[16];
    smoothed[0]  = t00 * cy + t02 * sy;  smoothed[1]  = t01;  smoothed[2]  = -t00 * sy + t02 * cy;  smoothed[3]  = 0.0f;
    smoothed[4]  = t10 * cy + t12 * sy;  smoothed[5]  = t11;  smoothed[6]  = -t10 * sy + t12 * cy;  smoothed[7]  = 0.0f;
    smoothed[8]  = t20 * cy + t22 * sy;  smoothed[9]  = t21;  smoothed[10] = -t20 * sy + t22 * cy;  smoothed[11] = 0.0f;
    smoothed[12] = origRel[12];
    smoothed[13] = origRel[13];
    smoothed[14] = origRel[14];
    smoothed[15] = 1.0f;

    reinterpret_cast<FnSetMat>(camVt[0xE8 / 4])(camObj, smoothed);
    g_recoilSmoothFrames.fetch_add(1, std::memory_order_relaxed);
}

// Render-only Layer 2 1P positional reconciliation smoothing (both on-foot infantry & driven 1P vehicles).
// Called from frame_pacer.cpp right after BF2FrameInterpolator::interpolate finishes.
// Checks BF2FrameInterpolator::m_entries before pushing so we never double-push an already-queued
// object, and suppresses dead WeakPtr grid-update queueing via ob[0x79]. postRender() restores the
// exact authoritative simulation transform before the next simulation tick.
void applyPosSnapSmoothing(void* frameInterpThis, void* pushEntryFn) {
    if (g_cfg.posSnapSmoothMs <= 0 || !frameInterpThis || !pushEntryFn || !g_exeBase) return;

    LARGE_INTEGER nowLi{};
    QueryPerformanceCounter(&nowLi);
    if (g_visQpcFreq <= 0) {
        LARGE_INTEGER freqLi{};
        QueryPerformanceFrequency(&freqLi);
        g_visQpcFreq = (freqLi.QuadPart > 0) ? freqLi.QuadPart : 1;
    }
    double dtSec = 0.0;
    if (g_visPosLastQpc > 0 && nowLi.QuadPart > g_visPosLastQpc) {
        dtSec = static_cast<double>(nowLi.QuadPart - g_visPosLastQpc) / static_cast<double>(g_visQpcFreq);
        if (dtSec > 0.1) dtSec = 0.1;
    }
    g_visPosLastQpc = nowLi.QuadPart;

    if (g_visPosErr[0] == 0.0f && g_visPosErr[1] == 0.0f && g_visPosErr[2] == 0.0f) return;

    if (dtSec > 0.0) {
        const float tauSec = static_cast<float>(g_cfg.posSnapSmoothMs) * 0.001f;
        const float decay = std::exp(static_cast<float>(-dtSec) / tauSec);
        g_visPosErr[0] *= decay;
        g_visPosErr[1] *= decay;
        g_visPosErr[2] *= decay;
        if (std::fabs(g_visPosErr[0]) + std::fabs(g_visPosErr[1]) + std::fabs(g_visPosErr[2]) < 0.002f) {
            g_visPosErr[0] = g_visPosErr[1] = g_visPosErr[2] = 0.0f;
            return;
        }
    }

    LocalPosSnapSample cur{};
    if (!trySampleLocalControlObjectPos(cur) || cur.obj != g_visPosLastObj || cur.isVehicle != g_visPosLastIsVeh) {
        clearVisualPosSnapError();
        return;
    }

    void* targetObj = cur.obj;
    auto** objVt = *reinterpret_cast<void***>(targetObj);
    using FnGetMat = const float*(__thiscall*)(void*);
    using FnSetMat = void(__thiscall*)(void*, const float*);
    const float* curAbs = reinterpret_cast<FnGetMat>(objVt[0x80 / 4])(targetObj);
    if (!curAbs || !isFiniteVec3(curAbs + 12)) return;

    struct NetFiEntry {
        void* object;
        float transform[16];
    };
    static_assert(sizeof(NetFiEntry) == 68, "BF2FrameInterpolator::Entry must be 68 bytes");

    // Check BF2FrameInterpolator::m_entries (+0x1C: allocator=+0x1C, first=+0x20, last=+0x24)
    // to avoid double-pushing an object whose authoritative sim transform is already queued for postRender().
    auto* fiBytes = static_cast<uint8_t*>(frameInterpThis);
    auto* first = *reinterpret_cast<NetFiEntry* const*>(fiBytes + 0x20);
    auto* last = *reinterpret_cast<NetFiEntry* const*>(fiBytes + 0x24);
    bool alreadyQueued = false;
    if (first && last > first) {
        const size_t nEntries = static_cast<size_t>(last - first);
        if (nEntries <= 8192u) {
            for (const NetFiEntry* it = first; it != last; ++it) {
                if (it->object == targetObj) {
                    alreadyQueued = true;
                    break;
                }
            }
        }
    }

    if (!alreadyQueued) {
        NetFiEntry entry{};
        entry.object = targetObj;
        std::memcpy(entry.transform, curAbs, sizeof(entry.transform));
        reinterpret_cast<FnFiPushEntryNet>(pushEntryFn)(fiBytes + 0x1C, &entry);
    }

    float shifted[16];
    std::memcpy(shifted, curAbs, sizeof(shifted));
    shifted[12] += g_visPosErr[0];
    shifted[13] += g_visPosErr[1];
    shifted[14] += g_visPosErr[2];

    // Suppress ObjectManager::m_objectsToUpdateInGrid WeakPtr queueing during render-only shift
    auto* ob = static_cast<uint8_t*>(targetObj);
    const uint8_t savedQueued = ob[0x79];
    ob[0x79] = 1u;
    reinterpret_cast<FnSetMat>(objVt[0x88 / 4])(targetObj, shifted);
    ob[0x79] = savedQueued;
    g_posSmoothFrames.fetch_add(1, std::memory_order_relaxed);
}

// ---------------------------------------------------------------------------
// Opt-in remote weapon deviation prediction (remote_weapon_deviation)
// ---------------------------------------------------------------------------
// In retail BF2/PR, SoldierDeviationComp::updateDeviation (0x0060AD60) and
// SimpleDeviationComp::updateDeviation (0x0060B190) are only invoked from
// Soldier/PCO::handlePlayerInput (local player on client). Every remote player's
// weapon therefore keeps m_deviation == 0.0f permanently on the client, causing
// all remote unnetworked projectiles & tracers to fly as 0-spread lasers.
//
// Here we:
//  1) Run IWeaponObject::updateDeviation (+0xC0) once per 30 Hz GameClient::stepWorld
//     tick for active ghosted remote soldiers (reconstructing movement, turning, and
//     jump/prone transitions from SoldierNetworkable replicated fields) and remote
//     vehicles/emplacements (SimpleDeviationComp needs only firing state + fireDev decay).
//  2) In DeviationComp::postFire (0x00623770), mix a per-shot remote table index into
//     GameClient::m_currentInputIndex (+0xCC) strictly for remote shooters (restoring it
//     immediately), so demo playback (where local m_currentInputIndex stays 0) and
//     simultaneous remote shooters sample independent g_normalTable[1024] entries while
//     leaving the local player 100% untouched.
namespace {

bool isGameLogicServer() {
    if (!g_exeBase) return true;
    void* gameLogic = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_GameLogic);
    if (!gameLogic || !isReadable(gameLogic, 4)) return true;
    void** vt = *reinterpret_cast<void***>(gameLogic);
    if (!vt || !isReadable(vt + (0x13C / 4), 4)) return true;
    using FnIsServer = bool(__thiscall*)(void*);
    return reinterpret_cast<FnIsServer>(vt[0x13C / 4])(gameLogic);
}

uint32_t getObjectTemplateClassId(void* obj) {
    if (!obj || !isReadable(obj, 0x18)) return 0;
    void* tmpl = *reinterpret_cast<void**>(static_cast<uint8_t*>(obj) + 0x14);
    if (!tmpl || !isReadable(tmpl, 4)) return 0;
    void** vt = *reinterpret_cast<void***>(tmpl);
    if (!vt || !isReadable(vt + (0x10 / 4), 4)) return 0;
    using FnGetCid = uint32_t(__thiscall*)(void*);
    return reinterpret_cast<FnGetCid>(vt[0x10 / 4])(tmpl);
}

void* queryObjectInterface(void* obj, uint32_t iid) {
    if (!obj || !isReadable(obj, 4)) return nullptr;
    void** vt = *reinterpret_cast<void***>(obj);
    if (!vt || !isReadable(vt + (0x0C / 4), 4)) return nullptr;
    using FnQI = void*(__thiscall*)(void*, uint32_t);
    return reinterpret_cast<FnQI>(vt[0x0C / 4])(obj, iid);
}

void callWeaponUpdateDeviation(void* weaponObj, const RemotePlayerInput& input, bool movementState) {
    if (!weaponObj || !g_exeBase) return;
    const uint32_t iidWeapon = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_IID_IWeaponObject);
    void* weaponIface = queryObjectInterface(weaponObj, iidWeapon);
    if (!weaponIface || !isReadable(weaponIface, 4)) return;
    void** wvt = *reinterpret_cast<void***>(weaponIface);
    if (!wvt || !isReadable(wvt + (0xC0 / 4), 4)) return;
    using FnUpdateDev = void(__thiscall*)(void*, RemotePlayerInput, uint32_t);
    reinterpret_cast<FnUpdateDev>(wvt[0xC0 / 4])(weaponIface, input, movementState ? 1u : 0u);
}

void updateRemoteSoldierDeviation(void* soldier, int32_t playerId, uint32_t tick) {
    if (!soldier || !isReadable(soldier, 0x260)) return;
    auto* sb = static_cast<uint8_t*>(soldier);

    // Skip ragdolling soldiers
    if (*reinterpret_cast<void* const*>(sb + 0x254) != nullptr) return;

    // Guard SoldierDeviationComp::updateDeviation's unchecked [soldier+0x48]+0xFA read when unparented
    void* parent = *reinterpret_cast<void* const*>(sb + 0x28);
    uint8_t* responsePhys = *reinterpret_cast<uint8_t* const*>(sb + 0x48);
    if (!parent && (!responsePhys || !isReadable(responsePhys + 0xFA, 1))) return;

    // Guard SoldierDeviationComp::updateDeviation's fatal Debug(DEBUGTYPE_6) on pose > 3
    const int32_t pose = *reinterpret_cast<const int32_t*>(sb + 0x230);
    if (pose < 0 || pose > 3) return;
    const int32_t reqPose = *reinterpret_cast<const int32_t*>(sb + 0x234);
    const uint8_t grounded = (!parent && responsePhys) ? *(responsePhys + 0xFA) : 1u;

    const uint32_t iidPco = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_IID_IPlayerControlObject);
    void* soldierPco = queryObjectInterface(soldier, iidPco);
    if (!soldierPco || !isReadable(soldierPco, 4)) return;
    void** pcoVt = *reinterpret_cast<void***>(soldierPco);
    if (!pcoVt || !isReadable(pcoVt + (0x74 / 4), 4)) return;

    using FnGetActiveWeapon = void*(__thiscall*)(void*, int);
    void* weaponObj = reinterpret_cast<FnGetActiveWeapon>(pcoVt[0x74 / 4])(soldierPco, 0);
    if (!weaponObj) return;

    const uint32_t iidWeapon = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_IID_IWeaponObject);
    void* weaponIface = queryObjectInterface(weaponObj, iidWeapon);
    if (!weaponIface || !isReadable(weaponIface, 4)) return;
    void** wvt = *reinterpret_cast<void***>(weaponIface);
    if (!wvt || !isReadable(wvt + (0x10C / 4), 4)) return;

    RemotePlayerInput input{};
    bool movementState = false;

    // Pull latest SoldierNetworkable UPDATE record (updated on every ghost packet, not just full updates)
    float smFwd = *reinterpret_cast<const float*>(sb + 0x22C);
    float smStrafe = *reinterpret_cast<const float*>(sb + 0x228);
    float vx = 0.0f, vy = 0.0f, vz = 0.0f;
    bool haveNetVel = false;

    void** sobjVt = *reinterpret_cast<void***>(soldier);
    if (sobjVt && isReadable(sobjVt + (0xD4 / 4), 4)) {
        using FnGetNet = void*(__thiscall*)(void*);
        void* net = reinterpret_cast<FnGetNet>(sobjVt[0xD4 / 4])(soldier);
        if (net && isReadable(net, 0x20)) {
            uint8_t* netObj = *reinterpret_cast<uint8_t* const*>(static_cast<uint8_t*>(net) + 0x18);
            if (netObj && isReadable(netObj - 0x20, 0x40)) {
                const uint32_t head = *reinterpret_cast<const uint32_t*>(netObj - 0x14);
                uint8_t* updates = *reinterpret_cast<uint8_t* const*>(netObj + 0x18);
                if (updates && head < 4u) {
                    uint8_t* newest = updates + static_cast<size_t>(head) * 0xA0u;
                    if (isReadable(newest, 0xA0)) {
                        const float netFwd = *reinterpret_cast<const float*>(newest + 0x64);
                        const float netStrafe = *reinterpret_cast<const float*>(newest + 0x68);
                        if (std::isfinite(netFwd)) smFwd = netFwd;
                        if (std::isfinite(netStrafe)) smStrafe = netStrafe;
                        const float nvx = *reinterpret_cast<const float*>(newest + 0x14);
                        const float nvy = *reinterpret_cast<const float*>(newest + 0x18);
                        const float nvz = *reinterpret_cast<const float*>(newest + 0x1C);
                        if (std::isfinite(nvx) && std::isfinite(nvy) && std::isfinite(nvz)) {
                            vx = nvx; vy = nvy; vz = nvz;
                            haveNetVel = true;
                        }
                    }
                }
            }
        }
    }

    const float facing = *reinterpret_cast<const float*>(sb + 0x224);
    const float lookLR = *reinterpret_cast<const float*>(sb + 0x240);
    const float pitch = *reinterpret_cast<const float*>(sb + 0x238);
    const float yaw = (std::isfinite(facing) ? facing : 0.0f) +
                      (std::isfinite(lookLR) ? lookLR : 0.0f);

    // 1) Movement speed deviation (only when unparented; seated soldiers zero movement axes in retail)
    if (!parent) {
        bool movingFwd = std::isfinite(smFwd) && std::fabs(smFwd) > 0.08f;
        bool movingStrafe = std::isfinite(smStrafe) && std::fabs(smStrafe) > 0.08f;
        if (!movingFwd && !movingStrafe && haveNetVel) {
            const float horizSq = vx * vx + vz * vz;
            if (horizSq > 0.12f) { // > ~0.35 m/s fallback if smoothed axes weren't sent yet
                constexpr float kDegToRad = 0.017453292519943295f;
                const float rad = (std::isfinite(facing) ? facing : 0.0f) * kDegToRad;
                const float fwdX = std::sin(rad);
                const float fwdZ = std::cos(rad);
                const float fwdComp = vx * fwdX + vz * fwdZ;
                const float rightComp = vx * fwdZ - vz * fwdX;
                if (std::fabs(fwdComp) > 0.25f) movingFwd = true;
                if (std::fabs(rightComp) > 0.25f) movingStrafe = true;
            }
        }
        if (movingFwd) {
            input.inputs[3] = 1.0f; // PIThrottle
            input.mappingFlagsLo |= (1u << 3);
        }
        if (movingStrafe) {
            input.inputs[0] = 1.0f; // PIYaw (strafe)
            input.mappingFlagsLo |= (1u << 0);
        }
    }

    // 2) Turn & jump/prone transition tracking keyed by playerId
    const size_t slot = static_cast<size_t>(static_cast<uint32_t>(playerId) & (kRemoteDevTrackSlots - 1));
    RemoteSoldierDevTrack& tr = g_remoteSoldierDevTrack[slot];
    const uint32_t dtTicks = tick - tr.lastTick;

    if (tr.soldier == soldier && dtTicks >= 1u && dtTicks <= 4u &&
        std::isfinite(yaw) && std::isfinite(pitch)) {
        const float invDt = 1.0f / static_cast<float>(dtTicks);
        const float dYaw = wrapAngle180(yaw - tr.prevYaw) * invDt;
        const float dPitch = (pitch - tr.prevPitch) * invDt;

        // Ignore teleports / wrap spikes; filter 12-bit ghost angle quantization steps (~0.18 deg yaw, ~0.044 deg pitch)
        if (std::fabs(dYaw) <= 90.0f && std::fabs(dPitch) <= 60.0f) {
            using FnGetMouseMod = float(__thiscall*)(void*);
            float mouseMod = reinterpret_cast<FnGetMouseMod>(wvt[0x10C / 4])(weaponIface);
            if (!std::isfinite(mouseMod)) mouseMod = 1.0f;
            mouseMod = std::clamp(mouseMod, 0.15f, 1.0f);
            const float denom = 5.0f * mouseMod; // g_lookFactorX/Y (5.0f) * weapon mouseSpeedMod

            if (std::fabs(dYaw) > 0.25f) {
                const float mouseX = std::clamp(std::fabs(dYaw) / denom, 0.0f, 15.0f);
                if (mouseX > 0.01f) {
                    input.inputs[4] = mouseX; // PIMouseLookX
                    input.mappingFlagsLo |= (1u << 4);
                }
            }
            if (std::fabs(dPitch) > 0.15f) {
                const float mouseY = std::clamp(std::fabs(dPitch) / denom, 0.0f, 15.0f);
                if (mouseY > 0.01f) {
                    input.inputs[5] = mouseY; // PIMouseLookY
                    input.mappingFlagsLo |= (1u << 5);
                }
            }
        }

        if (!parent) {
            const bool jumpTakeoff = (tr.prevGrounded != 0 && grounded == 0 && vy > 0.5f);
            const bool proneChange = (pose == 2 && tr.prevPose != 2) ||
                                     (tr.prevPose == 2 && pose != 2) ||
                                     (reqPose == 2 && tr.prevReqPose != 2);
            if (jumpTakeoff || proneChange) {
                movementState = true;
            }
        }
    }

    tr.soldier = soldier;
    tr.lastTick = tick;
    tr.prevYaw = std::isfinite(yaw) ? yaw : 0.0f;
    tr.prevPitch = std::isfinite(pitch) ? pitch : 0.0f;
    tr.prevPose = pose;
    tr.prevReqPose = reqPose;
    tr.prevGrounded = grounded;

    using FnUpdateDev = void(__thiscall*)(void*, RemotePlayerInput, uint32_t);
    reinterpret_cast<FnUpdateDev>(wvt[0xC0 / 4])(weaponIface, input, movementState ? 1u : 0u);
    g_remoteDevSoldierTicks.fetch_add(1, std::memory_order_relaxed);
}

void updateRemoteVehicleDeviation(void* pco) {
    if (!pco || !isReadable(pco, 4)) return;
    void** pcoVt = *reinterpret_cast<void***>(pco);
    if (!pcoVt || !isReadable(pcoVt + (0x74 / 4), 4)) return;

    using FnGetActiveWeapon = void*(__thiscall*)(void*, int);
    auto fnGetWeapon = reinterpret_cast<FnGetActiveWeapon>(pcoVt[0x74 / 4]);

    RemotePlayerInput zeroInput{};
    void* seen[3] = {nullptr, nullptr, nullptr};
    int seenCount = 0;

    for (int slot = 0; slot < 3; ++slot) {
        void* w = fnGetWeapon(pco, slot);
        if (!w) continue;
        bool dup = false;
        for (int j = 0; j < seenCount; ++j) {
            if (seen[j] == w) { dup = true; break; }
        }
        if (dup) continue;
        seen[seenCount++] = w;
        callWeaponUpdateDeviation(w, zeroInput, false);
        g_remoteDevVehicleTicks.fetch_add(1, std::memory_order_relaxed);
    }
}

void updateRemotePlayersDeviation() {
    if (!g_exeBase || isGameLogicServer()) return;

    void* playerMgr = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_PlayerManager);
    if (!playerMgr || !isReadable(playerMgr, 4)) return;
    void** pmVt = *reinterpret_cast<void***>(playerMgr);
    if (!pmVt || !isReadable(pmVt + (0x40 / 4), 4)) return;

    using FnGetLocalPlayer = void*(__thiscall*)(void*);
    using FnGetPlayersList = void*(__thiscall*)(void*);
    void* localPlayer = reinterpret_cast<FnGetLocalPlayer>(pmVt[0x30 / 4])(playerMgr);
    void* listObj = reinterpret_cast<FnGetPlayersList>(pmVt[0x40 / 4])(playerMgr);
    if (!listObj || !isReadable(listObj, 8)) return;

    void* head = *reinterpret_cast<void* const*>(static_cast<uint8_t*>(listObj) + 0x04);
    if (!head || !isReadable(head, 12)) return;

    const uint32_t tick = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_WorldPrefTickCount);
    const uint32_t cidSoldier = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_CID_SoldierTemplate);
    const uint32_t iidPco = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_IID_IPlayerControlObject);

    void* node = *reinterpret_cast<void* const*>(head);
    for (int guard = 0; node && node != head && guard < 256; ++guard) {
        if (!isReadable(node, 12)) break;
        void* player = *reinterpret_cast<void* const*>(static_cast<uint8_t*>(node) + 0x08);
        node = *reinterpret_cast<void* const*>(node);

        if (!player || player == localPlayer || !isReadable(player, 4)) continue;
        void** pVt = *reinterpret_cast<void***>(player);
        if (!pVt || !isReadable(pVt + (0x68 / 4), 4)) continue;

        using FnGetAlive = bool(__thiscall*)(void*);
        if (!reinterpret_cast<FnGetAlive>(pVt[0x68 / 4])(player)) continue;

        using FnGetVehicle = void*(__thiscall*)(void*);
        void* vehicle = reinterpret_cast<FnGetVehicle>(pVt[0x44 / 4])(player);
        if (!vehicle || !isReadable(vehicle, 4)) continue;

        void** vVt = *reinterpret_cast<void***>(vehicle);
        if (!vVt || !isReadable(vVt + (0xD4 / 4), 4)) continue;
        using FnGetNet = void*(__thiscall*)(void*);
        void* net = reinterpret_cast<FnGetNet>(vVt[0xD4 / 4])(vehicle);
        if (!net || !isReadable(net, 0x10)) continue;
        if (*(static_cast<const uint8_t*>(net) + 0x0C) == 0) continue; // !m_ghostActive

        using FnGetId = int32_t(__thiscall*)(void*);
        const int32_t playerId = reinterpret_cast<FnGetId>(pVt[0x50 / 4])(player);

        if (getObjectTemplateClassId(vehicle) == cidSoldier) {
            updateRemoteSoldierDeviation(vehicle, playerId, tick);
            continue;
        }

        // Vehicle / emplacement PCO (or open seat carrying a child soldier)
        void* pco = nullptr;
        void* walk = vehicle;
        for (int hops = 0; walk && hops < 8; ++hops) {
            pco = queryObjectInterface(walk, iidPco);
            if (pco) break;
            if (!isReadable(walk, 0x2C)) break;
            walk = *reinterpret_cast<void* const*>(static_cast<uint8_t*>(walk) + 0x28);
        }
        if (!pco || !isReadable(pco, 4)) continue;
        void** pcoVt = *reinterpret_cast<void***>(pco);
        if (!pcoVt || !isReadable(pcoVt + (0x140 / 4), 4)) continue;

        using FnIsChildSoldier = bool(__thiscall*)(void*);
        using FnGetOccObj = void*(__thiscall*)(void*);
        if (reinterpret_cast<FnIsChildSoldier>(pcoVt[0x140 / 4])(pco)) {
            void* occupant = reinterpret_cast<FnGetOccObj>(pcoVt[0x14 / 4])(pco);
            if (occupant && getObjectTemplateClassId(occupant) == cidSoldier) {
                updateRemoteSoldierDeviation(occupant, playerId, tick);
                continue;
            }
        }
        updateRemoteVehicleDeviation(pco);
    }
}

bool __fastcall hookGameClientStepWorld(void* thisPtr, void* /*edx*/, float dt) {
    updateRemotePlayersDeviation();
    return g_origStepWorld(thisPtr, dt);
}

void __fastcall hookDeviationCompPostFire(void* devCompIface, void* /*edx*/, void* event) {
    if (!g_exeBase || !devCompIface || isGameLogicServer()) {
        g_origDeviationPostFire(devCompIface, event);
        return;
    }

    // Resolve firearm owner via GenericFireArm::m_player weak pointer (+0x1E4 -> ctrl+4)
    auto* dc = static_cast<uint8_t*>(devCompIface);
    void* firearm = isReadable(dc - 0x04, 8) ? *reinterpret_cast<void* const*>(dc - 0x04) : nullptr;
    void* owner = nullptr;
    if (firearm && isReadable(firearm, 0x1E8)) {
        void* weakCtrl = *reinterpret_cast<void* const*>(static_cast<uint8_t*>(firearm) + 0x1E4);
        if (weakCtrl && isReadable(weakCtrl, 8)) {
            owner = *reinterpret_cast<void* const*>(static_cast<uint8_t*>(weakCtrl) + 0x04);
        }
    }

    void* localPlayer = nullptr;
    void* playerMgr = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_PlayerManager);
    if (playerMgr && isReadable(playerMgr, 4)) {
        void** pmVt = *reinterpret_cast<void***>(playerMgr);
        if (pmVt && isReadable(pmVt + (0x30 / 4), 4)) {
            using FnGetLocalPlayer = void*(__thiscall*)(void*);
            localPlayer = reinterpret_cast<FnGetLocalPlayer>(pmVt[0x30 / 4])(playerMgr);
        }
    }

    // Never touch the local player's deterministic m_currentInputIndex
    if (localPlayer && owner == localPlayer) {
        g_origDeviationPostFire(devCompIface, event);
        return;
    }

    uint8_t* gameClient = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_GameClient);
    if (!gameClient || !isReadable(gameClient + proffsets::exe::kGameClient_CurrentInputIdxOff, 4)) {
        g_origDeviationPostFire(devCompIface, event);
        return;
    }

    const float curDev = isReadable(dc + 0x04, 4) ? *reinterpret_cast<const float*>(dc + 0x04) : 0.0f;
    g_remoteDevShots.fetch_add(1, std::memory_order_relaxed);
    if (std::isfinite(curDev) && curDev > 0.01f) {
        g_remoteDevSpreadShots.fetch_add(1, std::memory_order_relaxed);
    }

    const uint32_t tick = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_WorldPrefTickCount);
    const uint32_t seq = g_remoteDevShotSeq.fetch_add(1, std::memory_order_relaxed);
    uint32_t h = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(firearm)) >> 4) ^
                 (tick * 2654435761u) ^ (seq * 40503u);
    h ^= h >> 16;
    h *= 0x45D9F3Bu;
    h ^= h >> 16;

    auto* pInputIdx = reinterpret_cast<int32_t*>(
        gameClient + proffsets::exe::kGameClient_CurrentInputIdxOff);
    const int32_t savedIdx = *pInputIdx;
    *pInputIdx = static_cast<int32_t>(h & 0x3FFu);
    g_origDeviationPostFire(devCompIface, event);
    *pInputIdx = savedIdx;
}

// ---------------------------------------------------------------------------
// Opt-in Feature 1: fix_replay_prev_transform (Curbs & Stairs Replay Pull-Back Fix)
// ---------------------------------------------------------------------------
// After GameClient::handleControlObjectState runs performMobileCollisionUpdate on the
// replayed control object, sync each active response physics node's prevTransformation
// to its object's current absolute transformation so subsequent replay ticks do not
// interpolate/snap backward across curb or stair step-ups.
void updateReplayPrevTransformRec(void* obj, bool includeControlObjects, int depth) {
    if (!obj || depth >= 16 || !g_exeBase || !isReadable(obj, 0x4C)) return;

    const uint32_t cidPco = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_CID_PcoTemplate);
    const uint32_t cidSoldier = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_CID_SoldierTemplate);
    const uint32_t cidParachute = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_CID_ParachuteTemplate);

    auto* ob = static_cast<uint8_t*>(obj);
    const uint32_t flags = *reinterpret_cast<const uint32_t*>(ob + 0x04);
    if (!(flags & 1u) && (flags & 0x100u)) {
        using FnRespGetBool = bool(__thiscall*)(void*);
        using FnRespGetPtr = void*(__thiscall*)(void*);
        using FnObjGetMat = const float*(__thiscall*)(void*);
        using FnNodeSetMat = void(__thiscall*)(void*, const float*);

        void* resp = *reinterpret_cast<void* const*>(ob + 0x48);
        for (int hop = 0; resp && hop < 32; ++hop) {
            if (!isReadable(resp, 4)) break;
            void** respVt = *reinterpret_cast<void***>(resp);
            if (!respVt || !isReadable(respVt, 0x60)) break;

            void* co = reinterpret_cast<FnRespGetPtr>(respVt[0x3C / 4])(resp);
            if (co && isReadable(co, 0x48)) {
                bool allowCo = includeControlObjects || (co == obj);
                if (!allowCo) {
                    const uint32_t coCid = getObjectTemplateClassId(co);
                    allowCo = (coCid != cidPco && coCid != cidSoldier && coCid != cidParachute);
                }
                if (allowCo) {
                    auto* cob = static_cast<uint8_t*>(co);
                    const uint32_t coFlags = *reinterpret_cast<const uint32_t*>(cob + 0x04);
                    if (!(coFlags & 1u) && (coFlags & 0x100u) &&
                        reinterpret_cast<FnRespGetBool>(respVt[0x18 / 4])(resp)) {
                        void* physNode = *reinterpret_cast<void* const*>(cob + 0x44);
                        if (physNode && isReadable(physNode, 4)) {
                            void** coVt = *reinterpret_cast<void***>(co);
                            if (coVt && isReadable(coVt + (0x80 / 4), sizeof(void*))) {
                                const float* absMat = reinterpret_cast<FnObjGetMat>(coVt[0x80 / 4])(co);
                                if (absMat) {
                                    void** physVt = *reinterpret_cast<void***>(physNode);
                                    if (physVt && isReadable(physVt + (0x50 / 4), sizeof(void*))) {
                                        reinterpret_cast<FnNodeSetMat>(physVt[0x50 / 4])(physNode, absMat);
                                        g_replayPrevTransUpdates.fetch_add(1, std::memory_order_relaxed);
                                    }
                                }
                            }
                        }
                    }
                }
            }

            resp = reinterpret_cast<FnRespGetPtr>(respVt[0x5C / 4])(resp);
        }
    }

    // Descend children matching performMobileCollisionUpdate (0x005B3158..0x005B31A1)
    void** objVt = *reinterpret_cast<void***>(obj);
    if (!objVt || !isReadable(objVt + (0xEC / 4), sizeof(void*))) return;

    using FnGetChild = void*(__thiscall*)(void*);
    void* child = reinterpret_cast<FnGetChild>(objVt[0xEC / 4])(obj);
    for (int sib = 0; child && sib < 128; ++sib) {
        if (!isReadable(child, 0x30)) break;
        auto* cb = static_cast<uint8_t*>(child);
        const uint32_t childFlags = *reinterpret_cast<const uint32_t*>(cb + 0x04);
        if (!(childFlags & 1u)) {
            bool descend = includeControlObjects;
            if (!descend) {
                const uint32_t cid = getObjectTemplateClassId(child);
                descend = (cid != cidPco && cid != cidSoldier && cid != cidParachute);
            }
            if (descend) {
                updateReplayPrevTransformRec(child, includeControlObjects, depth + 1);
            }
        }
        child = *reinterpret_cast<void* const*>(cb + 0x2C);
    }
}

// Note: retail caller at 0x004D4CEE executes `xor dl, dl`, leaving upper 24 bits of edx
// undefined. Using uint8_t ensures only the low byte (dl) is inspected and forwarded.
void __fastcall hookReplayMobileCollision(void* object, uint8_t includeControlObjects, float dt) {
    if (!g_fnPerformMobileCollUpdate) return;
    g_fnPerformMobileCollUpdate(object, includeControlObjects, dt);
    updateReplayPrevTransformRec(object, includeControlObjects != 0, 0);
}

// ---------------------------------------------------------------------------
// Opt-in Feature 2: fix_soldier_collision_sync (Server-Aligned Soldier-vs-Soldier Collision)
// ---------------------------------------------------------------------------
void* getObjectNetworkableNet(void* obj) {
    if (!obj || !isReadable(obj, 4)) return nullptr;
    void** vt = *reinterpret_cast<void***>(obj);
    if (!vt || !isReadable(vt + (0xD4 / 4), sizeof(void*))) return nullptr;
    using FnGetNet = void*(__thiscall*)(void*);
    return reinterpret_cast<FnGetNet>(vt[0xD4 / 4])(obj);
}

bool isRemoteGhostNet(void* net) {
    if (!net || !isReadable(net, 0x1C)) return false;
    const auto* nb = static_cast<const uint8_t*>(net);
    return nb[0x0C] != 0 && nb[0x14] == 0; // m_ghostActive && !m_isInNetwork
}

bool isRemoteGhostObject(void* obj) {
    return isRemoteGhostNet(getObjectNetworkableNet(obj));
}

void* getLocalFootSoldierForCollision() {
    if (!g_exeBase) return nullptr;
    if (*reinterpret_cast<void* const*>(g_exeBase + proffsets::exe::kGlobal_GameClient) == nullptr) {
        return nullptr;
    }
    void* localPlayer = getLocalHumanPlayerNet();
    if (!localPlayer) return nullptr;
    void* veh = getPlayerVehicleNet(localPlayer);
    if (!veh || veh != getPlayerDefaultVehicleNet(localPlayer)) return nullptr;
    if (!isReadable(veh, 0x258)) return nullptr;
    const auto* vb = static_cast<const uint8_t*>(veh);
    if (*reinterpret_cast<void* const*>(vb + 0x28) != nullptr) return nullptr;  // parented
    if (*reinterpret_cast<void* const*>(vb + 0x254) != nullptr) return nullptr; // ragdoll

    const uint32_t cidSoldier = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_CID_SoldierTemplate);
    if (getObjectTemplateClassId(veh) != cidSoldier) return nullptr;
    return veh;
}

bool computeServerAlignedRemoteSoldierPos(void* remoteSoldier, void* remoteNet,
                                          double targetTimeMs, float outPos[3]) {
    if (!remoteSoldier || !remoteNet || !g_exeBase || !std::isfinite(targetTimeMs)) return false;

    const uint32_t cidSoldier = *reinterpret_cast<const uint32_t*>(
        g_exeBase + proffsets::exe::kGlobal_CID_SoldierTemplate);
    if (getObjectTemplateClassId(remoteSoldier) != cidSoldier) return false;
    if (!isReadable(remoteSoldier, 0x258)) return false;
    if (*reinterpret_cast<void* const*>(static_cast<const uint8_t*>(remoteSoldier) + 0x254) != nullptr) {
        return false; // ragdoll leaves m_updates[head] frozen at death pos/vel
    }

    const uint8_t* netObj = *reinterpret_cast<const uint8_t* const*>(
        static_cast<const uint8_t*>(remoteNet) + 0x18);
    if (!netObj || !isReadable(netObj - 0x20, 0x40)) return false;
    if (*(netObj - 0x20) != 0) return false; // m_forceFullUpdate

    const uint32_t count = *reinterpret_cast<const uint32_t*>(netObj - 0x18);
    const uint32_t head = *reinterpret_cast<const uint32_t*>(netObj - 0x14);
    const uint32_t tail = *reinterpret_cast<const uint32_t*>(netObj - 0x10);
    const uint8_t* updates = *reinterpret_cast<const uint8_t* const*>(netObj + 0x18);
    if (!updates || count < 1u || count > 4u || head >= 4u || tail >= 4u ||
        !isReadable(updates, 4u * 0xA0u)) {
        return false;
    }

    auto recPtr = [updates](uint32_t idx) -> const uint8_t* {
        return updates + static_cast<size_t>(idx & 3u) * 0xA0u;
    };

    const uint8_t* newest = recPtr(head);
    if (newest[0x04] == 0) return false; // !used
    const float newestTime = *reinterpret_cast<const float*>(newest + 0x00);
    const float* newestPos = reinterpret_cast<const float*>(newest + 0x08);
    if (!std::isfinite(newestTime) || !isFiniteVec3(newestPos)) return false;

    const double newestTimeD = static_cast<double>(newestTime);
    if (count >= 2u && targetTimeMs <= newestTimeD) {
        bool resolved = false;
        for (uint32_t step = 1u; step < count; ++step) {
            const uint8_t* loRec = recPtr((tail + step - 1u) & 3u);
            const uint8_t* hiRec = recPtr((tail + step) & 3u);
            const float loTimeF = *reinterpret_cast<const float*>(loRec + 0x00);
            const float hiTimeF = *reinterpret_cast<const float*>(hiRec + 0x00);
            if (!std::isfinite(loTimeF) || !std::isfinite(hiTimeF)) continue;
            const double loTime = static_cast<double>(loTimeF);
            const double hiTime = static_cast<double>(hiTimeF);
            if (hiTime >= targetTimeMs && loTime <= targetTimeMs) {
                const float* loPos = reinterpret_cast<const float*>(loRec + 0x08);
                const float* hiPos = reinterpret_cast<const float*>(hiRec + 0x08);
                const double span = hiTime - loTime;
                if (loRec[0x04] != 0 && hiRec[0x04] != 0 &&
                    isFiniteVec3(loPos) && isFiniteVec3(hiPos) &&
                    span > 0.0 && span < 500.0) {
                    const float frac = static_cast<float>(
                        std::clamp((targetTimeMs - loTime) / span, 0.0, 1.0));
                    outPos[0] = loPos[0] + (hiPos[0] - loPos[0]) * frac;
                    outPos[1] = loPos[1] + (hiPos[1] - loPos[1]) * frac;
                    outPos[2] = loPos[2] + (hiPos[2] - loPos[2]) * frac;
                    resolved = true;
                }
                break;
            }
        }
        if (!resolved) {
            const uint8_t* tailRec = recPtr(tail);
            const float tailTime = *reinterpret_cast<const float*>(tailRec + 0x00);
            const float* tailPos = reinterpret_cast<const float*>(tailRec + 0x08);
            if (tailRec[0x04] != 0 && std::isfinite(tailTime) &&
                targetTimeMs < static_cast<double>(tailTime) && isFiniteVec3(tailPos)) {
                outPos[0] = tailPos[0];
                outPos[1] = tailPos[1];
                outPos[2] = tailPos[2];
            } else {
                outPos[0] = newestPos[0];
                outPos[1] = newestPos[1];
                outPos[2] = newestPos[2];
            }
        }
    } else if (targetTimeMs > newestTimeD) {
        const double dtSec = std::clamp((targetTimeMs - newestTimeD) * 0.001, 0.0, 0.15);
        const float* rawVel = reinterpret_cast<const float*>(newest + 0x14);
        float vel[3] = {0.0f, 0.0f, 0.0f};
        if (isFiniteVec3(rawVel)) {
            vel[0] = rawVel[0];
            vel[1] = rawVel[1];
            vel[2] = rawVel[2];
        }
        if (newest[0x98] != 0 && vel[1] < 0.0f) {
            vel[1] = 0.0f;
        }
        const float speedSq = vel[0] * vel[0] + vel[1] * vel[1] + vel[2] * vel[2];
        if (speedSq > 144.0f) {
            const float s = 12.0f / std::sqrt(speedSq);
            vel[0] *= s;
            vel[1] *= s;
            vel[2] *= s;
        }
        const float dtF = static_cast<float>(dtSec);
        outPos[0] = newestPos[0] + vel[0] * dtF;
        outPos[1] = newestPos[1] + vel[1] * dtF;
        outPos[2] = newestPos[2] + vel[2] * dtF;
    } else {
        outPos[0] = newestPos[0];
        outPos[1] = newestPos[1];
        outPos[2] = newestPos[2];
    }

    if (!isFiniteVec3(outPos)) return false;

    void** rVt = *reinterpret_cast<void***>(remoteSoldier);
    if (!rVt || !isReadable(rVt + (0x80 / 4), sizeof(void*))) return false;
    using FnObjGetMat = const float*(__thiscall*)(void*);
    const float* renderMat = reinterpret_cast<FnObjGetMat>(rVt[0x80 / 4])(remoteSoldier);
    if (!renderMat || !isReadable(renderMat, 16 * sizeof(float)) || !isFiniteVec3(renderMat + 12)) {
        return false;
    }

    const float dx = outPos[0] - renderMat[12];
    const float dy = outPos[1] - renderMat[13];
    const float dz = outPos[2] - renderMat[14];
    return (dx * dx + dy * dy + dz * dz) <= 16.0f; // <= 4.0 m sanity bound
}

float getSoldierCollisionHeight(void* soldier) {
    if (!soldier || !g_exeBase || !isReadable(static_cast<const uint8_t*>(soldier) + 0x15C, 4)) {
        return 1.7f;
    }
    void* iSol = static_cast<uint8_t*>(soldier) + 0x15C;
    void** solVt = *reinterpret_cast<void***>(iSol);
    if (!solVt || !isReadable(solVt, 0x70)) return 1.7f;

    using FnGetPose = int(__thiscall*)(void*);
    using FnGetHeight = float(__thiscall*)(void*);
    const int pose = reinterpret_cast<FnGetPose>(solVt[0x38 / 4])(iSol);

    float crouchH = 1.4f;
    const auto* ppCrouch = reinterpret_cast<float* const*>(
        g_exeBase + proffsets::exe::kGlobal_SoldierCrouchHeight);
    if (isReadable(ppCrouch, sizeof(void*)) && *ppCrouch &&
        isReadable(*ppCrouch, sizeof(float)) && std::isfinite(**ppCrouch)) {
        crouchH = **ppCrouch;
    }
    float proneH = 0.8f;
    const auto* ppProne = reinterpret_cast<float* const*>(
        g_exeBase + proffsets::exe::kGlobal_SoldierProneHeight);
    if (isReadable(ppProne, sizeof(void*)) && *ppProne &&
        isReadable(*ppProne, sizeof(float)) && std::isfinite(**ppProne)) {
        proneH = **ppProne;
    }

    if (pose == 1 || pose == 3) return crouchH;
    if (pose == 2) return proneH;
    const float standH = reinterpret_cast<FnGetHeight>(solVt[0x6C / 4])(iSol);
    return (std::isfinite(standH) && standH > 0.0f) ? standH : 1.7f;
}

void __fastcall hookCheckSoldierVsSoldier(void* first, void* second, float dt, float scale) {
    if (!g_origCheckSoldierVsSoldier) return;
    if (!first || !second || first == second || !std::isfinite(scale) || scale <= 0.0f) {
        g_origCheckSoldierVsSoldier(first, second, dt, scale);
        return;
    }

    void* localSoldier = getLocalFootSoldierForCollision();
    if (!localSoldier || (first != localSoldier && second != localSoldier)) {
        g_origCheckSoldierVsSoldier(first, second, dt, scale);
        return;
    }

    // Subcase A: remote ghost pushing local soldier during updateAllObjects using stale ghost state
    if (second == localSoldier) {
        if (isRemoteGhostObject(first)) {
            g_soldierCollSkipRemotePush.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        g_origCheckSoldierVsSoldier(first, second, dt, scale);
        return;
    }

    // Subcase B: local soldier checked against remote ghost -> resolve using server-aligned position
    void* secondNet = getObjectNetworkableNet(second);
    if (isRemoteGhostNet(secondNet)) {
        if (!isReadable(first, 0x4C) || !isReadable(second, 0x258)) {
            g_origCheckSoldierVsSoldier(first, second, dt, scale);
            return;
        }
        auto* fb = static_cast<uint8_t*>(first);
        auto* sb = static_cast<uint8_t*>(second);

        // Remote ragdoll soldiers must not shove the local soldier with frozen death snapshots
        if (*reinterpret_cast<void* const*>(sb + 0x254) != nullptr) {
            return;
        }

        void* firstNode = *reinterpret_cast<void* const*>(fb + 0x44);
        void* secondNode = *reinterpret_cast<void* const*>(sb + 0x44);
        if (!firstNode || !secondNode || !isReadable(firstNode, 4) || !isReadable(secondNode, 4)) {
            return;
        }
        void** fnVt = *reinterpret_cast<void***>(firstNode);
        void** snVt = *reinterpret_cast<void***>(secondNode);
        if (!fnVt || !snVt ||
            !isReadable(fnVt + (0x18 / 4), sizeof(void*)) ||
            !isReadable(snVt + (0x18 / 4), sizeof(void*))) {
            return;
        }
        using FnNodeGetEnabled = bool(__thiscall*)(void*);
        if (!reinterpret_cast<FnNodeGetEnabled>(fnVt[0x18 / 4])(firstNode) ||
            !reinterpret_cast<FnNodeGetEnabled>(snVt[0x18 / 4])(secondNode)) {
            return;
        }
        if (*reinterpret_cast<void* const*>(fb + 0x28) != nullptr ||
            *reinterpret_cast<void* const*>(sb + 0x28) != nullptr) {
            return;
        }
        void* firstResp = *reinterpret_cast<void* const*>(fb + 0x48);
        if (!firstResp || !g_fnSoldierInternalImpulseOn) {
            return;
        }

        const auto* pWorldTime = reinterpret_cast<const double*>(
            g_exeBase + proffsets::exe::kGlobal_WorldTime);
        float remotePos[3] = {0.0f, 0.0f, 0.0f};
        if (!isReadable(pWorldTime, sizeof(double))) {
            g_origCheckSoldierVsSoldier(first, second, dt, scale);
            return;
        }
        const double targetTimeMs = (*pWorldTime) * 1000.0;
        if (!std::isfinite(targetTimeMs) ||
            !computeServerAlignedRemoteSoldierPos(second, secondNet, targetTimeMs, remotePos)) {
            g_origCheckSoldierVsSoldier(first, second, dt, scale);
            return;
        }

        void** firstVt = *reinterpret_cast<void***>(first);
        if (!firstVt || !isReadable(firstVt + (0x80 / 4), sizeof(void*))) {
            g_origCheckSoldierVsSoldier(first, second, dt, scale);
            return;
        }
        using FnObjGetMat = const float*(__thiscall*)(void*);
        const float* firstMat = reinterpret_cast<FnObjGetMat>(firstVt[0x80 / 4])(first);
        if (!firstMat || !isReadable(firstMat, 16 * sizeof(float)) || !isFiniteVec3(firstMat + 12)) {
            g_origCheckSoldierVsSoldier(first, second, dt, scale);
            return;
        }
        const float firstPos[3] = {firstMat[12], firstMat[13], firstMat[14]};

        float pivotHeight = 1.0f;
        const auto* ppPivot = reinterpret_cast<float* const*>(
            g_exeBase + proffsets::exe::kGlobal_SoldierPivotHeight);
        if (isReadable(ppPivot, sizeof(void*)) && *ppPivot &&
            isReadable(*ppPivot, sizeof(float)) && std::isfinite(**ppPivot)) {
            pivotHeight = **ppPivot;
        }

        const float firstH = getSoldierCollisionHeight(first);
        const float secondH = getSoldierCollisionHeight(second);
        const float firstMin = firstPos[1] - pivotHeight;
        const float firstMax = firstPos[1] + firstH - pivotHeight;
        const float secondMin = remotePos[1] - pivotHeight;
        const float secondMax = remotePos[1] + secondH - pivotHeight;

        g_soldierCollAlignedChecks.fetch_add(1, std::memory_order_relaxed);
        if (firstMin > secondMax || secondMin > firstMax) {
            return;
        }

        const float dx = remotePos[0] - firstPos[0];
        const float dz = remotePos[2] - firstPos[2];
        const float distSq = dx * dx + dz * dz;

        if (!isReadable(fb + 0x15C, 4)) return;
        void* iSol = fb + 0x15C;
        void** solVt = *reinterpret_cast<void***>(iSol);
        if (!solVt || !isReadable(solVt + (0x68 / 4), sizeof(void*))) return;
        using FnGetRadius = float(__thiscall*)(void*);
        const float radius = reinterpret_cast<FnGetRadius>(solVt[0x68 / 4])(iSol);
        if (!std::isfinite(radius) || radius <= 0.0f) return;

        const float diameter = radius * scale * 2.0f;
        if (distSq > diameter * diameter) {
            return;
        }

        const float dist = std::sqrt(distSq);
        float normal[3];
        if (dist >= 0.0099999998f) {
            normal[0] = dx / dist;
            normal[1] = 0.0f;
            normal[2] = dz / dist;
        } else {
            normal[0] = 0.0f;
            normal[1] = 0.0f;
            normal[2] = 1.0f;
        }
        const float depth = diameter - dist;
        const float zeroVec[3] = {0.0f, 0.0f, 0.0f};
        // Apply impulse ONLY to the local soldier response so the remote ghost is never polluted across replays
        g_fnSoldierInternalImpulseOn(firstResp, zeroVec, normal, depth, 47, 47, 0u);
        g_soldierCollAlignedHits.fetch_add(1, std::memory_order_relaxed);
        return;
    }

    // Subcase C: any other pair
    g_origCheckSoldierVsSoldier(first, second, dt, scale);
}

} // namespace

void installNetQol(uintptr_t exeBase, const QolConfig& cfg, LogFn logFn) {
    g_exeBase = exeBase;
    g_cfg = cfg;
    g_logFn = logFn;

    if (cfg.netInterpFix) {
        // 0x004D3F00: 55 8B EC 51 53 8B 5D 08
        static const uint8_t kExpected[8] = {0x55, 0x8B, 0xEC, 0x51, 0x53, 0x8B, 0x5D, 0x08};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_GameClient_SetConnType);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookSetConnectionType),
                                    kExpected, sizeof(kExpected),
                                    reinterpret_cast<void**>(&g_origSetConnType));
        if (tramp) {
            if (logFn) {
                logFn("net_interp: installed at %p (force_lan=%d interp_ms=%d extrap_ms=%d)",
                      target, cfg.forceLanRate ? 1 : 0, cfg.interpMs, cfg.extrapMs);
            }
        } else {
            if (logFn) logFn("net_interp: prologue mismatch at %p", target);
        }
    }

    if (cfg.netSocketTuning) {
        // UDPSocket::create (0x006AD0C0): 55 8B EC 81 EC 08 01 00 00
        static const uint8_t kUdpExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x08, 0x01, 0x00, 0x00};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_UDPSocket_Create);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookUdpSocketCreate),
                                    kUdpExpected, sizeof(kUdpExpected),
                                    reinterpret_cast<void**>(&g_origUdpCreate));
        if (tramp) {
            if (logFn) logFn("net_socket_tuning: installed at %p", target);
        } else {
            if (logFn) logFn("net_socket_tuning: prologue mismatch at %p", target);
        }
    }

    if (cfg.netQosPriority) {
        // UDPSocket::connect (0x006AD5C0): 55 8B EC 56 6A 00
        static const uint8_t kConnExpected[6] = {0x55, 0x8B, 0xEC, 0x56, 0x6A, 0x00};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_UDPSocket_Connect);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookUdpSocketConnect),
                                    kConnExpected, sizeof(kConnExpected),
                                    reinterpret_cast<void**>(&g_origUdpConnect));
        if (tramp) {
            if (logFn) logFn("net_qos_priority: installed at %p (qWave AudioVideo + IP_TOS AF41 fallback)", target);
        } else {
            if (logFn) logFn("net_qos_priority: prologue mismatch at %p", target);
        }
    }

    if (cfg.fixRemoteSoldierInterp) {
        // Assign helper pointers BEFORE activating the detour
        g_fnSoldierPredictSetTrans = reinterpret_cast<FnSoldierPredictSetTrans>(
            exeBase + proffsets::exe::kFn_SoldierNet_PredictSetTrans);
        g_fnSoldierUpdateTrans = reinterpret_cast<FnSoldierVoid>(
            exeBase + proffsets::exe::kFn_Soldier_UpdateTransform);
        g_fnSoldierUpdateCam = reinterpret_cast<FnSoldierVoid>(
            exeBase + proffsets::exe::kFn_Soldier_UpdateCamTransform);
        // SoldierNetworkable::setPredictedState (0x0062CF90): 55 8B EC 83 EC 08
        static const uint8_t kPredExpected[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_SoldierNet_SetPredState);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookSoldierSetPredState),
                                    kPredExpected, sizeof(kPredExpected),
                                    reinterpret_cast<void**>(&g_origSoldierSetPred));
        if (tramp) {
            if (logFn) logFn("fix_remote_soldier_interp: installed at %p (mode=%d max_ms=%d)",
                             target, cfg.infantryInterpMode, cfg.infantryInterpMaxMs);
        } else {
            if (logFn) logFn("fix_remote_soldier_interp: prologue mismatch at %p", target);
        }

        // SoldierNetworkable::predict (0x0062D130): 55 8B EC 83 EC 74
        static const uint8_t kSoldierPredExpected[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x74};
        void* predTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_SoldierNet_Predict);
        void* predTramp = installDetour(predTarget, reinterpret_cast<const void*>(&hookSoldierPredict),
                                        kSoldierPredExpected, sizeof(kSoldierPredExpected),
                                        reinterpret_cast<void**>(&g_origSoldierPredict));
        if (predTramp) {
            if (logFn) logFn("fix_remote_soldier_sink: installed at %p", predTarget);
        } else {
            if (logFn) logFn("fix_remote_soldier_sink: prologue mismatch at %p", predTarget);
        }
    }

    // Disable retail ClientConnection::m_useAutoPingAdjust when Mode 2 adaptive interp OR explicit
    // net_interp_fix (interp_ms > 0) manages NetworkManager::m_interpolationTime, so retail's 2.5s
    // packetTimeMs+queueTimeMs writer does not clobber our managed window.
    const bool wantDisableAutoPing =
        (cfg.fixRemoteSoldierInterp && cfg.infantryInterpMode == 2) ||
        (cfg.netInterpFix && cfg.interpMs > 0);
    if (wantDisableAutoPing) {
        auto* pAutoPing = reinterpret_cast<uint8_t*>(exeBase + proffsets::exe::kGlobal_ClientConn_AutoPing);
        if (isReadable(pAutoPing, 1)) {
            g_savedAutoPingVal = *pAutoPing;
            g_savedAutoPingValid = true;
            *pAutoPing = 0;
            if (logFn) {
                logFn("net_autoping_guard: disabled retail m_useAutoPingAdjust (saved=%u, mode2=%d net_interp_fix=%d)",
                      static_cast<unsigned>(g_savedAutoPingVal),
                      (cfg.fixRemoteSoldierInterp && cfg.infantryInterpMode == 2) ? 1 : 0,
                      (cfg.netInterpFix && cfg.interpMs > 0) ? 1 : 0);
            }
        }
    }

    if (cfg.fixRemoteTurretInterp) {
        // Assign helper pointer BEFORE activating the detour
        g_fnRotBundleSetState = reinterpret_cast<FnRotBundleSetState>(
            exeBase + proffsets::exe::kFn_RotBundle_SetState);
        // RotationalBundleNetworkable::predict (0x00631C80): 55 8B EC 81 EC 90 00 00 00
        static const uint8_t kRotPredExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_RotBundleNet_Predict);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookRotBundlePredict),
                                    kRotPredExpected, sizeof(kRotPredExpected),
                                    reinterpret_cast<void**>(&g_origRotBundlePredict));
        if (tramp) {
            if (logFn) logFn("fix_remote_turret_interp: installed at %p (16-slot ring)", target);
        } else {
            if (logFn) logFn("fix_remote_turret_interp: prologue mismatch at %p", target);
        }
    }

    // Install upgraded 32-slot SimpleObjectNetworkable::predict when explicitly enabled OR when
    // Mode 2 adaptive interp raises global m_interpolationTime past retail's 4-slot (100ms) ring.
    const bool enableVehInterp =
        cfg.fixRemoteVehicleInterp || (cfg.fixRemoteSoldierInterp && cfg.infantryInterpMode == 2);
    if (enableVehInterp) {
        // Assign helper pointers BEFORE activating the detour
        g_fnSetSleepinessRec = reinterpret_cast<FnSetSleepinessRec>(
            exeBase + proffsets::exe::kFn_SetSleepinessRecursive);
        g_fnQuatToMat = reinterpret_cast<FnQuatToMat>(
            exeBase + proffsets::exe::kFn_Quat_ToMat);
        // SimpleObjectNetworkable::predict (0x0062F7D0): 55 8B EC 81 EC DC 00 00 00
        static const uint8_t kVehPredExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xDC, 0x00, 0x00, 0x00};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_SimpleObjNet_Predict);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookSimpleObjPredict),
                                    kVehPredExpected, sizeof(kVehPredExpected),
                                    reinterpret_cast<void**>(&g_origSimpleObjPredict));
        if (tramp) {
            if (logFn) {
                logFn("fix_remote_vehicle_interp: installed at %p (32-slot Hermite + rewind parity, auto_mode2=%d)",
                      target, cfg.fixRemoteVehicleInterp ? 0 : 1);
            }
        } else {
            if (logFn) logFn("fix_remote_vehicle_interp: prologue mismatch at %p", target);
        }
    }

    if (cfg.fixRemoteProjectileInterp) {
        // Patch bogus pre-bracket newest-prev < 500ms check at 0x00637691 (0F 8A 14 01 00 00 -> 6x NOP)
        static const uint8_t kProjDtExpected[6] = {0x0F, 0x8A, 0x14, 0x01, 0x00, 0x00};
        static const uint8_t kProjDtNops[6] = {0x90, 0x90, 0x90, 0x90, 0x90, 0x90};
        void* dtSite = reinterpret_cast<void*>(exeBase + proffsets::exe::kPatch_ProjNet_PreBracketDt);
        const bool dtPatched =
            verifyBytes(dtSite, kProjDtExpected, sizeof(kProjDtExpected)) &&
            writeBytes(dtSite, kProjDtNops, sizeof(kProjDtNops));
        if (logFn) {
            logFn("fix_remote_projectile_interp: pre-bracket dt patch at %p %s",
                  dtSite, dtPatched ? "applied" : "skipped (bytes mismatch)");
        }

        // GenericProjectileNetworkable::predict (0x00637120): 55 8B EC 81 EC 14 01 00 00
        static const uint8_t kProjPredExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x14, 0x01, 0x00, 0x00};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_ProjNet_Predict);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookProjectilePredict),
                                    kProjPredExpected, sizeof(kProjPredExpected),
                                    reinterpret_cast<void**>(&g_origProjPredict));
        if (tramp) {
            if (logFn) logFn("fix_remote_projectile_interp: installed at %p", target);
        } else {
            if (logFn) logFn("fix_remote_projectile_interp: prologue mismatch at %p", target);
        }
    }

    if (cfg.remoteWeaponDeviation) {
        std::memset(g_remoteSoldierDevTrack, 0, sizeof(g_remoteSoldierDevTrack));
        // GameClient::stepWorld (0x005C0460): 55 8B EC 83 EC 0C
        static const uint8_t kStepWorldExpected[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x0C};
        void* swTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_GameStepWorld);
        void* swTramp = installDetour(swTarget, reinterpret_cast<const void*>(&hookGameClientStepWorld),
                                      kStepWorldExpected, sizeof(kStepWorldExpected),
                                      reinterpret_cast<void**>(&g_origStepWorld));

        // DeviationComp::postFire (0x00623770): 55 8B EC 81 EC 98 00 00 00
        static const uint8_t kDevPfExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x98, 0x00, 0x00, 0x00};
        void* devTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_DeviationComp_PostFire);
        void* devTramp = installDetour(devTarget, reinterpret_cast<const void*>(&hookDeviationCompPostFire),
                                       kDevPfExpected, sizeof(kDevPfExpected),
                                       reinterpret_cast<void**>(&g_origDeviationPostFire));

        if (logFn) {
            logFn("remote_weapon_deviation: stepWorld=%d(%p) devPostFire=%d(%p)",
                  swTramp ? 1 : 0, swTarget, devTramp ? 1 : 0, devTarget);
        }
    }

    if (cfg.fixRecoilReplay || cfg.recoilSnapSmoothMs > 0) {
        // SoldierBasedRecoilComp::postFire (0x006092B0): 55 8B EC 83 EC 10
        // Always hook when recoil_snap_smooth_ms > 0 too so aim snap smoothing stays strictly
        // gated to active post-fire recoil windows.
        static const uint8_t kPostFireExpected[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x10};
        void* pfTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_SoldierRecoil_PostFire);
        void* pfTramp = installDetour(pfTarget, reinterpret_cast<const void*>(&hookRecoilPostFire),
                                      kPostFireExpected, sizeof(kPostFireExpected),
                                      reinterpret_cast<void**>(&g_origRecoilPostFire));

        if (cfg.fixRecoilReplay) {
            // GameClient::handleControlObjectState (0x004D4B30): 55 8B EC 81 EC 3C 01 00 00
            static const uint8_t kCtrlExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x3C, 0x01, 0x00, 0x00};
            void* ctrlTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_GameClient_HandleCtrlState);
            void* ctrlTramp = installDetour(ctrlTarget, reinterpret_cast<const void*>(&hookHandleControlObjectState),
                                            kCtrlExpected, sizeof(kCtrlExpected),
                                            reinterpret_cast<void**>(&g_origHandleCtrlObjState));

            // Vanilla BF2 fallback (no conflict with rhooks.dll, which bypasses 0x00609170 via 0x006096DB/EB):
            // SoldierBasedRecoilComp::getRecoil (0x00609170): 55 8B EC 83 EC 08
            static const uint8_t kGetRecoilExpected[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08};
            void* grTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_SoldierRecoil_GetRecoil);
            void* grTramp = installDetour(grTarget, reinterpret_cast<const void*>(&hookRecoilGetRecoil),
                                          kGetRecoilExpected, sizeof(kGetRecoilExpected),
                                          reinterpret_cast<void**>(&g_origRecoilGetRecoil));

            if (logFn) {
                logFn("fix_recoil_replay: postFire=%d(%p) handleCtrlObjState=%d(%p) vanillaGetRecoil=%d(%p)",
                      pfTramp ? 1 : 0, pfTarget, ctrlTramp ? 1 : 0, ctrlTarget, grTramp ? 1 : 0, grTarget);
            }
            resolveRhooksRecoilCacheOnce(false);
        } else if (logFn) {
            logFn("recoil_snap_smooth: postFire window gate=%d(%p)", pfTramp ? 1 : 0, pfTarget);
        }
    }

    if (cfg.recoilSnapSmoothMs > 0 || cfg.posSnapSmoothMs > 0) {
        // GhostManager::readControlObjectState (0x005B9860): 55 8B EC 81 EC 44 01 00 00
        static const uint8_t kReadCtrlExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x44, 0x01, 0x00, 0x00};
        void* rcTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_GhostMgr_ReadCtrlObjState);
        void* rcTramp = installDetour(rcTarget, reinterpret_cast<const void*>(&hookGhostReadControlObjectState),
                                      kReadCtrlExpected, sizeof(kReadCtrlExpected),
                                      reinterpret_cast<void**>(&g_origGhostReadCtrlState));
        if (rcTramp) {
            if (logFn) {
                logFn("reconcile_snap_smooth: installed at %p (aim_tau=%dms pos_tau=%dms)",
                      rcTarget, cfg.recoilSnapSmoothMs, cfg.posSnapSmoothMs);
            }
        } else {
            if (logFn) logFn("reconcile_snap_smooth: prologue mismatch at %p", rcTarget);
        }
    }

    if (cfg.fixReplayPrevTransform) {
        // Call site inside GameClient::handleControlObjectState (0x004D4CF2): E8 39 E4 0D 00 -> call 0x005B3130
        static const uint8_t kExpectedCall[5] = {0xE8, 0x39, 0xE4, 0x0D, 0x00};
        void* site = reinterpret_cast<void*>(exeBase + proffsets::exe::kCallSite_Replay_MobileColl);
        g_fnPerformMobileCollUpdate = reinterpret_cast<FnPerformMobileCollUpdate>(
            exeBase + proffsets::exe::kFn_PerformMobileCollUpdate);
        std::atomic_thread_fence(std::memory_order_release);
        const bool ok = verifyBytes(site, kExpectedCall, sizeof(kExpectedCall)) &&
                        patchCall(site, reinterpret_cast<const void*>(&hookReplayMobileCollision));
        if (logFn) {
            logFn("fix_replay_prev_transform: call site %p %s",
                  site, ok ? "patched" : "skipped (bytes mismatch)");
        }
    }

    if (cfg.fixSoldierCollisionSync) {
        // Assign helper pointer BEFORE activating the detour
        g_fnSoldierInternalImpulseOn = reinterpret_cast<FnSoldierInternalImpulseOn>(
            exeBase + proffsets::exe::kFn_SoldierResp_InternalImpulseOn);
        std::atomic_thread_fence(std::memory_order_release);
        // SoldierResponsePhysics::checkVsSoldier (0x006ED4C0): 55 8B EC 81 EC 38 01 00 00
        static const uint8_t kSolCollExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x38, 0x01, 0x00, 0x00};
        void* scTarget = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_SoldierResp_CheckVsSoldier);
        void* scTramp = installDetour(scTarget, reinterpret_cast<const void*>(&hookCheckSoldierVsSoldier),
                                      kSolCollExpected, sizeof(kSolCollExpected),
                                      reinterpret_cast<void**>(&g_origCheckSoldierVsSoldier));
        if (scTramp) {
            if (logFn) logFn("fix_soldier_collision_sync: installed at %p", scTarget);
        } else {
            if (logFn) logFn("fix_soldier_collision_sync: prologue mismatch at %p", scTarget);
        }
    }
}

void shutdownNetQol(bool underLoaderLock) {
    clearVisualSnapError();
    clearVisualPosSnapError();
    resetRecoilShotHistory(nullptr);
    std::memset(g_remoteSoldierDevTrack, 0, sizeof(g_remoteSoldierDevTrack));
    std::memset(g_soldierExtTracks, 0, sizeof(g_soldierExtTracks));
    std::memset(g_turretExtTracks, 0, sizeof(g_turretExtTracks));
    std::memset(g_vehExtTracks, 0, sizeof(g_vehExtTracks));
    if (g_savedAutoPingValid && g_exeBase) {
        auto* pAutoPing = reinterpret_cast<uint8_t*>(g_exeBase + proffsets::exe::kGlobal_ClientConn_AutoPing);
        if (isReadable(pAutoPing, 1)) {
            *pAutoPing = g_savedAutoPingVal;
        }
        g_savedAutoPingValid = false;
    }

    AcquireSRWLockExclusive(&g_qosLock);
    g_qosShutDown = true;
    HANDLE handle = g_qosHandle;
    HMODULE mod = g_qwaveMod;
    FnQosRemoveSocketFromFlow fnRemove = g_fnQosRemoveSocketFromFlow;
    FnQosCloseHandle fnClose = g_fnQosCloseHandle;

    if (!underLoaderLock && handle) {
        for (auto& entry : g_qosFlowsTable) {
            if (entry.sock != 0 && entry.flowId != 0 && fnRemove) {
                fnRemove(handle, entry.sock, entry.flowId, 0);
            }
            entry.sock = 0;
            entry.flowId = 0;
        }
        if (fnClose) {
            fnClose(handle);
        }
    } else {
        for (auto& entry : g_qosFlowsTable) {
            entry.sock = 0;
            entry.flowId = 0;
        }
    }

    g_qosHandle = nullptr;
    g_fnQosCreateHandle = nullptr;
    g_fnQosCloseHandle = nullptr;
    g_fnQosAddSocketToFlow = nullptr;
    g_fnQosRemoveSocketFromFlow = nullptr;
    g_qwaveMod = nullptr;
    ReleaseSRWLockExclusive(&g_qosLock);

    if (!underLoaderLock && mod) {
        FreeLibrary(mod);
    }
}

void logNetQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("net_stats: setConnectionType_calls=%u last_type=%d interp=%ums extrap=%ums tuned_sockets=%u qos_flows=%u qos_failures=%u tos_tagged=%u remote_soldier_interps=%llu soldier_wraps=%llu soldier_extraps=%llu soldier_sink_clamps=%llu soldier_underflows=%llu soldier_yaw_clamps=%llu soldier_hermite=%llu soldier_damped_extrap=%llu soldier_settles=%llu soldier_err_smooths=%llu adaptive_interp=%ums remote_turret_interps=%llu turret_extraps=%llu turret_wraps=%llu veh_interps=%llu veh_hermite=%llu veh_extraps=%llu veh_rot_extraps=%llu veh_underflows=%llu veh_vel_clamps=%llu veh_settles=%llu veh_err_smooths=%llu proj_underflows=%llu proj_vel_clamps=%llu rem_dev_soldiers=%llu rem_dev_vehs=%llu rem_dev_shots=%llu rem_dev_spread=%llu recoil_shots=%llu recoil_tick_remaps=%llu recoil_cache_syncs=%llu recoil_vanilla_overrides=%llu recoil_snaps_smoothed=%llu recoil_smooth_frames=%llu recoil_max_snap_deg=%.2f pos_snaps_smoothed=%llu pos_veh_snaps=%llu pos_smooth_frames=%llu pos_max_snap_cm=%.1f replay_prev_trans=%llu sol_coll_skip_rem=%llu sol_coll_aligned=%llu sol_coll_hits=%llu",
          g_setConnCalls.load(std::memory_order_relaxed),
          g_lastAppliedType.load(std::memory_order_relaxed),
          g_lastAppliedInterp.load(std::memory_order_relaxed),
          g_lastAppliedExtrap.load(std::memory_order_relaxed),
          g_tunedSockets.load(std::memory_order_relaxed),
          g_qosFlows.load(std::memory_order_relaxed),
          g_qosFailures.load(std::memory_order_relaxed),
          g_tosTaggedSockets.load(std::memory_order_relaxed),
          static_cast<unsigned long long>(g_remoteSoldierInterps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierSeamWraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierExtraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierSinkClamps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierUnderflows.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierYawClamps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierHermiteInterps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierDampedExtraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierSmoothSettles.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierErrSmooths.load(std::memory_order_relaxed)),
          g_adaptiveInterpLastMs.load(std::memory_order_relaxed),
          static_cast<unsigned long long>(g_remoteTurretInterps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteTurretExtraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteTurretSeamWraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleInterps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleHermiteInterps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleExtraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleRotExtraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleUnderflows.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleVelClamps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleSettles.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_vehicleErrSmooths.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_projUnderflows.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_projVelClamps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteDevSoldierTicks.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteDevVehicleTicks.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteDevShots.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteDevSpreadShots.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_recoilShotsRecorded.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_recoilTickRemaps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_recoilCacheSyncs.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_recoilVanillaOverrides.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_recoilSnapsSmoothed.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_recoilSmoothFrames.load(std::memory_order_relaxed)),
          static_cast<double>(g_recoilMaxSnapMdeg.load(std::memory_order_relaxed)) / 1000.0,
          static_cast<unsigned long long>(g_posSnapsSmoothed.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_posVehSnapsSmoothed.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_posSmoothFrames.load(std::memory_order_relaxed)),
          static_cast<double>(g_posMaxSnapMm.load(std::memory_order_relaxed)) / 10.0,
          static_cast<unsigned long long>(g_replayPrevTransUpdates.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_soldierCollSkipRemotePush.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_soldierCollAlignedChecks.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_soldierCollAlignedHits.load(std::memory_order_relaxed)));
}

} // namespace prqol
