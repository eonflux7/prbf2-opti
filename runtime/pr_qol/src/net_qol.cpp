#include "net_qol.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

#include "pr_offsets.h"

namespace prqol {

namespace {

// Minimal Winsock & qWave constants/types so pr_qol.dll stays free of extra static imports
constexpr int kSolSocket = 0xFFFF;
constexpr int kSoSndBuf = 0x1001;
constexpr int kSoRcvBuf = 0x1002;
constexpr DWORD kSioUdpConnReset = 0x9800000Cu; // _WSAIOW(IOC_VENDOR, 12)
constexpr uintptr_t kInvalidSocket = ~uintptr_t(0);

// qWave (qwave.dll) ABI definitions (Win Vista+)
struct QosVersion {
    USHORT majorVersion;
    USHORT minorVersion;
};
constexpr DWORD kQosTrafficTypeAudioVideo = 3; // DSCP 40 / WMM AC_VI (recommended for real-time games)
constexpr DWORD kQosNonAdaptiveFlow = 2;

using FnSetSockOpt = int(WINAPI*)(uintptr_t s, int level, int optname, const char* optval, int optlen);
using FnWsaIoctl = int(WINAPI*)(uintptr_t s, DWORD code, void* inBuf, DWORD inLen,
                                void* outBuf, DWORD outLen, DWORD* bytesRet,
                                void* overlapped, void* completion);
using FnQosCreateHandle = BOOL(WINAPI*)(const QosVersion* version, PHANDLE qosHandle);
using FnQosCloseHandle = BOOL(WINAPI*)(HANDLE qosHandle);
using FnQosAddSocketToFlow = BOOL(WINAPI*)(HANDLE qosHandle, uintptr_t socket, const void* destAddr,
                                           DWORD trafficType, DWORD flags, ULONG* flowId);

uintptr_t g_exeBase = 0;
QolConfig g_cfg{};
LogFn g_logFn = nullptr;

using FnSetConnectionType = void(__thiscall*)(void* thisPtr, int connType);
using FnUdpSocketCreate = bool(__thiscall*)(void* thisPtr, bool blocking);
using FnUdpSocketConnect = bool(__thiscall*)(void* thisPtr, const void* peerAddr, bool blocking);
using FnSoldierSetPredState = void(__thiscall*)(void* thisPtr, void* soldier,
                                                const void* update1, const void* update2, float fraction);
using FnSoldierVoid = void(__thiscall*)(void* soldier);
using FnRotBundlePredict = void(__thiscall*)(void* netObjThis, float now);
using FnRotBundleSetState = void(__thiscall*)(void* bundle);

FnSetConnectionType g_origSetConnType = nullptr;
FnUdpSocketCreate g_origUdpCreate = nullptr;
FnUdpSocketConnect g_origUdpConnect = nullptr;
FnSoldierSetPredState g_origSoldierSetPred = nullptr;
FnSoldierVoid g_fnSoldierUpdateTrans = nullptr;
FnSoldierVoid g_fnSoldierUpdateCam = nullptr;
FnRotBundlePredict g_origRotBundlePredict = nullptr;
FnRotBundleSetState g_fnRotBundleSetState = nullptr;

FnSetSockOpt g_fnSetSockOpt = nullptr;
FnWsaIoctl g_fnWsaIoctl = nullptr;
HMODULE g_qwaveMod = nullptr;
HANDLE g_qosHandle = nullptr;
FnQosCreateHandle g_fnQosCreateHandle = nullptr;
FnQosCloseHandle g_fnQosCloseHandle = nullptr;
FnQosAddSocketToFlow g_fnQosAddSocketToFlow = nullptr;
INIT_ONCE g_winsockInitOnce = INIT_ONCE_STATIC_INIT;
INIT_ONCE g_qwaveInitOnce = INIT_ONCE_STATIC_INIT;

std::atomic<uint32_t> g_setConnCalls{0};
std::atomic<int> g_lastAppliedType{-1};
std::atomic<uint32_t> g_lastAppliedInterp{0};
std::atomic<uint32_t> g_lastAppliedExtrap{0};
std::atomic<uint32_t> g_tunedSockets{0};
std::atomic<uint32_t> g_qosFlows{0};
std::atomic<uint64_t> g_remoteSoldierInterps{0};
std::atomic<uint64_t> g_remoteSoldierSeamWraps{0};
uint64_t g_remoteTurretInterps = 0;
uint64_t g_remoteTurretExtraps = 0;
uint64_t g_remoteTurretSeamWraps = 0;

BOOL CALLBACK resolveWinsockOnceCb(PINIT_ONCE, PVOID, PVOID*) {
    HMODULE ws2 = GetModuleHandleA("ws2_32.dll");
    if (!ws2) ws2 = LoadLibraryA("ws2_32.dll");
    if (ws2) {
        g_fnSetSockOpt = reinterpret_cast<FnSetSockOpt>(
            reinterpret_cast<void*>(GetProcAddress(ws2, "setsockopt")));
        g_fnWsaIoctl = reinterpret_cast<FnWsaIoctl>(
            reinterpret_cast<void*>(GetProcAddress(ws2, "WSAIoctl")));
    }
    if (!g_fnSetSockOpt) {
        HMODULE ws1 = GetModuleHandleA("wsock32.dll");
        if (ws1) {
            g_fnSetSockOpt = reinterpret_cast<FnSetSockOpt>(
                reinterpret_cast<void*>(GetProcAddress(ws1, "setsockopt")));
        }
    }
    return TRUE;
}

void resolveWinsockFns() {
    InitOnceExecuteOnce(&g_winsockInitOnce, resolveWinsockOnceCb, nullptr, nullptr);
}

void __fastcall hookSetConnectionType(void* thisPtr, void* /*edx*/, int connType) {
    uint8_t* netMgr = nullptr;
    uint32_t prevInterp = 100;
    if (g_exeBase) {
        netMgr = *reinterpret_cast<uint8_t**>(g_exeBase + proffsets::exe::kGlobal_NetworkManager);
        if (netMgr && isReadable(netMgr + proffsets::exe::kNetMgr_InterpTimeOff, 8)) {
            uint32_t cur = *reinterpret_cast<uint32_t*>(netMgr + proffsets::exe::kNetMgr_InterpTimeOff);
            if (cur >= 50 && cur <= 200) prevInterp = cur;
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
    if (netMgr && isReadable(netMgr + proffsets::exe::kNetMgr_InterpTimeOff, 8)) {
        uint32_t targetInterp = (g_cfg.interpMs > 0)
            ? static_cast<uint32_t>(std::clamp(g_cfg.interpMs, 50, 200))
            : prevInterp;
        uint32_t targetExtrap = static_cast<uint32_t>(std::clamp(g_cfg.extrapMs, 50, 1200));

        // Both visual interpolation and server-reported m_playerInterpolationTime read
        // NetworkManager::m_interpolationTime (+0x50), keeping client & server strictly matched.
        *reinterpret_cast<uint32_t*>(netMgr + proffsets::exe::kNetMgr_InterpTimeOff) = targetInterp;
        *reinterpret_cast<uint32_t*>(netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff) = targetExtrap;

        g_lastAppliedInterp.store(targetInterp, std::memory_order_relaxed);
        g_lastAppliedExtrap.store(targetExtrap, std::memory_order_relaxed);
    }

    g_lastAppliedType.store(effectiveType, std::memory_order_relaxed);
    uint32_t n = g_setConnCalls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (g_logFn && n <= 8) {
        g_logFn("net_interp: setConnectionType(%d -> %d) interp=%ums extrap=%ums",
                connType, effectiveType,
                g_lastAppliedInterp.load(std::memory_order_relaxed),
                g_lastAppliedExtrap.load(std::memory_order_relaxed));
    }
}

// UDPSocket::create (0x006AD0C0): raise kernel UDP buffers (512KB recv / 256KB send) and
// disable SIO_UDP_CONNRESET to prevent silent packet drops on 100-player bursts or ICMP errors.
bool __fastcall hookUdpSocketCreate(void* thisPtr, void* /*edx*/, bool blocking) {
    const bool ok = g_origUdpCreate(thisPtr, blocking);
    if (!ok || !thisPtr) return ok;

    const uintptr_t sock = *reinterpret_cast<const uintptr_t*>(static_cast<const uint8_t*>(thisPtr) + 0x04);
    if (sock != kInvalidSocket && sock != 0) {
        resolveWinsockFns();
        if (g_fnSetSockOpt) {
            const int rcvBuf = 524288; // 512 KB
            const int sndBuf = 262144; // 256 KB
            g_fnSetSockOpt(sock, kSolSocket, kSoRcvBuf, reinterpret_cast<const char*>(&rcvBuf), sizeof(rcvBuf));
            g_fnSetSockOpt(sock, kSolSocket, kSoSndBuf, reinterpret_cast<const char*>(&sndBuf), sizeof(sndBuf));
        }
        if (g_fnWsaIoctl) {
            BOOL newBehavior = FALSE;
            DWORD bytesReturned = 0;
            g_fnWsaIoctl(sock, kSioUdpConnReset, &newBehavior, sizeof(newBehavior),
                         nullptr, 0, &bytesReturned, nullptr, nullptr);
        }
        uint32_t n = g_tunedSockets.fetch_add(1, std::memory_order_relaxed) + 1;
        if (g_logFn && n <= 4) {
            g_logFn("net_socket_tuning: tuned UDP socket #%u (rcv=512KB snd=256KB connreset=0)", n);
        }
    }
    return ok;
}

BOOL CALLBACK resolveQwaveOnceCb(PINIT_ONCE, PVOID, PVOID*) {
    g_qwaveMod = LoadLibraryA("qwave.dll");
    if (!g_qwaveMod) {
        if (g_logFn) g_logFn("net_qos_priority: qwave.dll unavailable on this OS/runtime; skipping");
        return TRUE;
    }
    g_fnQosCreateHandle = reinterpret_cast<FnQosCreateHandle>(
        reinterpret_cast<void*>(GetProcAddress(g_qwaveMod, "QOSCreateHandle")));
    g_fnQosCloseHandle = reinterpret_cast<FnQosCloseHandle>(
        reinterpret_cast<void*>(GetProcAddress(g_qwaveMod, "QOSCloseHandle")));
    g_fnQosAddSocketToFlow = reinterpret_cast<FnQosAddSocketToFlow>(
        reinterpret_cast<void*>(GetProcAddress(g_qwaveMod, "QOSAddSocketToFlow")));
    if (g_fnQosCreateHandle) {
        QosVersion ver{1, 0};
        if (!g_fnQosCreateHandle(&ver, &g_qosHandle)) {
            g_qosHandle = nullptr;
            if (g_logFn) {
                g_logFn("net_qos_priority: QOSCreateHandle failed (err=%lu)",
                        static_cast<unsigned long>(GetLastError()));
            }
        }
    }
    return TRUE;
}

void resolveQwaveFns() {
    InitOnceExecuteOnce(&g_qwaveInitOnce, resolveQwaveOnceCb, nullptr, nullptr);
}

// UDPSocket::connect (0x006AD5C0): attach Windows qWave AudioVideo (WMM AC_VI / DSCP) flow
// once m_peerAddress (+0x1A) holds the real PR game server sockaddr_in.
bool __fastcall hookUdpSocketConnect(void* thisPtr, void* /*edx*/, const void* peerAddr, bool blocking) {
    const bool ok = g_origUdpConnect(thisPtr, peerAddr, blocking);
    if (!ok || !thisPtr) return ok;

    const auto* self = static_cast<const uint8_t*>(thisPtr);
    const uintptr_t sock = *reinterpret_cast<const uintptr_t*>(self + 0x04);
    const void* destSockAddr = self + 0x1A; // ISocket::Address m_peerAddress (16-byte sockaddr_in)
    if (sock != kInvalidSocket && sock != 0) {
        resolveQwaveFns();
        if (g_qosHandle && g_fnQosAddSocketToFlow) {
            ULONG flowId = 0;
            if (g_fnQosAddSocketToFlow(g_qosHandle, sock, destSockAddr,
                                       kQosTrafficTypeAudioVideo, kQosNonAdaptiveFlow, &flowId)) {
                uint32_t n = g_qosFlows.fetch_add(1, std::memory_order_relaxed) + 1;
                if (g_logFn && n <= 4) {
                    g_logFn("net_qos_priority: attached qWave AudioVideo flow #%u (flowId=%lu)",
                            n, static_cast<unsigned long>(flowId));
                }
            } else if (g_logFn && g_qosFlows.load(std::memory_order_relaxed) == 0) {
                g_logFn("net_qos_priority: QOSAddSocketToFlow failed (err=%lu)",
                        static_cast<unsigned long>(GetLastError()));
            }
        }
    }
    return ok;
}

inline float wrapAngleDiff180(float d, bool& wrapped) {
    while (d > 180.0f) {
        d -= 360.0f;
        wrapped = true;
    }
    while (d < -180.0f) {
        d += 360.0f;
        wrapped = true;
    }
    return d;
}

inline float wrapAngle180(float a) {
    while (a > 180.0f) a -= 360.0f;
    while (a < -180.0f) a += 360.0f;
    return a;
}

// RotationalBundleNetworkable::predict (0x00631C80, thisPtr = INetworkableObject* subobject at +0x3C):
// Fixes TWO verified retail PRBF2.exe bugs:
//   1. Off-by-one ring index at 0x00631D5B & 0x00631DEC: `(m_tail + m_count - 1) & 3` ALWAYS
//      equals `m_head` (`m_next`), making `lastUpdateSpan == 0` and `rec - prev == 0` so remote
//      turret extrapolation is completely broken during jitter/packet loss. Fix uses `(m_head + 3) & 3`.
//   2. Interpolation wrongly applied ±360-deg angle wrap to angular velocity `speed`, while
//      extrapolation lacked ±360-deg shortest-arc wrap on `rotation`.
void __fastcall hookRotBundlePredict(void* netObjThis, void* /*edx*/, float now) {
    if (!netObjThis || !g_fnRotBundleSetState || !g_exeBase) {
        if (g_origRotBundlePredict) g_origRotBundlePredict(netObjThis, now);
        return;
    }

    auto* esi = static_cast<uint8_t*>(netObjThis);
    // Verified retail offsets relative to INetworkableObject* (RotationalBundleNetworkable + 0x3C):
    //   -0x34 m_networkableInfo, -0x20 m_forceFullUpdate, -0x18 m_count,
    //   -0x14 m_head, -0x10 m_tail, -0x04 m_next, +0x08 m_object, +0x1C m_records (stride 0x30)
    const uint32_t head = *reinterpret_cast<const uint32_t*>(esi - 0x14) & 3u;
    *reinterpret_cast<uint32_t*>(esi - 0x04) = head; // m_next = m_head

    if (*(esi - 0x20) != 0) { // m_forceFullUpdate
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
    if (count == 0) return;
    const uint32_t tail = *reinterpret_cast<const uint32_t*>(esi - 0x10) & 3u;
    const float interpMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_InterpTimeOff));
    const float extrapMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff));

