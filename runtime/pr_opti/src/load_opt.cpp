#include "load_opt.h"

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>

#include "pr_offsets.h"

namespace propti {

namespace {

struct Vc71String {
    uint32_t allocPad;
    union {
        char buf[16];
        const char* ptr;
    } bx;
    uint32_t size;
    uint32_t capacity;

    const char* c_str() const {
        return (capacity >= 16u) ? bx.ptr : bx.buf;
    }
};

uintptr_t g_exeBase = 0;
bool g_gsiPatched = false;
bool g_l2aApplied = false;
bool g_l2bApplied = false;
bool g_l2cApplied = false;
std::atomic<uint32_t> g_gsiFastCalls{0};
std::atomic<uint32_t> g_cfxDoubleReadSkips{0};
std::atomic<uint32_t> g_fxRealReads{0};

using FnReadEffectFile = uint32_t(__thiscall*)(void* thisPtr, const Vc71String* path, uint8_t** outBuf);
FnReadEffectFile g_origReadEffectFile = nullptr;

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

// L1: Retail PRBF2.exe 0x005A07C0: GSIStartAvailableCheck(ecx = const char* gamename)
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
    fn[0] = 0xE9;
    std::memcpy(fn + 1, &rel, 4);
    VirtualProtect(fn, 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), fn, 5);
    g_gsiPatched = true;
    if (logFn) logFn("L1 fast_gamespy_check installed at %p -> %p", fn, reinterpret_cast<void*>(dst));
    return true;
}

// L2a: Clear RendDX9.dll first-load shader reload flag byte (ds:0x10238248).
// Custom-shader maps still reload because 0x10043A90 returns true when shader archives change.
bool applySkipFirstShaderReload(uintptr_t rendBase, LoadOptLogFn logFn) {
    uint8_t* flag = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kGlobal_FirstLevelShaderReload);
    if (!isReadable(flag, sizeof(uint32_t))) {
        if (logFn) logFn("L2a skip_first_shader_reload: target %p unreadable", flag);
        return false;
    }
    uint8_t prev = *flag;
    if (prev > 1u) {
        if (logFn) {
            logFn("L2a skip_first_shader_reload: unexpected value %u at %p, skipping",
                  static_cast<unsigned>(prev), flag);
        }
        return false;
    }
    *flag = 0;
    g_l2aApplied = true;
    if (logFn) logFn("L2a skip_first_shader_reload applied at %p (was %u -> 0)", flag, static_cast<unsigned>(prev));
    return true;
}

// L2b: Eliminate shipped .cfx double-read in EffectManager::compileEffect (call at 0x10035FA9).
// When useCache == true, compileEffect calls readEffectFile(cachePath, &source), discards source,
// and immediately opens & reads cachePath a second time into a D3DXCreateBuffer.
bool endsWithCfx(const Vc71String* path) {
    if (!path || !isReadable(path, sizeof(Vc71String)) || path->capacity > 65536u) return false;
    if (path->size < 4 || path->size > 4096) return false;
    const char* p = path->c_str();
    if (!p || !isReadable(p, path->size)) return false;
    size_t n = path->size;
    return p[n - 4] == '.' &&
           std::tolower(static_cast<unsigned char>(p[n - 3])) == 'c' &&
           std::tolower(static_cast<unsigned char>(p[n - 2])) == 'f' &&
           std::tolower(static_cast<unsigned char>(p[n - 1])) == 'x';
}

uint32_t __fastcall hookCompileEffectReadFile(void* thisPtr, void* /*edx*/, const Vc71String* path, uint8_t** outBuf) {
    if (endsWithCfx(path)) {
        if (outBuf) *outBuf = nullptr;
        g_cfxDoubleReadSkips.fetch_add(1, std::memory_order_relaxed);
        return 1u;
    }
    g_fxRealReads.fetch_add(1, std::memory_order_relaxed);
    return g_origReadEffectFile ? g_origReadEffectFile(thisPtr, path, outBuf) : 0u;
}

