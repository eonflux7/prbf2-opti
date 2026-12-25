#include "bugfixes_qol.h"

#include <windows.h>

#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "pr_offsets.h"

namespace prqol {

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
uintptr_t g_rendBase = 0;
LogFn g_logFn = nullptr;

using FnParseUrl = bool(__thiscall*)(void* thisPtr, const Vc71String* url);
using FnHudSetDone = void(__thiscall*)(void* thisPtr, uint8_t done);

FnParseUrl g_origParseUrl = nullptr;
FnHudSetDone g_origHudSetDone = nullptr;

std::atomic<uint32_t> g_logoBlocked{0};
std::atomic<uint32_t> g_firstSpawnKitFixed{0};
std::atomic<uint32_t> g_audioRamCalls{0};
std::atomic<uint32_t> g_globalTimeResets{0};

bool   g_globalTimeHooked = false;
bool   g_globalTimePrevInGame = false;
double g_globalTimeTotalD = 0.0;
double g_globalTimeShaderD = 0.0;

// ---------------------------------------------------------------------------
// 1. Minimap LAA (>2GB) Icon Fix: PRBF2.exe 0x007CF032 (0f 8e -> 0f 84)
// ---------------------------------------------------------------------------
bool applyMinimapLaaFix(uintptr_t exeBase, LogFn logFn) {
    static const uint8_t kExpected[6] = {0x0F, 0x8E, 0x75, 0x01, 0x00, 0x00};
    static const uint8_t kPatched[6]  = {0x0F, 0x84, 0x75, 0x01, 0x00, 0x00};
    void* site = reinterpret_cast<void*>(exeBase + proffsets::exe::kPatch_MiniMenuMap_LaaJle);
    if (!verifyBytes(site, kExpected, sizeof(kExpected))) {
        if (logFn) logFn("fix_minimap_laa: byte mismatch at %p (already patched?)", site);
        return false;
    }
    if (!writeBytes(site, kPatched, sizeof(kPatched))) return false;
    if (logFn) logFn("fix_minimap_laa: patched jle->je at %p", site);
    return true;
}

// ---------------------------------------------------------------------------
// 2. 4GB+ RAM Audio Wrap Fix: PRBF2.exe 0x004B0B80
// ---------------------------------------------------------------------------
uint32_t __cdecl hookGetSystemMemoryMB() {
    g_audioRamCalls.fetch_add(1, std::memory_order_relaxed);
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) {
        return 256u; // matches retail SEH fallback (0x100)
    }
    uint64_t mb = (ms.ullTotalPhys + 0x7FFFFULL) >> 20;
    if (mb > 4096ULL) mb = 4096ULL; // safe cap for 32-bit audio heuristics
    uint32_t rem = static_cast<uint32_t>(mb & 3ULL);
    if (rem != 0) mb += (4ULL - rem);
    return static_cast<uint32_t>(mb);
}

bool applyAudioRamFix(uintptr_t exeBase, LogFn logFn) {
    static const uint8_t kExpected[5] = {0x55, 0x8B, 0xEC, 0x6A, 0xFF};
    void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_GetSystemMemoryMB);
    if (!verifyBytes(target, kExpected, sizeof(kExpected))) {
        if (logFn) logFn("fix_audio_ram: prologue mismatch at %p", target);
        return false;
    }
    if (!patchJump(target, reinterpret_cast<const void*>(&hookGetSystemMemoryMB), 5)) return false;
    if (logFn) logFn("fix_audio_ram: installed GlobalMemoryStatusEx hook at %p", target);
    return true;
}