    const float predictTime = now - interpMs;
    const float newestTime = recTime(head);

    if (predictTime <= newestTime) {
        // Interpolate between bracketing records [lo, hi]
        if (count > 1 && count <= 4 && recTime(tail) <= predictTime) {
            uint32_t lo = tail;
            uint32_t hi = tail;
            bool found = false;
            for (uint32_t i = 1; i < count; ++i) {
                uint32_t idx = (tail + i) & 3u;
                hi = idx;
                if (recTime(idx) >= predictTime) {
                    found = true;
                    break;
                }
                lo = idx;
            }
            if (found) {
                const float t0 = recTime(lo);
                const float span = recTime(hi) - t0;
                if (span > 0.0f && span < 500.0f) {
                    const float frac = (span <= 1.0f) ? 1.0f : std::clamp((predictTime - t0) / span, 0.0f, 1.0f);
                    const float* s0 = recSpd(lo);
                    const float* s1 = recSpd(hi);
                    const float* r0 = recRot(lo);
                    const float* r1 = recRot(hi);
                    bool wrapped = false;
                    for (int a = 0; a < 3; ++a) {
                        spdDst[a] = s0[a] + (s1[a] - s0[a]) * frac;
                        const float diff = wrapAngleDiff180(r1[a] - r0[a], wrapped);
                        rotDst[a] = wrapAngle180(r0[a] + diff * frac);
                    }
                    g_fnRotBundleSetState(bundle);
                    ++g_remoteTurretInterps;
                    if (wrapped) ++g_remoteTurretSeamWraps;
                    return;
                }
            }
        }
    } else {
        // Extrapolate smoothly within extrapMs using actual previous record (head + 3) & 3
        const float over = predictTime - newestTime;
        if (over <= extrapMs) {
            const float* rCur = recRot(head);
            const float* sCur = recSpd(head);
            if (count > 1 && count <= 4) {
                const uint32_t prevIdx = (head + 3u) & 3u;
                const float span = newestTime - recTime(prevIdx);
                if (span > 1.0f && span < 500.0f) {
                    const float rawFrac = over / span;
                    // Smoothly damp extrapolation beyond 1 update interval so turrets never overspin
                    const float frac = (rawFrac <= 1.0f)
                        ? rawFrac
                        : std::min(1.0f + (rawFrac - 1.0f) * 0.5f, 1.75f);
                    const float* rPrev = recRot(prevIdx);
                    const float* sPrev = recSpd(prevIdx);
                    bool wrapped = false;
                    for (int a = 0; a < 3; ++a) {
                        spdDst[a] = sCur[a] + (sCur[a] - sPrev[a]) * std::min(frac, 0.5f);
                        const float diff = wrapAngleDiff180(rCur[a] - rPrev[a], wrapped);
                        rotDst[a] = wrapAngle180(rCur[a] + diff * frac);
                    }
                    g_fnRotBundleSetState(bundle);
                    ++g_remoteTurretExtraps;
                    if (wrapped) ++g_remoteTurretSeamWraps;
                    return;
                }
            } else if (count == 1) {
                const float dtSec = std::min(over, 100.0f) * 0.001f;
                for (int a = 0; a < 3; ++a) {
                    spdDst[a] = sCur[a];
                    rotDst[a] = wrapAngle180(rCur[a] + sCur[a] * dtSec);
                }
                g_fnRotBundleSetState(bundle);
                ++g_remoteTurretExtraps;
                return;
            }
        }
    }

