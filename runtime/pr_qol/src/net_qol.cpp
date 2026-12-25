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
std::atomic<uint64_t> g_remoteTurretInterps{0};
std::atomic<uint64_t> g_remoteTurretExtraps{0};
std::atomic<uint64_t> g_remoteTurretSeamWraps{0};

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
            if (curInterp >= 50 && curInterp <= 200) {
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

        // Both visual interpolation and server-reported m_playerInterpolationTime read
        // NetworkManager::m_interpolationTime (+0x50), keeping client & server strictly matched.
        if (g_cfg.interpMs > 0) {
            appliedInterp = static_cast<uint32_t>(std::clamp(g_cfg.interpMs, 50, 200));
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

// RotationalBundleNetworkable::predict (0x00631C80, thisPtr = INetworkableObject* subobject at +0x3C):
// Fixes TWO verified retail PRBF2.exe bugs:
//   1. Off-by-one ring index at 0x00631D5B & 0x00631DEC: `(m_tail + m_count - 1) & 3` ALWAYS
//      equals `m_head` (`m_next`), making `lastUpdateSpan == 0` and `rec - prev == 0` so remote
//      turret extrapolation is completely broken during jitter/packet loss. Fix uses `(m_head + 3) & 3`.
//   2. Interpolation wrongly applied ±360-deg angle wrap to angular velocity `speed`, while
//      extrapolation lacked ±360-deg shortest-arc wrap on `rotation`.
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
    if (count == 0) return;
    const uint32_t tail = *reinterpret_cast<const uint32_t*>(esi - 0x10) & 3u;
    const float interpMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_InterpTimeOff));
    const float extrapMs = static_cast<float>(*reinterpret_cast<const uint32_t*>(
        netMgr + proffsets::exe::kNetMgr_ExtrapTimeOff));

    const float predictTime = now - interpMs;
    const float newestTime = recTime(head);
    if (!std::isfinite(predictTime) || !std::isfinite(newestTime)) {
        return;
    }

    if (predictTime <= newestTime) {
        if (count > 1 && count <= 4) {
            const float oldestTime = recTime(tail);
            if (!std::isfinite(oldestTime)) return;
            if (predictTime < oldestTime) {
                // Clamp to oldest sample instead of snapping forward to head
                const float* rTail = recRot(tail);
                const float* sTail = recSpd(tail);
                if (isFiniteVec3(rTail) && isFiniteVec3(sTail)) {
                    for (int a = 0; a < 3; ++a) {
                        spdDst[a] = sTail[a];
                        rotDst[a] = rTail[a];
                    }
                    g_fnRotBundleSetState(bundle);
                    return;
                }
            } else {
                uint32_t lo = tail;
                uint32_t hi = tail;
                bool found = false;
                for (uint32_t i = 1; i < count; ++i) {
                    uint32_t idx = (tail + i) & 3u;
                    hi = idx;
                    const float ti = recTime(idx);
                    if (!std::isfinite(ti)) break;
                    if (ti >= predictTime) {
                        found = true;
                        break;
                    }
                    lo = idx;
                }
                if (found) {
                    const float t0 = recTime(lo);
                    const float t1 = recTime(hi);
                    const float span = t1 - t0;
                    const float* s0 = recSpd(lo);
                    const float* s1 = recSpd(hi);
                    const float* r0 = recRot(lo);
                    const float* r1 = recRot(hi);
                    if (std::isfinite(span) && span > 0.0f && span < 500.0f &&
                        isFiniteVec3(s0) && isFiniteVec3(s1) &&
                        isFiniteVec3(r0) && isFiniteVec3(r1)) {
                        const float frac = (span <= 1.0f) ? 1.0f : std::clamp((predictTime - t0) / span, 0.0f, 1.0f);
                        bool wrapped = false;
                        for (int a = 0; a < 3; ++a) {
                            spdDst[a] = s0[a] + (s1[a] - s0[a]) * frac;
                            const float diff = wrapAngleDiff180(r1[a] - r0[a], wrapped);
                            rotDst[a] = wrapAngle180(r0[a] + diff * frac);
                        }
                        g_fnRotBundleSetState(bundle);
                        g_remoteTurretInterps.fetch_add(1, std::memory_order_relaxed);
                        if (wrapped) g_remoteTurretSeamWraps.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                }
            }
        }
    } else {
        // Extrapolate smoothly within extrapMs using actual previous record (head + 3) & 3
        const float over = predictTime - newestTime;
        if (std::isfinite(over) && over <= extrapMs) {
            const float* rCur = recRot(head);
            const float* sCur = recSpd(head);
            if (!isFiniteVec3(rCur) || !isFiniteVec3(sCur)) return;
            if (count > 1 && count <= 4) {
                const uint32_t prevIdx = (head + 3u) & 3u;
                const float prevTime = recTime(prevIdx);
                const float span = newestTime - prevTime;
                const float* rPrev = recRot(prevIdx);
                const float* sPrev = recSpd(prevIdx);
                if (std::isfinite(prevTime) && std::isfinite(span) && span > 1.0f && span < 500.0f &&
                    isFiniteVec3(rPrev) && isFiniteVec3(sPrev)) {
                    const float rawFrac = over / span;
                    // Smoothly damp extrapolation beyond 1 update interval so turrets never overspin
                    const float frac = (rawFrac <= 1.0f)
                        ? rawFrac
                        : std::min(1.0f + (rawFrac - 1.0f) * 0.5f, 1.75f);
                    bool wrapped = false;
                    for (int a = 0; a < 3; ++a) {
                        // Avoid extrapolating through direction reversals
                        if (sCur[a] * sPrev[a] < 0.0f) {
                            spdDst[a] = sCur[a];
                        } else {
                            spdDst[a] = sCur[a] + (sCur[a] - sPrev[a]) * std::min(frac, 0.5f);
                        }
                        const float diff = wrapAngleDiff180(rCur[a] - rPrev[a], wrapped);
                        rotDst[a] = wrapAngle180(rCur[a] + diff * frac);
                    }
                    g_fnRotBundleSetState(bundle);
                    g_remoteTurretExtraps.fetch_add(1, std::memory_order_relaxed);
                    if (wrapped) g_remoteTurretSeamWraps.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
            } else if (count == 1) {
                const float dtSec = std::min(over, 100.0f) * 0.001f;
                for (int a = 0; a < 3; ++a) {
                    spdDst[a] = sCur[a];
                    rotDst[a] = wrapAngle180(rCur[a] + sCur[a] * dtSec);
                }
                g_fnRotBundleSetState(bundle);
                g_remoteTurretExtraps.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
    }

    // Fallback snap to latest record (identical to retail snap tail)
    const float* rSnap = recRot(head);
    const float* sSnap = recSpd(head);
    if (!isFiniteVec3(rSnap) || !isFiniteVec3(sSnap)) return;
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
        return; // Unchanged pose; retail already applied exact angles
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
            if (logFn) logFn("fix_remote_soldier_interp: installed at %p", target);
        } else {
            if (logFn) logFn("fix_remote_soldier_interp: prologue mismatch at %p", target);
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
            if (logFn) logFn("fix_remote_turret_interp: installed at %p", target);
        } else {
            if (logFn) logFn("fix_remote_turret_interp: prologue mismatch at %p", target);
        }
    }
}

void shutdownNetQol(bool underLoaderLock) {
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
    logFn("net_stats: setConnectionType_calls=%u last_type=%d interp=%ums extrap=%ums tuned_sockets=%u qos_flows=%u qos_failures=%u tos_tagged=%u remote_soldier_interps=%llu soldier_wraps=%llu remote_turret_interps=%llu turret_extraps=%llu turret_wraps=%llu",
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
          static_cast<unsigned long long>(g_remoteTurretInterps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteTurretExtraps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteTurretSeamWraps.load(std::memory_order_relaxed)));
}

} // namespace prqol
