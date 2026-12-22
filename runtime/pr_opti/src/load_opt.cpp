#include "load_opt.h"

#include <atomic>
#include <cstdint>
#include <cstring>

#include "pr_offsets.h"

namespace propti {

namespace {

uintptr_t g_exeBase = 0;
bool g_gsiPatched = false;
std::atomic<uint32_t> g_gsiFastCalls{0};

bool isReadable(const void* ptr, size_t len) {
    if (!ptr) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (p + len) <= end;
}

// Retail PRBF2.exe 0x005A07C0: GSIStartAvailableCheck(ecx = const char* gamename)
// Ends with `ret` (0 stack args). Sets global gamename, INVALID_SOCKET, and
// __GSIACResult = GSIACAvailable (1) so GSIAvailableCheckThink() (0x005A0970)
// immediately returns 1 without spinning 2x 2,000ms UDP timeouts on dead
// master.gamespy.com (8x calls during SwiffHost::init = ~32.0s saved).
void __fastcall fastGsiStartAvailableCheck(const char* gamename) {
    if (g_exeBase) {
        char* dst = reinterpret_cast<char*>(g_exeBase + proffsets::exe::kGlobal_GSIAvailGameName);
        if (gamename) {
            size_t i = 0;
            for (; i < 63 && gamename[i] != '\0'; ++i) {
                dst[i] = gamename[i];
            }
            dst[i] = '\0';
        } else {
            dst[0] = '\0';
        }
        *reinterpret_cast<uint32_t*>(g_exeBase + proffsets::exe::kGlobal_GSIAvailSock) = 0xFFFFFFFFu;
        *reinterpret_cast<uint32_t*>(g_exeBase + proffsets::exe::kGlobal_GSIAvailResult) = 1u;
    }
    g_gsiFastCalls.fetch_add(1, std::memory_order_relaxed);
}

bool installFastGameSpyCheck(uintptr_t exeBase, LoadOptLogFn logFn) {
    static const uint8_t kExpectedPrologue[6] = {0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x44};
    uint8_t* fn = reinterpret_cast<uint8_t*>(exeBase + proffsets::exe::kFn_GSIStartAvailableCheck);
    if (!isReadable(fn, sizeof(kExpectedPrologue))) {
        if (logFn) logFn("L1 fast_gamespy_check: target %p unreadable", fn);
        return false;
    }
    if (std::memcmp(fn, kExpectedPrologue, sizeof(kExpectedPrologue)) != 0) {
        if (logFn) {
            logFn("L1 fast_gamespy_check: prologue mismatch at %p (%02X %02X %02X %02X %02X %02X)",
                  fn, fn[0], fn[1], fn[2], fn[3], fn[4], fn[5]);
        }
        return false;
    }

    DWORD oldProt = 0;
    if (!VirtualProtect(fn, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
        if (logFn) logFn("L1 fast_gamespy_check: VirtualProtect failed");
        return false;
    }
    uintptr_t dst = reinterpret_cast<uintptr_t>(&fastGsiStartAvailableCheck);
    int32_t rel = static_cast<int32_t>(dst - (reinterpret_cast<uintptr_t>(fn) + 5));
    fn[0] = 0xE9; // jmp rel32
    std::memcpy(fn + 1, &rel, 4);
    VirtualProtect(fn, 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), fn, 5);
    g_gsiPatched = true;
    if (logFn) logFn("L1 fast_gamespy_check installed at %p -> %p", fn, reinterpret_cast<void*>(dst));
    return true;
}

} // namespace

void installLoadOptHooks(HMODULE exeMod, HMODULE /*rendMod*/, const Config& cfg, LoadOptLogFn logFn) {
    g_exeBase = reinterpret_cast<uintptr_t>(exeMod);
    if (cfg.optFastGameSpy && g_exeBase) {
        installFastGameSpyCheck(g_exeBase, logFn);
    }
}

void logLoadOptStats(LoadOptLogFn logFn) {
    if (!logFn || !g_gsiPatched) return;
    logFn("L1 fast_gamespy_check stats: bypassed_calls=%u",
          static_cast<unsigned>(g_gsiFastCalls.load(std::memory_order_relaxed)));
}

} // namespace propti