    // Fallback snap to latest record (identical to retail snap tail)
    const float* rSnap = recRot(head);
    const float* sSnap = recSpd(head);
    for (int a = 0; a < 3; ++a) {
        spdDst[a] = sSnap[a];
        rotDst[a] = rSnap[a];
    }
    g_fnRotBundleSetState(bundle);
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
    if (!(fraction >= 0.0f && fraction <= 1.0f)) {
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

    if (!std::isfinite(f0) || !std::isfinite(f1) ||
        !std::isfinite(lr0) || !std::isfinite(lr1) ||
        !std::isfinite(ud0) || !std::isfinite(ud1)) {
        return;
    }

    float diff = f1 - f0;
    bool wrapped = false;
    while (diff > 180.0f) {
        diff -= 360.0f;
        wrapped = true;
    }
    while (diff < -180.0f) {
        diff += 360.0f;
        wrapped = true;
    }

    *reinterpret_cast<float*>(s + 0x224) = f0 + diff * fraction;
    *reinterpret_cast<float*>(s + 0x240) = lr0 + (lr1 - lr0) * fraction;
    *reinterpret_cast<float*>(s + 0x238) = ud0 + (ud1 - ud0) * fraction;

    g_fnSoldierUpdateTrans(soldier);
    g_fnSoldierUpdateCam(soldier);

    g_remoteSoldierInterps.fetch_add(1, std::memory_order_relaxed);
    if (wrapped) {
        g_remoteSoldierSeamWraps.fetch_add(1, std::memory_order_relaxed);
    }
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
                                    kExpected, sizeof(kExpected));
        if (tramp) {
            g_origSetConnType = reinterpret_cast<FnSetConnectionType>(tramp);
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
                                    kUdpExpected, sizeof(kUdpExpected));
        if (tramp) {
            g_origUdpCreate = reinterpret_cast<FnUdpSocketCreate>(tramp);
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
                                    kConnExpected, sizeof(kConnExpected));
        if (tramp) {
            g_origUdpConnect = reinterpret_cast<FnUdpSocketConnect>(tramp);
            if (logFn) logFn("net_qos_priority: installed at %p (qWave AudioVideo)", target);
        } else {
            if (logFn) logFn("net_qos_priority: prologue mismatch at %p", target);
        }
    }