bool installSingleReadCfx(uintptr_t rendBase, LoadOptLogFn logFn) {
    uint8_t* site = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kCallSite_CompileEffect_Read);
    if (!isReadable(site, 5) || site[0] != 0xE8) {
        if (logFn) logFn("L2b single_read_cfx: unexpected opcode at %p", site);
        return false;
    }
    int32_t origRel = 0;
    std::memcpy(&origRel, site + 1, 4);
    uintptr_t target = reinterpret_cast<uintptr_t>(site) + 5 + static_cast<intptr_t>(origRel);
    uintptr_t expected = rendBase + proffsets::renddx9::kFn_EffectMgr_ReadEffectFile;
    if (target != expected) {
        if (logFn) logFn("L2b single_read_cfx: target mismatch (%p != %p)", reinterpret_cast<void*>(target), reinterpret_cast<void*>(expected));
        return false;
    }
    g_origReadEffectFile = reinterpret_cast<FnReadEffectFile>(target);

    DWORD oldProt = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    int32_t newRel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(&hookCompileEffectReadFile) - (reinterpret_cast<uintptr_t>(site) + 5));
    std::memcpy(site + 1, &newRel, 4);
    VirtualProtect(site, 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    g_l2bApplied = true;
    if (logFn) logFn("L2b single_read_cfx installed at %p", site);
    return true;
}

// L2c: Default GSDeferredShaderPermutation to true in RaShader findOrCreateShader / getShader.
// Shaders build lazily on first RaShader::begin() instead of eagerly building unused permutations at load.
bool applyDeferredShaders(uintptr_t rendBase, LoadOptLogFn logFn) {
    struct PatchSite {
        uintptr_t rva;
        uint8_t expected[4];
    };
    static const PatchSite kSites[2] = {
        {proffsets::renddx9::kPatch_DeferredShaderDef1, {0xC6, 0x45, 0x0F, 0x00}},
        {proffsets::renddx9::kPatch_DeferredShaderDef2, {0xC6, 0x45, 0x0B, 0x00}},
    };

    // Phase 1: validate both sites before modifying either.
    for (const auto& s : kSites) {
        uint8_t* p = reinterpret_cast<uint8_t*>(rendBase + s.rva);
        if (!isReadable(p, 4) || std::memcmp(p, s.expected, 4) != 0) {
            if (logFn) logFn("L2c deferred_shaders: byte mismatch at %p, aborting", p);
            return false;
        }
    }

    // Phase 2: patch both sites.
    int patched = 0;
    for (const auto& s : kSites) {
        uint8_t* p = reinterpret_cast<uint8_t*>(rendBase + s.rva);
        DWORD oldProt = 0;
        if (!VirtualProtect(p + 3, 1, PAGE_EXECUTE_READWRITE, &oldProt)) continue;
        p[3] = 0x01;
        VirtualProtect(p + 3, 1, oldProt, &oldProt);
        FlushInstructionCache(GetCurrentProcess(), p, 4);
        ++patched;
    }
    g_l2cApplied = (patched == 2);
    if (logFn) logFn("L2c deferred_shaders patched %d/2 sites", patched);
    return g_l2cApplied;
}

} // namespace

void installLoadOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LoadOptLogFn logFn) {
    g_exeBase = reinterpret_cast<uintptr_t>(exeMod);
    uintptr_t rendBase = reinterpret_cast<uintptr_t>(rendMod);

    if (cfg.optFastGameSpy && g_exeBase) {
        installFastGameSpyCheck(g_exeBase, logFn);
    }
    if (rendBase) {
        if (cfg.optSkipFirstShaderReload) {
            applySkipFirstShaderReload(rendBase, logFn);
        }
        if (cfg.optSingleReadCfx) {
            installSingleReadCfx(rendBase, logFn);
        }
        if (cfg.optDeferredShaders) {
            applyDeferredShaders(rendBase, logFn);
        }
    }
}

void logLoadOptStats(LoadOptLogFn logFn) {
    if (!logFn) return;
    if (g_gsiPatched) {
        logFn("L1 fast_gamespy_check stats: bypassed_calls=%u",
              static_cast<unsigned>(g_gsiFastCalls.load(std::memory_order_relaxed)));
    }
    if (g_l2bApplied) {
        logFn("L2b single_read_cfx stats: cfx_double_read_skips=%u fx_reads=%u",
              static_cast<unsigned>(g_cfxDoubleReadSkips.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_fxRealReads.load(std::memory_order_relaxed)));
    }
}

} // namespace propti