// ---------------------------------------------------------------------------
// 2b. Long-Session GlobalTime Precision & Per-Map Reset: RendDX9.dll 0x10039120
// ---------------------------------------------------------------------------
void __fastcall hookRaConstAddGlobalTime(void* raConst, void* /*edx*/, float dt) {
    if (!raConst) return;
    const double d = std::isfinite(dt) ? static_cast<double>(dt) : 0.0;
    g_globalTimeTotalD += d;

    // Reset shader-visible float32 GlobalTime cleanly on level entry so multi-hour
    // sessions keep sub-millisecond UV/wind/cloud/flag shader animation precision
    // with zero mid-round phase discontinuity.
    if (g_exeBase) {
        void* gameClient = *reinterpret_cast<void* volatile*>(g_exeBase + proffsets::exe::kGlobal_GameClient);
        const bool inGameNow = (gameClient != nullptr);
        if (inGameNow && !g_globalTimePrevInGame) {
            g_globalTimeShaderD = 0.0;
            g_globalTimeResets.fetch_add(1, std::memory_order_relaxed);
        }
        g_globalTimePrevInGame = inGameNow;
    }

    g_globalTimeShaderD += d;
    *reinterpret_cast<float*>(static_cast<uint8_t*>(raConst) + 0x94) =
        static_cast<float>(g_globalTimeShaderD);
}

bool applyGlobalTimePrecisionFix(uintptr_t rendBase, LogFn logFn) {
    // 10039120: 55 8b ec d9 45 08 d8 81 94 00 00 00
    static const uint8_t kExpected[12] = {
        0x55, 0x8B, 0xEC, 0xD9, 0x45, 0x08, 0xD8, 0x81, 0x94, 0x00, 0x00, 0x00
    };
    void* target = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_RaConst_AddGlobalTime);
    if (!verifyBytes(target, kExpected, sizeof(kExpected))) {
        if (logFn) logFn("fix_global_time_precision: prologue mismatch at %p", target);
        return false;
    }
    // Seed double accumulators from current float32 GlobalTime if already non-zero
    uint8_t* raConst = *reinterpret_cast<uint8_t**>(rendBase + proffsets::renddx9::kGlobal_RaShaderConstants);
    if (raConst) {
        const float cur = *reinterpret_cast<float*>(raConst + 0x94);
        if (std::isfinite(cur) && cur >= 0.0f) {
            g_globalTimeTotalD = static_cast<double>(cur);
            g_globalTimeShaderD = static_cast<double>(cur);
        }
    }
    if (!patchJump(target, reinterpret_cast<const void*>(&hookRaConstAddGlobalTime), 6)) return false;
    g_globalTimeHooked = true;
    if (logFn) logFn("fix_global_time_precision: installed double GlobalTime hook at %p", target);
    return true;
}

// ---------------------------------------------------------------------------
// 3. 3D Water 25-30s Animation Snap Fix: RendDX9.dll 0x100DC1AC..0x100DC1F9
// ---------------------------------------------------------------------------
void __fastcall updateWaterCycleHelper(void* terrainPtr) {
    if (!g_rendBase || !terrainPtr) return;
    uint8_t* raConst = *reinterpret_cast<uint8_t**>(g_rendBase + proffsets::renddx9::kGlobal_RaShaderConstants);
    if (!raConst) return;
    const double globalTime = g_globalTimeHooked
                                  ? g_globalTimeTotalD
                                  : static_cast<double>(*reinterpret_cast<float*>(raConst + 0x94));
    auto** vt = *reinterpret_cast<void***>(terrainPtr);
    using FnGetWaterAnimSpeed = float(__thiscall*)(void*);
    float animSpeed = reinterpret_cast<FnGetWaterAnimSpeed>(vt[0x90 / 4])(terrainPtr);
    double cycle = 0.0;
    if (animSpeed > 1e-6f || animSpeed < -1e-6f) {
        cycle = std::fmod(globalTime / static_cast<double>(animSpeed), 1000.0);
        if (cycle < 0.0) cycle += 1000.0;
    }
    *reinterpret_cast<float*>(raConst + 0x19C) = static_cast<float>(cycle);
}