    if (cfg.fixRemoteSoldierInterp) {
        // SoldierNetworkable::setPredictedState (0x0062CF90): 55 8B EC 83 EC 08
        static const uint8_t kPredExpected[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x08};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_SoldierNet_SetPredState);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookSoldierSetPredState),
                                    kPredExpected, sizeof(kPredExpected));
        if (tramp) {
            g_origSoldierSetPred = reinterpret_cast<FnSoldierSetPredState>(tramp);
            g_fnSoldierUpdateTrans = reinterpret_cast<FnSoldierVoid>(
                exeBase + proffsets::exe::kFn_Soldier_UpdateTransform);
            g_fnSoldierUpdateCam = reinterpret_cast<FnSoldierVoid>(
                exeBase + proffsets::exe::kFn_Soldier_UpdateCamTransform);
            if (logFn) logFn("fix_remote_soldier_interp: installed at %p", target);
        } else {
            if (logFn) logFn("fix_remote_soldier_interp: prologue mismatch at %p", target);
        }
    }

    if (cfg.fixRemoteTurretInterp) {
        // RotationalBundleNetworkable::predict (0x00631C80): 55 8B EC 81 EC 90 00 00 00
        static const uint8_t kRotPredExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00};
        void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_RotBundleNet_Predict);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookRotBundlePredict),
                                    kRotPredExpected, sizeof(kRotPredExpected));
        if (tramp) {
            g_origRotBundlePredict = reinterpret_cast<FnRotBundlePredict>(tramp);
            g_fnRotBundleSetState = reinterpret_cast<FnRotBundleSetState>(
                exeBase + proffsets::exe::kFn_RotBundle_SetState);
            if (logFn) logFn("fix_remote_turret_interp: installed at %p", target);
        } else {
            if (logFn) logFn("fix_remote_turret_interp: prologue mismatch at %p", target);
        }
    }
}

