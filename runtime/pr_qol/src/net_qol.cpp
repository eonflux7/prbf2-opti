#include "net_qol.h"

#include <algorithm>
#include <atomic>
#include <cstdint>

#include "pr_offsets.h"

namespace prqol {

namespace {

uintptr_t g_exeBase = 0;
QolConfig g_cfg{};
LogFn g_logFn = nullptr;

using FnSetConnectionType = void(__thiscall*)(void* thisPtr, int connType);
FnSetConnectionType g_origSetConnType = nullptr;

std::atomic<uint32_t> g_setConnCalls{0};
std::atomic<int> g_lastAppliedType{-1};
std::atomic<uint32_t> g_lastAppliedInterp{0};
std::atomic<uint32_t> g_lastAppliedExtrap{0};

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

} // namespace

void installNetQol(uintptr_t exeBase, const QolConfig& cfg, LogFn logFn) {
    g_exeBase = exeBase;
    g_cfg = cfg;
    g_logFn = logFn;

    if (!cfg.netInterpFix) return;

    // 0x004D3F00: 55 8B EC 51 53 8B 5D 08
    static const uint8_t kExpected[8] = {0x55, 0x8B, 0xEC, 0x51, 0x53, 0x8B, 0x5D, 0x08};
    void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_GameClient_SetConnType);
    void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookSetConnectionType),
                                kExpected, sizeof(kExpected));
    if (!tramp) {
        if (logFn) logFn("net_interp: prologue mismatch at %p", target);
        return;
    }
    g_origSetConnType = reinterpret_cast<FnSetConnectionType>(tramp);
    if (logFn) {
        logFn("net_interp: installed at %p (force_lan=%d interp_ms=%d extrap_ms=%d)",
              target, cfg.forceLanRate ? 1 : 0, cfg.interpMs, cfg.extrapMs);
    }
}

void logNetQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("net_stats: setConnectionType_calls=%u last_type=%d interp=%ums extrap=%ums",
          g_setConnCalls.load(std::memory_order_relaxed),
          g_lastAppliedType.load(std::memory_order_relaxed),
          g_lastAppliedInterp.load(std::memory_order_relaxed),
          g_lastAppliedExtrap.load(std::memory_order_relaxed));
}

} // namespace prqol