bool applyWaterSnapFix(uintptr_t rendBase, LogFn logFn) {
    // 100dc1ac: 8b 0d <relocated rendBase+0x23DDBC> ... +0x4D: e9 a0 00 00 00
    uint32_t expectedWaterGlobal = static_cast<uint32_t>(rendBase + proffsets::renddx9::kGlobal_RaShaderConstants);
    uint8_t kExpectedHead[6] = {0x8B, 0x0D, 0, 0, 0, 0};
    std::memcpy(kExpectedHead + 2, &expectedWaterGlobal, 4);
    static const uint8_t kExpectedJump[5] = {0xE9, 0xA0, 0x00, 0x00, 0x00};
    uint8_t* site = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kFn_Terrain_UpdateWaterConst);
    if (!verifyBytes(site, kExpectedHead, sizeof(kExpectedHead)) ||
        !verifyBytes(site + 0x4D, kExpectedJump, sizeof(kExpectedJump))) {
        if (logFn) logFn("fix_water_snap: byte mismatch at %p", site);
        return false;
    }

    // Emit:
    //   89 F1             mov ecx, esi
    //   E8 rel32          call updateWaterCycleHelper
    //   E9 rel32          jmp  site + 0x4D (which jumps to 0x100dc29e)
    uint8_t patch[12];
    patch[0] = 0x89;
    patch[1] = 0xF1;
    uintptr_t callSrc = reinterpret_cast<uintptr_t>(site + 2);
    uintptr_t callDst = reinterpret_cast<uintptr_t>(&updateWaterCycleHelper);
    int32_t callRel = static_cast<int32_t>(callDst - (callSrc + 5));
    patch[2] = 0xE8;
    std::memcpy(patch + 3, &callRel, 4);

    uintptr_t jmpSrc = reinterpret_cast<uintptr_t>(site + 7);
    uintptr_t jmpDst = reinterpret_cast<uintptr_t>(site + 0x4D);
    int32_t jmpRel = static_cast<int32_t>(jmpDst - (jmpSrc + 5));
    patch[7] = 0xE9;
    std::memcpy(patch + 8, &jmpRel, 4);

    if (!writeBytes(site, patch, sizeof(patch))) return false;
    if (logFn) logFn("fix_water_snap: installed continuous water cycle at %p", site);
    return true;
}

// ---------------------------------------------------------------------------
// 4. 256-Cell Water Ring Buffer Guard: RendDX9.dll 0x100DCCC8
// ---------------------------------------------------------------------------
bool applyWaterRingGuardFix(uintptr_t rendBase, LogFn logFn) {
    // 100dccc8: 8b 86 30 07 00 00 (mov eax, [esi+0x730])
    static const uint8_t kExpected[6] = {0x8B, 0x86, 0x30, 0x07, 0x00, 0x00};
    uint8_t* site = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kPatch_Terrain_DrawWaterCell);
    if (!verifyBytes(site, kExpected, sizeof(kExpected))) {
        if (logFn) logFn("fix_water_ring_guard: byte mismatch at %p", site);
        return false;
    }

    uint8_t* stub = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!stub) return false;

    // Stub:
    //   8B 86 30 07 00 00   mov eax, [esi+0x730]
    //   25 FF 00 00 00      and eax, 0xFF
    //   E9 rel32            jmp site + 6
    uint8_t code[16];
    std::memcpy(code, kExpected, 6);
    code[6] = 0x25;
    code[7] = 0xFF;
    code[8] = 0x00;
    code[9] = 0x00;
    code[10] = 0x00;
    uintptr_t retDst = reinterpret_cast<uintptr_t>(site + 6);
    int32_t retRel = static_cast<int32_t>(retDst - (reinterpret_cast<uintptr_t>(stub + 11) + 5));
    code[11] = 0xE9;
    std::memcpy(code + 12, &retRel, 4);
    std::memcpy(stub, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof(code));

    if (!patchJump(site, stub, 6)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }
    if (logFn) logFn("fix_water_ring_guard: installed 256-cell mask at %p", site);
    return true;
}