void shutdownNetQol() {
    if (g_qosHandle && g_fnQosCloseHandle) {
        g_fnQosCloseHandle(g_qosHandle);
        g_qosHandle = nullptr;
    }
    if (g_qwaveMod) {
        FreeLibrary(g_qwaveMod);
        g_qwaveMod = nullptr;
    }
}

void logNetQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("net_stats: setConnectionType_calls=%u last_type=%d interp=%ums extrap=%ums tuned_sockets=%u qos_flows=%u remote_soldier_interps=%llu soldier_wraps=%llu remote_turret_interps=%llu turret_extraps=%llu turret_wraps=%llu",
          g_setConnCalls.load(std::memory_order_relaxed),
          g_lastAppliedType.load(std::memory_order_relaxed),
          g_lastAppliedInterp.load(std::memory_order_relaxed),
          g_lastAppliedExtrap.load(std::memory_order_relaxed),
          g_tunedSockets.load(std::memory_order_relaxed),
          g_qosFlows.load(std::memory_order_relaxed),
          static_cast<unsigned long long>(g_remoteSoldierInterps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierSeamWraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteTurretInterps),
          static_cast<unsigned long long>(g_remoteTurretExtraps),
          static_cast<unsigned long long>(g_remoteTurretSeamWraps));
}

} // namespace prqol
