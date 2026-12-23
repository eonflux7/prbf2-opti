#include "net_qol.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

#include "pr_offsets.h"

namespace prqol {

namespace {

// Minimal Winsock constants/types so pr_qol.dll stays free of extra static ws2_32 imports
constexpr int kSolSocket = 0xFFFF;
constexpr int kSoSndBuf = 0x1001;
constexpr int kSoRcvBuf = 0x1002;
constexpr DWORD kSioUdpConnReset = 0x9800000Cu; // _WSAIOW(IOC_VENDOR, 12)
constexpr uintptr_t kInvalidSocket = ~uintptr_t(0);

using FnSetSockOpt = int(WINAPI*)(uintptr_t s, int level, int optname, const char* optval, int optlen);
using FnWsaIoctl = int(WINAPI*)(uintptr_t s, DWORD code, void* inBuf, DWORD inLen,
                                void* outBuf, DWORD outLen, DWORD* bytesRet,
                                void* overlapped, void* completion);

uintptr_t g_exeBase = 0;
QolConfig g_cfg{};
LogFn g_logFn = nullptr;

using FnSetConnectionType = void(__thiscall*)(void* thisPtr, int connType);
using FnUdpSocketCreate = bool(__thiscall*)(void* thisPtr, bool blocking);
using FnSoldierSetPredState = void(__thiscall*)(void* thisPtr, void* soldier,
                                                const void* update1, const void* update2, float fraction);
using FnSoldierVoid = void(__thiscall*)(void* soldier);

FnSetConnectionType g_origSetConnType = nullptr;
FnUdpSocketCreate g_origUdpCreate = nullptr;
FnSoldierSetPredState g_origSoldierSetPred = nullptr;
FnSoldierVoid g_fnSoldierUpdateTrans = nullptr;
FnSoldierVoid g_fnSoldierUpdateCam = nullptr;

FnSetSockOpt g_fnSetSockOpt = nullptr;
FnWsaIoctl g_fnWsaIoctl = nullptr;

std::atomic<uint32_t> g_setConnCalls{0};
std::atomic<int> g_lastAppliedType{-1};
std::atomic<uint32_t> g_lastAppliedInterp{0};
std::atomic<uint32_t> g_lastAppliedExtrap{0};
std::atomic<uint32_t> g_tunedSockets{0};
std::atomic<uint64_t> g_remoteSoldierInterps{0};
std::atomic<uint64_t> g_remoteSoldierSeamWraps{0};

void resolveWinsockFns() {
    if (g_fnSetSockOpt) return;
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
}

void logNetQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("net_stats: setConnectionType_calls=%u last_type=%d interp=%ums extrap=%ums tuned_sockets=%u remote_soldier_interps=%llu seam_wraps=%llu",
          g_setConnCalls.load(std::memory_order_relaxed),
          g_lastAppliedType.load(std::memory_order_relaxed),
          g_lastAppliedInterp.load(std::memory_order_relaxed),
          g_lastAppliedExtrap.load(std::memory_order_relaxed),
          g_tunedSockets.load(std::memory_order_relaxed),
          static_cast<unsigned long long>(g_remoteSoldierInterps.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_remoteSoldierSeamWraps.load(std::memory_order_relaxed)));
}

} // namespace prqol