// ---------------------------------------------------------------------------
// 5. GroundEffectBundle Hit-Material Fix: PRBF2.exe 0x00646D18
// ---------------------------------------------------------------------------
bool applyGroundFxMatFix(uintptr_t exeBase, LogFn logFn) {
    // 00646d18: 6a 00 6a 00 50 (push 0; push 0; push eax)
    static const uint8_t kExpected[5] = {0x6A, 0x00, 0x6A, 0x00, 0x50};
    uint8_t* site = reinterpret_cast<uint8_t*>(exeBase + proffsets::exe::kPatch_GroundEffect_HitMat);
    if (!verifyBytes(site, kExpected, sizeof(kExpected))) {
        if (logFn) logFn("fix_ground_fx_mat: byte mismatch at %p", site);
        return false;
    }

    uint8_t* stub = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!stub) return false;

    // Stub:
    //   6A 00         push 0
    //   FF 75 EC      push dword ptr [ebp-0x14]   ; actual raycast hitMat
    //   50            push eax                    ; ownMat
    //   E9 rel32      jmp site + 5
    uint8_t code[11];
    code[0] = 0x6A;
    code[1] = 0x00;
    code[2] = 0xFF;
    code[3] = 0x75;
    code[4] = 0xEC;
    code[5] = 0x50;
    uintptr_t retDst = reinterpret_cast<uintptr_t>(site + 5);
    int32_t retRel = static_cast<int32_t>(retDst - (reinterpret_cast<uintptr_t>(stub + 6) + 5));
    code[6] = 0xE9;
    std::memcpy(code + 7, &retRel, 4);
    std::memcpy(stub, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), stub, sizeof(code));

    if (!patchJump(site, stub, 5)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }
    if (logFn) logFn("fix_ground_fx_mat: installed hit-material stub at %p", site);
    return true;
}

// ---------------------------------------------------------------------------
// 6. ServerLogoManager::parseUrl Path-Traversal Hardening: PRBF2.exe 0x004C3550
// ---------------------------------------------------------------------------
bool isSafeLogoUrl(const Vc71String* s) {
    if (!s || s->size == 0 || s->size > 2048) return false;
    const char* p = s->c_str();
    if (!p || !isReadable(p, s->size)) return false;

    // Require http:// or https:// prefix (case-insensitive)
    auto startsWithCI = [&](const char* prefix) -> bool {
        size_t len = std::strlen(prefix);
        if (s->size < len) return false;
        for (size_t i = 0; i < len; ++i) {
            if (std::tolower(static_cast<unsigned char>(p[i])) != prefix[i]) return false;
        }
        return true;
    };
    if (!startsWithCI("http://") && !startsWithCI("https://")) return false;

    for (uint32_t i = 0; i < s->size; ++i) {
        unsigned char c = static_cast<unsigned char>(p[i]);
        if (c < 0x20 || c == 0x7F || c == '\\') return false;
        if (c == '.' && (i + 1) < s->size && p[i + 1] == '.') return false;
        if (c == '%') {
            if ((i + 3) <= s->size &&
                p[i + 1] == '5' && std::tolower(static_cast<unsigned char>(p[i + 2])) == 'c') {
                return false;
            }
            if ((i + 6) <= s->size &&
                p[i + 1] == '2' && std::tolower(static_cast<unsigned char>(p[i + 2])) == 'e' &&
                p[i + 3] == '%' &&
                p[i + 4] == '2' && std::tolower(static_cast<unsigned char>(p[i + 5])) == 'e') {
                return false;
            }
        }
    }
    return true;
}

bool __fastcall hookParseLogoUrl(void* thisPtr, void* /*edx*/, const Vc71String* url) {
    if (!isSafeLogoUrl(url)) {
        g_logoBlocked.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return g_origParseUrl(thisPtr, url);
}

bool applyLogoUrlFix(uintptr_t exeBase, LogFn logFn) {
    // 004c3550: 55 8b ec 81 ec cc 00 00 00
    static const uint8_t kExpected[9] = {0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xCC, 0x00, 0x00, 0x00};
    void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_ServerLogo_ParseUrl);
    void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookParseLogoUrl),
                                kExpected, sizeof(kExpected),
                                reinterpret_cast<void**>(&g_origParseUrl));
    if (!tramp) {
        if (logFn) logFn("fix_logo_url: prologue mismatch at %p", target);
        return false;
    }
    if (logFn) logFn("fix_logo_url: installed URL sanitizer at %p", target);
    return true;
}

// ---------------------------------------------------------------------------
// 7. First-Spawn Kit Desync Fix: PRBF2.exe 0x0074F180 (BF2HudManager::setDone)
// ---------------------------------------------------------------------------
void __fastcall hookHudSetDone(void* thisPtr, void* /*edx*/, uint8_t done) {
    if (done == 1 && thisPtr) {
        auto* self = static_cast<uint8_t*>(thisPtr);
        if (self[0x228] == 0) {
            uint8_t* kitList = *reinterpret_cast<uint8_t**>(self + 0x11C);
            if (kitList && isReadable(kitList, 0x60)) {
                int32_t idx = *reinterpret_cast<int32_t*>(kitList + 0x08);
                if (idx >= 0 && idx < 16) {
                    uint32_t kitId = *reinterpret_cast<uint32_t*>(kitList + 0x18 + idx * 4);
                    if (kitId != 0) {
                        self[0x228] = 1;
                        g_firstSpawnKitFixed.fetch_add(1, std::memory_order_relaxed);
                    }
                }
            }
        }
    }
    g_origHudSetDone(thisPtr, done);
}

bool applyFirstSpawnKitFix(uintptr_t exeBase, LogFn logFn) {
    // 0074f180: 55 8b ec 8a 45 08
    static const uint8_t kExpected[6] = {0x55, 0x8B, 0xEC, 0x8A, 0x45, 0x08};
    void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_HudMgr_SetDone);
    void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookHudSetDone),
                                kExpected, sizeof(kExpected),
                                reinterpret_cast<void**>(&g_origHudSetDone));
    if (!tramp) {
        if (logFn) logFn("fix_first_spawn_kit: prologue mismatch at %p", target);
        return false;
    }
    if (logFn) logFn("fix_first_spawn_kit: installed at %p", target);
    return true;
}

} // namespace

void installBugfixQol(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    g_exeBase = exeBase;
    g_rendBase = rendBase;
    g_logFn = logFn;

    if (exeBase) {
        if (cfg.fixMinimapLaa) applyMinimapLaaFix(exeBase, logFn);
        if (cfg.fixAudioRam) applyAudioRamFix(exeBase, logFn);
        if (cfg.fixGroundFxMat) applyGroundFxMatFix(exeBase, logFn);
        if (cfg.fixLogoUrl) applyLogoUrlFix(exeBase, logFn);
        if (cfg.fixFirstSpawnKit) applyFirstSpawnKitFix(exeBase, logFn);
    }
    if (rendBase) {
        // Note: VideoOptions::setDynamicOption (0x1000FAA0) is already patched in retail PRBF2
        // (xor edi,edi; jmp 0x1000FB09), so fix_video_fallback is verified-already-fixed.
        if (cfg.fixVideoFallback && logFn) {
            static const uint8_t kPrAlreadyPatched[4] = {0x31, 0xFF, 0xEB, 0x65};
            void* site = reinterpret_cast<void*>(rendBase + 0x00FAA0);
            if (verifyBytes(site, kPrAlreadyPatched, sizeof(kPrAlreadyPatched))) {
                logFn("fix_video_fallback: already patched in retail PR RendDX9.dll; skipping");
            }
        }
        if (cfg.fixGlobalTimePrecision) {
            applyGlobalTimePrecisionFix(rendBase, logFn);
        }
        if (cfg.fixWaterSnap) applyWaterSnapFix(rendBase, logFn);
        // Always enable water ring guard if either fix_water_ring_guard or ultrawide_fov is active
        if (cfg.fixWaterRingGuard || cfg.ultrawideFov) {
            applyWaterRingGuardFix(rendBase, logFn);
        }
    }
}

void logBugfixQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("bugfix_stats: audio_ram_calls=%u global_time_resets=%u logo_urls_blocked=%u first_spawn_kit_fixes=%u",
          g_audioRamCalls.load(std::memory_order_relaxed),
          g_globalTimeResets.load(std::memory_order_relaxed),
          g_logoBlocked.load(std::memory_order_relaxed),
          g_firstSpawnKitFixed.load(std::memory_order_relaxed));
}

} // namespace prqol
