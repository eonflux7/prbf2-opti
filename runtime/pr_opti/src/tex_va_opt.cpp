// 32-bit Virtual Address (VA) Elimination Pass:
//   - VA1b: Guard ResourceManager::preLoadLevel -> ParticleSystemManager::preLoadLevel
//           against overwriting live pools on map change without calling unloadLevel.
//   - VA2:  Selective D3DPOOL_DEFAULT upload for static 2D .dds textures loaded through
//           TextureManager::loadTextureFromFile, keeping global m_managedTextures (TM+0x20)
//           untouched, avoiding retail's double-OOM null deref, and reusing a bounded
//           D3DPOOL_SYSTEMMEM staging surface cache across mip uploads.
//
// Verified retail RendDX9.dll v1.9.0.1 offsets:
//   - ResourceManager::preLoadLevel -> PSM::preLoadLevel call site: 0x00E260 -> 0x0D3E50
//   - ParticleSystemManager::unloadLevel:                            0x0D4FF0
//   - PSM m_levelLoaded flag:                                        +0x8C92
//   - TextureManager::loadTextureFromFile (ret 0x10):                0x018750
//       5 direct call sites: 0x019001, 0x01965B, 0x01999B, 0x0199C8, 0x0199ED
//   - loadTextureFromFile -> create2DOrVolumeTexture (2D only):      0x018A96 -> 0x018230
//   - textureLock -> createStagingSurface (ret 0x10):                0x014E06 -> 0x014BB0
//   - textureUnlock (ret 0x04):                                      0x014F00
//   - textureAttach (ret 0x08):                                      0x014A10
//   - IID_IDirect3DBaseTexture9:                                     0x208590

#include "tex_va_opt.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "loader_status.h"
#include "memory_opt.h"
#include "overlap_opt.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"

namespace propti {
namespace {

// Verified retail RendDX9.dll v1.9.0.1 call sites & data RVAs not yet in pr_offsets.h
constexpr uintptr_t kCallSite_TexMgr_Load1        = 0x019001; // reupload -> loadTextureFromFile
constexpr uintptr_t kCallSite_TexMgr_Load2        = 0x01965B; // getTexture -> loadTextureFromFile
constexpr uintptr_t kCallSite_TexMgr_Load3        = 0x01999B; // refreshFileSuffix #1
constexpr uintptr_t kCallSite_TexMgr_Load4        = 0x0199C8; // refreshFileSuffix #2
constexpr uintptr_t kCallSite_TexMgr_Load5        = 0x0199ED; // refreshFileSuffix #3
constexpr uintptr_t kCallSite_LoadFile_Create2D   = 0x018A96; // resourceType == 3 (2D only)
constexpr uintptr_t kCallSite_TexLock_CreateStage = 0x014E06; // textureLock -> createStagingSurface
constexpr uintptr_t kFn_CreateStagingSurface      = 0x014BB0;
constexpr uintptr_t kFn_TextureUnlock             = 0x014F00; // bool __thiscall(EngineTexture*, TextureLockRecord*), ret 0x04
constexpr uintptr_t kLockRec_StagingOff           = 0x1C;     // IDirect3DSurface9* staging (when tex->pool == 0)
constexpr uintptr_t kGlobal_RendBasePtr           = 0x23B970; // RendererBase*
constexpr uintptr_t kGuid_IDirect3DBaseTexture9   = 0x208590;

// EngineTexture layout offsets
constexpr uintptr_t kTex_D3DTexOff        = 0x08;
constexpr uintptr_t kTex_WidthOff         = 0x28;
constexpr uintptr_t kTex_HeightOff        = 0x2C;
constexpr uintptr_t kTex_DepthOff         = 0x30;
constexpr uintptr_t kTex_MipLevelsOff     = 0x34;
constexpr uintptr_t kTex_FormatOff        = 0x38;
constexpr uintptr_t kTex_MipClassIdxOff   = 0x48;
constexpr uintptr_t kTex_PoolOff          = 0x4C;
constexpr uintptr_t kTex_HasExistingOff   = 0x50;
constexpr uintptr_t kTex_PriorityOff      = 0x54;
constexpr uintptr_t kTex_NameOff          = 0x58;
constexpr uintptr_t kTex_UsedSuffixedOff  = 0x78;

// D3D9 constants (avoid pulling d3d9.h into -fno-exceptions -fno-rtti units)
constexpr uint32_t kD3DPoolDefault    = 0u;
constexpr uint32_t kD3DPoolManaged    = 1u;
constexpr uint32_t kD3DPoolSystemMem  = 2u;
constexpr uint32_t kD3DResourceType2D = 3u;
constexpr int32_t  kS_OK              = 0;

constexpr uint32_t kMaxStagingSlots       = 32u;
constexpr uint32_t kMaxSingleStagingBytes = 4u * 1024u * 1024u;
constexpr uint32_t kMaxStagingCacheBytes  = 12u * 1024u * 1024u;

constexpr uint32_t kFourCC_DXT1 = 0x31545844u;
constexpr uint32_t kFourCC_DXT2 = 0x32545844u;
constexpr uint32_t kFourCC_DXT3 = 0x33545844u;
constexpr uint32_t kFourCC_DXT4 = 0x34545844u;
constexpr uint32_t kFourCC_DXT5 = 0x35545844u;

struct TexDesc {
    uint32_t width;        // +0x00
    uint32_t height;       // +0x04
    uint32_t depth;        // +0x08
    uint32_t mipLevels;    // +0x0C
    uint32_t format;       // +0x10
    uint32_t resourceType; // +0x14
    uint32_t field18;      // +0x18 (0x7FFFFFFF)
};
static_assert(sizeof(TexDesc) == 28u, "TexDesc must be 28 bytes");

struct D3dPresentParamsRaw {
    uint32_t backBufferWidth;
    uint32_t backBufferHeight;
    uint32_t backBufferFormat;
    uint32_t backBufferCount;
    uint32_t multiSampleType;
    uint32_t multiSampleQuality;
    uint32_t swapEffect;
    void*    hDeviceWindow;
    int32_t  windowed;
    int32_t  enableAutoDepthStencil;
    uint32_t autoDepthStencilFormat;
    uint32_t flags;
    uint32_t fullScreenRefreshRate;
    uint32_t presentationInterval;
};
static_assert(sizeof(D3dPresentParamsRaw) == 56u, "D3DPRESENT_PARAMETERS must be 56 bytes on x86");
static_assert(offsetof(D3dPresentParamsRaw, windowed) == 32u, "Windowed offset must be 32 bytes");

struct StagingSlot {
    void* surf = nullptr; // IDirect3DSurface9* (cache owns 1 ref)
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t format = 0u;
    uint32_t bytes = 0u;
    uint64_t lastUse = 0u;
    bool inUse = false;
};

using FnPsmVoid = void (__attribute__((thiscall)) *)(void*);
using FnLoadTexFromFile = void* (__attribute__((thiscall)) *)(void*, const VC71String*, void*, uint8_t, uint8_t);
using FnCreate2DOrVol = void* (__attribute__((thiscall)) *)(void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, void*);
using FnCreateStagingSurf = void* (__attribute__((thiscall)) *)(void*, void*, uint32_t, uint32_t, uint32_t);
using FnTextureUnlock = bool (__attribute__((thiscall)) *)(void*, void*);
using FnTextureAttach = void (__attribute__((thiscall)) *)(void*, void*, const TexDesc*);
using FnVc71StrCtorCStr = VC71String* (__attribute__((thiscall)) *)(VC71String*, const char*);
using FnVc71StrDtor = void (__attribute__((thiscall)) *)(VC71String*);

// Minimal COM vtable helpers matching verified x86-32 D3D9 binary layout.
inline int32_t comQueryInterface(void* obj, const void* iid, void** out) noexcept {
    using Fn = int32_t (__stdcall *)(void*, const void*, void**);
    return reinterpret_cast<Fn>(vtblOf(obj)[0])(obj, iid, out);
}
inline uint32_t comAddRef(void* obj) noexcept {
    using Fn = uint32_t (__stdcall *)(void*);
    return reinterpret_cast<Fn>(vtblOf(obj)[1])(obj);
}
inline uint32_t comRelease(void* obj) noexcept {
    using Fn = uint32_t (__stdcall *)(void*);
    return reinterpret_cast<Fn>(vtblOf(obj)[2])(obj);
}
inline int32_t comDeviceGetSwapChain(void* dev, uint32_t idx, void** outSwapChain) noexcept {
    // IDirect3DDevice9::GetSwapChain at vtable offset +0x38 (slot 14)
    using Fn = int32_t (__stdcall *)(void*, uint32_t, void**);
    return reinterpret_cast<Fn>(vtblOf(dev)[14])(dev, idx, outSwapChain);
}
inline int32_t comSwapChainGetPresentParams(void* sc, D3dPresentParamsRaw* outPP) noexcept {
    // IDirect3DSwapChain9::GetPresentParameters at vtable offset +0x24 (slot 9; slot 8 is GetDevice)
    using Fn = int32_t (__stdcall *)(void*, D3dPresentParamsRaw*);
    return reinterpret_cast<Fn>(vtblOf(sc)[9])(sc, outPP);
}
inline void comSetPriority(void* baseTex, uint32_t priority) noexcept {
    using Fn = uint32_t (__stdcall *)(void*, uint32_t);
    reinterpret_cast<Fn>(vtblOf(baseTex)[7])(baseTex, priority);
}
inline int32_t comTexGetSurfaceLevel(void* tex2d, uint32_t level, void** outSurf) noexcept {
    using Fn = int32_t (__stdcall *)(void*, uint32_t, void**);
    return reinterpret_cast<Fn>(vtblOf(tex2d)[18])(tex2d, level, outSurf);
}
inline int32_t comDeviceCreateTexture(void* dev, uint32_t w, uint32_t h, uint32_t levels,
                                      uint32_t usage, uint32_t fmt, uint32_t pool,
                                      void** outTex) noexcept {
    // IDirect3DDevice9::CreateTexture at vtable offset +0x5C (slot 23)
    using Fn = int32_t (__stdcall *)(void*, uint32_t, uint32_t, uint32_t, uint32_t,
                                     uint32_t, uint32_t, void**, void*);
    return reinterpret_cast<Fn>(vtblOf(dev)[23])(dev, w, h, levels, usage, fmt, pool, outTex, nullptr);
}

// State & originals
uint8_t* g_rendBase = nullptr;
LogFn g_logFn = nullptr;
int g_va2Mode = 0; // 0=off, 1=auto (borderless/windowed), 2=force
bool g_psmHooked = false;
bool g_va2Hooked = false;
bool g_stagingHooked = false;
bool g_unlockHooked = false;
uint8_t* g_texVaStubPage = nullptr;
size_t g_texVaStubUsed = 0u;
void* g_poolSafetyDev = nullptr;
bool g_poolSafetyAllowed = false;
bool g_loggedExclusiveFsPause = false;

FnPsmVoid g_origPsmPreLoadLevel = nullptr;
FnPsmVoid g_fnPsmUnloadLevel = nullptr;
FnLoadTexFromFile g_origLoadTexFromFile = nullptr;
FnCreate2DOrVol g_origCreate2DOrVol = nullptr;
FnCreateStagingSurf g_origCreateStagingSurf = nullptr;
FnTextureUnlock g_origTextureUnlock = nullptr;
FnTextureAttach g_fnTextureAttach = nullptr;
FnVc71StrCtorCStr g_fnStrCtorCStr = nullptr;
FnVc71StrDtor g_fnStrDtor = nullptr;
const void* g_iidBaseTexture9 = nullptr;

// Per-call eligibility marker (strictly thread-scoped without needing a TLS slot)
std::atomic<DWORD> g_eligibleTid{0u};

// Staging cache
SRWLOCK g_stagingLock = SRWLOCK_INIT;
StagingSlot g_stagingSlots[kMaxStagingSlots];
uint32_t g_stagingTotalBytes = 0u;
uint64_t g_stagingClock = 0u;

// Diagnostics counters
std::atomic<uint64_t> g_statPsmLeaksPrevented{0u};
std::atomic<uint64_t> g_statDefaultPoolOk{0u};
std::atomic<uint64_t> g_statDefaultPoolFallback{0u};
std::atomic<uint64_t> g_statDefaultPoolSkipped{0u};
std::atomic<uint64_t> g_statDefaultPoolBytes{0u};
std::atomic<uint64_t> g_statReuploadSuffixFixes{0u};
std::atomic<uint64_t> g_statReuploadMissingFallbacks{0u};
std::atomic<uint64_t> g_statStagingHits{0u};
std::atomic<uint64_t> g_statStagingMisses{0u};
std::atomic<uint64_t> g_statStagingFreed{0u};

bool isDxvkActive() noexcept {
    if (HMODULE loader = GetModuleHandleA("d3d9.dll")) {
        auto fn = reinterpret_cast<prloader::FnGetLoaderStatus>(
            reinterpret_cast<void*>(GetProcAddress(loader, "PrLoader_GetStatus")));
        if (fn) {
            if (const prloader::LoaderStatus* st = fn()) {
                if (st->structSize >= sizeof(prloader::LoaderStatus) &&
                    st->abiVersion == prloader::kLoaderStatusAbiVersion &&
                    st->d3dBackend[0] != '\0') {
                    return std::strncmp(st->d3dBackend, "DXVK", 4) == 0;
                }
            }
        }
    }
    return GetModuleHandleA("d3d9_dxvk.dll") != nullptr ||
           GetModuleHandleA("winevulkan.dll") != nullptr;
}

bool isDeviceSafeForDefaultPool(void* dev) noexcept {
    if (g_va2Mode <= 0 || !dev) return false;
    if (g_va2Mode >= 2) return true;
    if (dev == g_poolSafetyDev) return g_poolSafetyAllowed;

    bool allowed = false;
    void* sc = nullptr;
    if (comDeviceGetSwapChain(dev, 0u, &sc) == kS_OK && sc) {
        D3dPresentParamsRaw pp{};
        if (comSwapChainGetPresentParams(sc, &pp) == kS_OK) {
            allowed = (pp.windowed != 0);
        }
        comRelease(sc);
    }
    g_poolSafetyDev = dev;
    g_poolSafetyAllowed = allowed;
    if (!allowed && !g_loggedExclusiveFsPause) {
        g_loggedExclusiveFsPause = true;
        if (g_logFn) {
            if (isDxvkActive()) {
                g_logFn("tex_va_opt: VA2 auto-paused in exclusive fullscreen (Windowed=0) to preserve fast Alt-Tab; "
                        "enable Borderless mode (borderless=1 in pr_qol.ini) to unlock critical 32-bit VA headroom under DXVK, "
                        "or set default_pool_textures=2 to force");
            } else {
                g_logFn("tex_va_opt: VA2 auto-paused in exclusive fullscreen (Windowed=0) to preserve fast Alt-Tab "
                        "(enable Borderless mode for D3DPOOL_DEFAULT VA savings, or set default_pool_textures=2 to force)");
            }
        }
    }
    return allowed;
}

inline void* getD3DDevice() noexcept {
    if (!g_rendBase) return nullptr;
    auto** pRendBase = reinterpret_cast<void**>(g_rendBase + kGlobal_RendBasePtr);
    if (!isReadable(pRendBase, sizeof(void*)) || !*pRendBase) return nullptr;
    auto** pDev = reinterpret_cast<void**>(static_cast<uint8_t*>(*pRendBase) + 0x0C);
    if (!isReadable(pDev, sizeof(void*))) return nullptr;
    return *pDev;
}

inline uint32_t calcSurfaceBytes(uint32_t w, uint32_t h, uint32_t fmt) noexcept {
    if (w == 0u || h == 0u) return 0u;
    switch (fmt) {
    case kFourCC_DXT1: {
        const uint64_t bx = (static_cast<uint64_t>(w) + 3u) >> 2u;
        const uint64_t by = (static_cast<uint64_t>(h) + 3u) >> 2u;
        const uint64_t bytes = bx * by * 8u;
        return (bytes > 0xFFFFFFFFull) ? 0u : static_cast<uint32_t>(bytes);
    }
    case kFourCC_DXT2:
    case kFourCC_DXT3:
    case kFourCC_DXT4:
    case kFourCC_DXT5: {
        const uint64_t bx = (static_cast<uint64_t>(w) + 3u) >> 2u;
        const uint64_t by = (static_cast<uint64_t>(h) + 3u) >> 2u;
        const uint64_t bytes = bx * by * 16u;
        return (bytes > 0xFFFFFFFFull) ? 0u : static_cast<uint32_t>(bytes);
    }
    case 21u: // D3DFMT_A8R8G8B8
    case 22u: // D3DFMT_X8R8G8B8
    case 32u: // D3DFMT_A8B8G8R8
    case 33u: // D3DFMT_X8B8G8R8
    {
        const uint64_t bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 4u;
        return (bytes > 0xFFFFFFFFull) ? 0u : static_cast<uint32_t>(bytes);
    }
    case 20u: { // D3DFMT_R8G8B8
        const uint64_t bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 3u;
        return (bytes > 0xFFFFFFFFull) ? 0u : static_cast<uint32_t>(bytes);
    }
    case 23u: // D3DFMT_R5G6B5
    case 24u: // D3DFMT_X1R5G5B5
    case 25u: // D3DFMT_A1R5G5B5
    case 26u: // D3DFMT_A4R4G4B4
    case 29u: // D3DFMT_A8R3G3B2
    case 30u: // D3DFMT_X4R4G4B4
    case 51u: // D3DFMT_A8L8
    {
        const uint64_t bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) * 2u;
        return (bytes > 0xFFFFFFFFull) ? 0u : static_cast<uint32_t>(bytes);
    }
    case 28u: // D3DFMT_A8
    case 50u: // D3DFMT_L8
    case 52u: // D3DFMT_A4L4
    {
        const uint64_t bytes = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
        return (bytes > 0xFFFFFFFFull) ? 0u : static_cast<uint32_t>(bytes);
    }
    default:
        return 0u;
    }
}

inline bool isAllowedDefaultPoolFormat(uint32_t fmt) noexcept {
    switch (fmt) {
    case kFourCC_DXT1:
    case kFourCC_DXT2:
    case kFourCC_DXT3:
    case kFourCC_DXT4:
    case kFourCC_DXT5:
    case 21u: // D3DFMT_A8R8G8B8
    case 22u: // D3DFMT_X8R8G8B8
    case 23u: // D3DFMT_R5G6B5
    case 24u: // D3DFMT_X1R5G5B5
    case 25u: // D3DFMT_A1R5G5B5
    case 26u: // D3DFMT_A4R4G4B4
    case 28u: // D3DFMT_A8
    case 50u: // D3DFMT_L8
    case 51u: // D3DFMT_A8L8
        return true;
    default:
        return false;
    }
}

inline bool isDxtFormat(uint32_t fmt) noexcept {
    return fmt == kFourCC_DXT1 || fmt == kFourCC_DXT2 || fmt == kFourCC_DXT3 ||
           fmt == kFourCC_DXT4 || fmt == kFourCC_DXT5;
}

inline bool isDxtDimsValidForDefaultPool(uint32_t w, uint32_t h, uint32_t mips) noexcept {
    if (w < 4u || h < 4u) return false;
    const uint32_t count = (mips == 0u) ? 32u : mips;
    for (uint32_t m = 0u; m < count; ++m) {
        const uint32_t mw = (w >> m) ? (w >> m) : 1u;
        const uint32_t mh = (h >> m) ? (h >> m) : 1u;
        if (mw < 4u || mh < 4u) break;
        if ((mw & 3u) != 0u || (mh & 3u) != 0u) return false;
        if (mw == 4u && mh == 4u) break;
    }
    return true;
}

inline uint64_t calcMipChainBytes(uint32_t w, uint32_t h, uint32_t levels, uint32_t fmt) noexcept {
    uint64_t total = 0u;
    const uint32_t count = (levels == 0u) ? 1u : levels;
    for (uint32_t i = 0u; i < count; ++i) {
        const uint32_t mw = (w >> i) ? (w >> i) : 1u;
        const uint32_t mh = (h >> i) ? (h >> i) : 1u;
        total += calcSurfaceBytes(mw, mh, fmt);
        if (mw == 1u && mh == 1u) break;
    }
    return total;
}

inline bool containsSubstr(const char* haystack, size_t len, std::string_view needle) noexcept {
    const size_t nlen = needle.size();
    if (nlen == 0u || len < nlen) return false;
    for (size_t i = 0u; i + nlen <= len; ++i) {
        if (std::memcmp(haystack + i, needle.data(), nlen) == 0) return true;
    }
    return false;
}

inline bool endsWithSubstr(const char* str, size_t len, std::string_view suffix) noexcept {
    const size_t slen = suffix.size();
    if (slen == 0u || len < slen) return false;
    return std::memcmp(str + (len - slen), suffix.data(), slen) == 0;
}

inline bool readVc71StringViewFast(const VC71String* s, bool headerValidated,
                                   const char*& outPtr, size_t& outLen) noexcept {
    outPtr = nullptr;
    outLen = 0u;
    if (!s) return false;
    if (!headerValidated && !isReadable(s, sizeof(VC71String))) return false;
    const uint32_t sz = s->size;
    const uint32_t cap = s->capacity;
    if (cap > 65536u || sz > cap) return false;
    if (sz == 0u) return true;
    const char* p = s->c_str();
    if (!p) return false;
    // Inline SSO buffer (cap < 16) lives inside the already-validated VC71String header.
    if (cap >= 16u && !isReadable(p, sz)) return false;
    outPtr = p;
    outLen = sz;
    return true;
}

bool isPathEligibleForDefaultPool(const VC71String* pathStr, bool requireNonEmpty,
                                  bool headerValidated = false) noexcept {
    const char* raw = nullptr;
    size_t rawLen = 0u;
    if (!readVc71StringViewFast(pathStr, headerValidated, raw, rawLen)) return false;
    if (rawLen == 0u) return !requireNonEmpty;

    char norm[512];
    size_t len = 0u;
    if (!normalizeSlashLower(raw, rawLen, norm, sizeof(norm), len)) return false;

    // TextureManager::getTexture / reupload usually passes extensionless keys (loadTextureFromFile
    // appends ".dds" internally), so accept extensionless and ".dds" while rejecting raster formats.
    static constexpr std::string_view kBlockedExts[] = {
        ".png", ".jpg", ".jpeg", ".tga", ".bmp", ".gif",
    };
    for (std::string_view ext : kBlockedExts) {
        if (endsWithSubstr(norm, len, ext)) return false;
    }

    static constexpr std::string_view kBlockedSubstrings[] = {
        "levels/",
        "menu/",
        "fonts/",
        "hud/",
        "minimap",
        "ingamemap",
        "atlas/meme",
        "lightmap",
        "hemimap",
        "colormap",
        "detailmap",
        "lowdetail",
        "envmap",
        "shadow",
        "water/",
        "sky/",
        "editor",
    };
    for (std::string_view pat : kBlockedSubstrings) {
        if (containsSubstr(norm, len, pat)) return false;
    }
    return true;
}

bool isTextureEligibleForDefaultPool(const VC71String* fileName, const void* existingTex) noexcept {
    static_assert(kTex_NameOff + sizeof(VC71String) <= 0x78u,
                  "existingTex readability check must cover Texture::m_name");
    if (!existingTex || !isReadable(existingTex, 0x78u)) return false;
    const auto* texBytes = static_cast<const uint8_t*>(existingTex);

    // Exclude UI / MemeTexture (mipClassIndex == 1).
    const uint32_t mipClassIdx = *reinterpret_cast<const uint32_t*>(texBytes + kTex_MipClassIdxOff);
    if (mipClassIdx == 1u) return false;

    // Allow D3DPOOL_MANAGED (1) on initial load, or already-DEFAULT (0) on Alt-Tab device reset.
    const uint32_t pool = *reinterpret_cast<const uint32_t*>(texBytes + kTex_PoolOff);
    if (pool > 1u) return false;

    if (!isPathEligibleForDefaultPool(fileName, true, false)) return false;
    // texName resides inside [existingTex, existingTex + 0x78), already validated above.
    const auto* texName = reinterpret_cast<const VC71String*>(texBytes + kTex_NameOff);
    if (!isPathEligibleForDefaultPool(texName, false, true)) return false;

    return true;
}

// ---------------------------------------------------------------------------
// VA1b: ParticleSystemManager::preLoadLevel leak guard
// ---------------------------------------------------------------------------
PR_HOOK_ALIGN void __attribute__((thiscall)) hookPsmPreLoadLevel(void* psm) {
    propti::joinOverlapPsm();
    if (psm && isReadable(static_cast<uint8_t*>(psm) + 0x8C92, 1u)) {
        const uint8_t loaded = *(static_cast<uint8_t*>(psm) + 0x8C92);
        if (loaded != 0u && g_fnPsmUnloadLevel) {
            g_fnPsmUnloadLevel(psm);
            g_statPsmLeaksPrevented.fetch_add(1u, std::memory_order_relaxed);
        }
    }
    if (g_origPsmPreLoadLevel) {
        g_origPsmPreLoadLevel(psm);
    }
}

// ---------------------------------------------------------------------------
// VA2: Selective D3DPOOL_DEFAULT 2D DDS creation + reusable staging cache
// ---------------------------------------------------------------------------
PR_HOOK_ALIGN void* __attribute__((thiscall)) hookLoadTexFromFile(
    void* texMgr, const VC71String* fileName, void* existingTex, uint8_t flag1, uint8_t flag2) {
    if (!g_origLoadTexFromFile) return nullptr;

    void* dev = getD3DDevice();
    const bool safeForDefault = isDeviceSafeForDefaultPool(dev);
    if (!safeForDefault && g_va2Mode > 0 && existingTex && isReadable(existingTex, 0x78u)) {
        // Windowed -> Exclusive Fullscreen switch: demote previously VA2-promoted textures
        // back to D3DPOOL_MANAGED so retail loadTextureFromFile recreates them in MANAGED.
        auto* texBytes = static_cast<uint8_t*>(existingTex);
        const uint32_t pool = *reinterpret_cast<const uint32_t*>(texBytes + kTex_PoolOff);
        const uint32_t fmt = *reinterpret_cast<const uint32_t*>(texBytes + kTex_FormatOff);
        const uint32_t depth = *reinterpret_cast<const uint32_t*>(texBytes + kTex_DepthOff);
        const uint32_t mipClassIdx = *reinterpret_cast<const uint32_t*>(texBytes + kTex_MipClassIdxOff);
        if (pool == kD3DPoolDefault && mipClassIdx != 1u && depth == 1u &&
            isAllowedDefaultPoolFormat(fmt) &&
            isPathEligibleForDefaultPool(fileName, true, false) &&
            isPathEligibleForDefaultPool(reinterpret_cast<const VC71String*>(texBytes + kTex_NameOff), false, true)) {
            *reinterpret_cast<uint32_t*>(texBytes + kTex_PoolOff) = kD3DPoolManaged;
        }
    }
    if (!safeForDefault || !isTextureEligibleForDefaultPool(fileName, existingTex)) {
        if (existingTex) {
            g_statDefaultPoolSkipped.fetch_add(1u, std::memory_order_relaxed);
        }
        return g_origLoadTexFromFile(texMgr, fileName, existingTex, flag1, flag2);
    }

    DWORD expected = 0u;
    if (!g_eligibleTid.compare_exchange_strong(
            expected, GetCurrentThreadId(), std::memory_order_relaxed, std::memory_order_relaxed)) {
        if (existingTex) {
            g_statDefaultPoolSkipped.fetch_add(1u, std::memory_order_relaxed);
        }
        return g_origLoadTexFromFile(texMgr, fileName, existingTex, flag1, flag2);
    }

    void* res = g_origLoadTexFromFile(texMgr, fileName, existingTex, flag1, flag2);
    g_eligibleTid.store(0u, std::memory_order_relaxed);
    return res;
}

// Retail RendDX9.dll bugfix (TextureManager::refreshFileSuffix @ 0x100199C8 / 0x100199ED):
// When a map's customTextureSuffix has no suffixed variant and refreshFileSuffix falls back
// to the unsuffixed base texture, retail forgets to clear EngineTexture::usedSuffixedFile (+0x78).
// A later device Reset() -> TextureManager::reupload() then constructs <base>_<suffix>.dds and
// hits a fatal TextureManager.cpp:761 Debug Assertion crash. Clear +0x78 on unsuffixed fallback.
PR_HOOK_ALIGN void* __attribute__((thiscall)) hookRefreshUnsuffixedLoadTexFromFile(
    void* texMgr, const VC71String* fileName, void* existingTex, uint8_t flag1, uint8_t flag2) {
    void* res = hookLoadTexFromFile(texMgr, fileName, existingTex, flag1, flag2);
    if (existingTex && isReadable(existingTex, kTex_UsedSuffixedOff + 1u)) {
        static_cast<uint8_t*>(existingTex)[kTex_UsedSuffixedOff] = 0u;
    }
    return res;
}

bool tryStripCustomSuffixDds(void* texMgr, const VC71String* fileName, char* outBuf, size_t outCap) noexcept {
    if (!texMgr || !fileName || !outBuf || outCap < 8u) return false;
    const char* namePtr = nullptr;
    size_t nameLen = 0u;
    if (!readVc71StringViewFast(fileName, false, namePtr, nameLen) || nameLen < 6u || nameLen >= outCap) {
        return false;
    }
    const auto* sufStr = reinterpret_cast<const VC71String*>(
        static_cast<const uint8_t*>(texMgr) + proffsets::renddx9::kTexMgr_FileSuffixOff);
    const char* sufPtr = nullptr;
    size_t sufLen = 0u;
    if (!readVc71StringViewFast(sufStr, false, sufPtr, sufLen) || sufLen == 0u) {
        return false;
    }
    // Check case-insensitive tail "_<m_fileSuffix>.dds"
    const size_t tailLen = 1u + sufLen + 4u;
    if (nameLen <= tailLen) return false;
    const size_t tailStart = nameLen - tailLen;
    if (namePtr[tailStart] != '_') return false;
    for (size_t i = 0u; i < sufLen; ++i) {
        if (toLowerAscii(static_cast<unsigned char>(namePtr[tailStart + 1u + i])) !=
            toLowerAscii(static_cast<unsigned char>(sufPtr[i]))) {
            return false;
        }
    }
    static constexpr char kDds[4] = {'.', 'd', 'd', 's'};
    for (size_t i = 0u; i < 4u; ++i) {
        if (toLowerAscii(static_cast<unsigned char>(namePtr[nameLen - 4u + i])) !=
            static_cast<unsigned char>(kDds[i])) {
            return false;
        }
    }
    if (tailStart + 4u >= outCap) return false;
    std::memcpy(outBuf, namePtr, tailStart);
    std::memcpy(outBuf + tailStart, ".dds", 4u);
    outBuf[tailStart + 4u] = '\0';
    return true;
}

// Retail RendDX9.dll bugfix (TextureManager::reupload @ 0x10019001):
// On onDeviceReset() (e.g. Alt-Tab during map load after Init.con changes customTextureSuffix
// or after an unmounted previous map's ZIP), reupload() calls loadTextureFromFile(..., useFallback=1)
// on the suffixed name, causing a fatal TextureManager.cpp:761 Debug Assertion crash if missing.
// Probe with useFallback=0 first (zero overhead on hits); on miss, clear usedSuffixedFile and
// fall back cleanly to the unsuffixed base .dds (and finally common/textures/wantu.dds).
PR_HOOK_ALIGN void* __attribute__((thiscall)) hookReuploadLoadTexFromFile(
    void* texMgr, const VC71String* fileName, void* existingTex, uint8_t flag1, uint8_t flag2) {
    if (!existingTex || flag2 == 0u || !g_fnStrCtorCStr || !g_fnStrDtor) {
        return hookLoadTexFromFile(texMgr, fileName, existingTex, flag1, flag2);
    }

    void* res = hookLoadTexFromFile(texMgr, fileName, existingTex, flag1, 0u);
    if (res) return res;

    if (isReadable(existingTex, kTex_UsedSuffixedOff + 1u)) {
        auto* texBytes = static_cast<uint8_t*>(existingTex);
        if (texBytes[kTex_UsedSuffixedOff] != 0u) {
            texBytes[kTex_UsedSuffixedOff] = 0u;
            char basePath[512];
            if (tryStripCustomSuffixDds(texMgr, fileName, basePath, sizeof(basePath))) {
                VC71String baseStr{};
                g_fnStrCtorCStr(&baseStr, basePath);
                res = hookLoadTexFromFile(texMgr, &baseStr, existingTex, flag1, 0u);
                g_fnStrDtor(&baseStr);
                if (res) {
                    g_statReuploadSuffixFixes.fetch_add(1u, std::memory_order_relaxed);
                    return res;
                }
            }
        }
    }

    VC71String wantuStr{};
    g_fnStrCtorCStr(&wantuStr, "common/textures/wantu.dds");
    res = hookLoadTexFromFile(texMgr, &wantuStr, existingTex, flag1, 0u);
    g_fnStrDtor(&wantuStr);
    g_statReuploadMissingFallbacks.fetch_add(1u, std::memory_order_relaxed);
    return res;
}

bool attachCreatedTexture(void* existingTex, void* d3dTex, const TexDesc& desc, uint32_t pool) noexcept {
    void* baseTex = nullptr;
    const bool attached = (comQueryInterface(d3dTex, g_iidBaseTexture9, &baseTex) == kS_OK && baseTex);
    if (attached) {
        g_fnTextureAttach(existingTex, baseTex, &desc);
        if (pool == kD3DPoolManaged) {
            const uint32_t prio = *reinterpret_cast<const uint32_t*>(
                static_cast<const uint8_t*>(existingTex) + kTex_PriorityOff);
            if (prio >= 15u) {
                comSetPriority(baseTex, prio);
            }
        }
        comRelease(baseTex);
    }
    comRelease(d3dTex);
    return attached;
}

PR_HOOK_ALIGN void* __attribute__((thiscall)) hookCreate2DFromFile(
    void* texMgr, uint32_t width, uint32_t height, uint32_t depth,
    uint32_t format, uint32_t mipLevels, uint32_t usage, void* existingTex) {
    if (!g_origCreate2DOrVol) return nullptr;

    const DWORD tid = GetCurrentThreadId();
    if (g_eligibleTid.load(std::memory_order_relaxed) != tid ||
        depth != 1u || usage != 0u || !existingTex || !g_fnTextureAttach || !g_iidBaseTexture9) {
        return g_origCreate2DOrVol(texMgr, width, height, depth, format, mipLevels, usage, existingTex);
    }

    auto* texBytes = static_cast<uint8_t*>(existingTex);
    const bool hasExisting = (texBytes[kTex_HasExistingOff] != 0u);
    const uint32_t useW = hasExisting ? *reinterpret_cast<const uint32_t*>(texBytes + kTex_WidthOff) : width;
    const uint32_t useH = hasExisting ? *reinterpret_cast<const uint32_t*>(texBytes + kTex_HeightOff) : height;
    const uint32_t useMips = hasExisting ? *reinterpret_cast<const uint32_t*>(texBytes + kTex_MipLevelsOff) : mipLevels;
    const uint32_t useFmt = hasExisting ? *reinterpret_cast<const uint32_t*>(texBytes + kTex_FormatOff) : format;
    const uint32_t useDepth = hasExisting ? *reinterpret_cast<const uint32_t*>(texBytes + kTex_DepthOff) : depth;

    if (useDepth != 1u || useW == 0u || useH == 0u || !isAllowedDefaultPoolFormat(useFmt) ||
        (isDxtFormat(useFmt) && !isDxtDimsValidForDefaultPool(useW, useH, useMips))) {
        g_statDefaultPoolSkipped.fetch_add(1u, std::memory_order_relaxed);
        return g_origCreate2DOrVol(texMgr, width, height, depth, format, mipLevels, usage, existingTex);
    }

    void* dev = getD3DDevice();
    if (!dev) {
        return g_origCreate2DOrVol(texMgr, width, height, depth, format, mipLevels, usage, existingTex);
    }

    void* d3dTex = nullptr;
    int32_t hr = comDeviceCreateTexture(dev, useW, useH, useMips, usage, useFmt, kD3DPoolDefault, &d3dTex);
    if (hr == kS_OK && d3dTex) {
        *reinterpret_cast<uint32_t*>(texBytes + kTex_PoolOff) = kD3DPoolDefault;
        TexDesc desc{useW, useH, 1u, useMips, useFmt, kD3DResourceType2D, 0x7FFFFFFFu};
        if (attachCreatedTexture(existingTex, d3dTex, desc, kD3DPoolDefault)) {
            g_statDefaultPoolOk.fetch_add(1u, std::memory_order_relaxed);
            g_statDefaultPoolBytes.fetch_add(calcMipChainBytes(useW, useH, useMips, useFmt), std::memory_order_relaxed);
            return existingTex;
        }
    }

    // Graceful fallback to D3DPOOL_MANAGED without mutating global TM+0x20 or risking
    // retail create2DOrVolumeTexture's double-OOM null deref.
    g_statDefaultPoolFallback.fetch_add(1u, std::memory_order_relaxed);
    d3dTex = nullptr;
    hr = comDeviceCreateTexture(dev, useW, useH, useMips, usage, useFmt, kD3DPoolManaged, &d3dTex);
    if (hr == kS_OK && d3dTex) {
        *reinterpret_cast<uint32_t*>(texBytes + kTex_PoolOff) = kD3DPoolManaged;
        TexDesc desc{useW, useH, 1u, useMips, useFmt, kD3DResourceType2D, 0x7FFFFFFFu};
        if (attachCreatedTexture(existingTex, d3dTex, desc, kD3DPoolManaged)) {
            return existingTex;
        }
    }

    // Double-OOM recovery: flush cached staging surfaces and reclaim empty memory slabs
    // before retrying D3DPOOL_MANAGED once more.
    resetTexVaOptCaches();
    reclaimEmptyMemorySlabs(true);
    d3dTex = nullptr;
    hr = comDeviceCreateTexture(dev, useW, useH, useMips, usage, useFmt, kD3DPoolManaged, &d3dTex);
    if (hr == kS_OK && d3dTex) {
        *reinterpret_cast<uint32_t*>(texBytes + kTex_PoolOff) = kD3DPoolManaged;
        TexDesc desc{useW, useH, 1u, useMips, useFmt, kD3DResourceType2D, 0x7FFFFFFFu};
        if (attachCreatedTexture(existingTex, d3dTex, desc, kD3DPoolManaged)) {
            return existingTex;
        }
    }

    return nullptr;
}

inline bool isSlotUnlockedLocked(const StagingSlot& s) noexcept {
    if (!s.surf) return false;
    if (g_unlockHooked) {
        return !s.inUse;
    }
    // Fallback only if textureUnlock detour could not be installed.
    const uint32_t rc = comAddRef(s.surf) - 1u;
    comRelease(s.surf);
    return rc == 1u;
}

PR_HOOK_ALIGN bool __attribute__((thiscall)) hookTextureUnlock(void* tex, void* rec) {
    void* stagingSurf = nullptr;
    if (tex && rec &&
        *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(tex) + kTex_PoolOff) == kD3DPoolDefault) {
        stagingSurf = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(rec) + kLockRec_StagingOff);
    }

    const bool ret = g_origTextureUnlock ? g_origTextureUnlock(tex, rec) : false;

    if (stagingSurf) {
        AcquireSRWLockExclusive(&g_stagingLock);
        for (uint32_t i = 0u; i < kMaxStagingSlots; ++i) {
            StagingSlot& s = g_stagingSlots[i];
            if (s.surf == stagingSurf) {
                s.inUse = false;
                s.lastUse = ++g_stagingClock;
                break;
            }
        }
        ReleaseSRWLockExclusive(&g_stagingLock);
    }
    return ret;
}

uint32_t evictUnlockedStagingLocked(uint32_t neededBytes) noexcept {
    uint32_t freedCount = 0u;
    while (g_stagingTotalBytes + neededBytes > kMaxStagingCacheBytes) {
        int victim = -1;
        uint64_t oldest = ~0ull;
        for (uint32_t i = 0u; i < kMaxStagingSlots; ++i) {
            StagingSlot& s = g_stagingSlots[i];
            if (!s.surf) continue;
            if (isSlotUnlockedLocked(s) && s.lastUse < oldest) {
                oldest = s.lastUse;
                victim = static_cast<int>(i);
            }
        }
        if (victim < 0) break;
        StagingSlot& v = g_stagingSlots[victim];
        comRelease(v.surf);
        g_stagingTotalBytes = (g_stagingTotalBytes >= v.bytes) ? (g_stagingTotalBytes - v.bytes) : 0u;
        v = StagingSlot{};
        ++freedCount;
    }
    return freedCount;
}

uint32_t flushAllStagingLocked() noexcept {
    uint32_t freedCount = 0u;
    for (uint32_t i = 0u; i < kMaxStagingSlots; ++i) {
        StagingSlot& s = g_stagingSlots[i];
        if (!s.surf) continue;
        comRelease(s.surf);
        s = StagingSlot{};
        ++freedCount;
    }
    g_stagingTotalBytes = 0u;
    return freedCount;
}

PR_HOOK_ALIGN void* __attribute__((thiscall)) hookCreateStagingSurface(
    void* self, void* dstSurf, uint32_t w, uint32_t h, uint32_t fmt) {
    const uint32_t bytes = calcSurfaceBytes(w, h, fmt);
    if (bytes == 0u || bytes > kMaxSingleStagingBytes) {
        g_statStagingMisses.fetch_add(1u, std::memory_order_relaxed);
        return g_origCreateStagingSurf ? g_origCreateStagingSurf(self, dstSurf, w, h, fmt) : nullptr;
    }

    AcquireSRWLockExclusive(&g_stagingLock);
    for (uint32_t i = 0u; i < kMaxStagingSlots; ++i) {
        StagingSlot& s = g_stagingSlots[i];
        if (!s.surf || s.width != w || s.height != h || s.format != fmt) continue;
        if (isSlotUnlockedLocked(s)) {
            s.inUse = true;
            s.lastUse = ++g_stagingClock;
            comAddRef(s.surf);
            void* out = s.surf;
            ReleaseSRWLockExclusive(&g_stagingLock);
            g_statStagingHits.fetch_add(1u, std::memory_order_relaxed);
            return out;
        }
    }
    ReleaseSRWLockExclusive(&g_stagingLock);

    g_statStagingMisses.fetch_add(1u, std::memory_order_relaxed);
    void* dev = getD3DDevice();
    if (!dev) {
        return g_origCreateStagingSurf ? g_origCreateStagingSurf(self, dstSurf, w, h, fmt) : nullptr;
    }

    void* tmpTex = nullptr;
    int32_t hr = comDeviceCreateTexture(dev, w, h, 1u, 0u, fmt, kD3DPoolSystemMem, &tmpTex);
    if (hr != kS_OK || !tmpTex) {
        // Reclaim cached staging memory and retry once before falling back.
        AcquireSRWLockExclusive(&g_stagingLock);
        const uint32_t freed = flushAllStagingLocked();
        ReleaseSRWLockExclusive(&g_stagingLock);
        if (freed > 0u) {
            g_statStagingFreed.fetch_add(freed, std::memory_order_relaxed);
        }
        tmpTex = nullptr;
        hr = comDeviceCreateTexture(dev, w, h, 1u, 0u, fmt, kD3DPoolSystemMem, &tmpTex);
        if (hr != kS_OK || !tmpTex) {
            return g_origCreateStagingSurf ? g_origCreateStagingSurf(self, dstSurf, w, h, fmt) : nullptr;
        }
    }

    void* surf = nullptr;
    const int32_t surfHr = comTexGetSurfaceLevel(tmpTex, 0u, &surf);
    comRelease(tmpTex);
    if (surfHr != kS_OK || !surf) {
        return g_origCreateStagingSurf ? g_origCreateStagingSurf(self, dstSurf, w, h, fmt) : nullptr;
    }

    uint32_t evicted = 0u;
    AcquireSRWLockExclusive(&g_stagingLock);
    evicted += evictUnlockedStagingLocked(bytes);
    int dstIdx = -1;
    for (uint32_t i = 0u; i < kMaxStagingSlots; ++i) {
        if (!g_stagingSlots[i].surf) {
            dstIdx = static_cast<int>(i);
            break;
        }
    }
    if (dstIdx < 0) {
        // Recompute LRU unlocked slot under the current lock (never reuse a pre-unlock index).
        int lruUnlockedIdx = -1;
        uint64_t lruTime = ~0ull;
        for (uint32_t i = 0u; i < kMaxStagingSlots; ++i) {
            StagingSlot& s = g_stagingSlots[i];
            if (!s.surf) continue;
            if (isSlotUnlockedLocked(s) && s.lastUse < lruTime) {
                lruTime = s.lastUse;
                lruUnlockedIdx = static_cast<int>(i);
            }
        }
        if (lruUnlockedIdx >= 0) {
            StagingSlot& s = g_stagingSlots[lruUnlockedIdx];
            const uint32_t afterBytes = (g_stagingTotalBytes >= s.bytes) ? (g_stagingTotalBytes - s.bytes) : 0u;
            if (bytes <= kMaxStagingCacheBytes - afterBytes) {
                comRelease(s.surf);
                g_stagingTotalBytes = afterBytes;
                s = StagingSlot{};
                dstIdx = lruUnlockedIdx;
                ++evicted;
            }
        }
    }
    if (dstIdx >= 0 && bytes <= kMaxStagingCacheBytes - g_stagingTotalBytes) {
        comAddRef(surf); // cache holds 1 ref; caller receives 1 ref (total == 2)
        g_stagingSlots[dstIdx] = StagingSlot{surf, w, h, fmt, bytes, ++g_stagingClock, true};
        g_stagingTotalBytes += bytes;
    }
    ReleaseSRWLockExclusive(&g_stagingLock);
    if (evicted > 0u) {
        g_statStagingFreed.fetch_add(evicted, std::memory_order_relaxed);
    }
    return surf;
}

} // namespace

void installTexVaOptHooks(HMODULE /*exeMod*/, HMODULE rendMod, const Config& cfg, LogFn logFn) {
    if (!rendMod) return;
    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_logFn = logFn;
    g_va2Mode = cfg.optDefaultPoolTextures;

    // VA1b: psmPreLoadLevel map-change leak guard
    if (cfg.optReclaimMemory && !g_psmHooked) {
        g_fnPsmUnloadLevel = reinterpret_cast<FnPsmVoid>(g_rendBase + proffsets::renddx9::kFn_PSM_UnloadLevel);
        void* origPsm = nullptr;
        if (patchRel32CallRva(g_rendBase,
                              proffsets::renddx9::kCallSite_ResMgr_PsmPreLoad,
                              proffsets::renddx9::kFn_PSM_PreLoadLevel,
                              reinterpret_cast<const void*>(&hookPsmPreLoadLevel),
                              &origPsm, logFn, "ResMgr::preLoadLevel->PSM::preLoadLevel")) {
            g_origPsmPreLoadLevel = reinterpret_cast<FnPsmVoid>(origPsm);
            g_psmHooked = true;
            if (logFn) logFn("tex_va_opt: installed VA1b psmPreLoadLevel leak guard");
        }
    }

    // VA2: Selective D3DPOOL_DEFAULT static 2D .dds textures + staging surface cache +
    // retail TextureManager::reupload/refreshFileSuffix suffix-fallback crash fix.
    if (cfg.optDefaultPoolTextures > 0 && !g_va2Hooked) {
        // Validate every single call site before patching any of them.
        const bool sitesValid =
            validateRel32Call(g_rendBase + kCallSite_TexMgr_Load1,
                              reinterpret_cast<uintptr_t>(g_rendBase + proffsets::renddx9::kFn_TexMgr_LoadFromFile)) &&
            validateRel32Call(g_rendBase + kCallSite_TexMgr_Load2,
                              reinterpret_cast<uintptr_t>(g_rendBase + proffsets::renddx9::kFn_TexMgr_LoadFromFile)) &&
            validateRel32Call(g_rendBase + kCallSite_TexMgr_Load3,
                              reinterpret_cast<uintptr_t>(g_rendBase + proffsets::renddx9::kFn_TexMgr_LoadFromFile)) &&
            validateRel32Call(g_rendBase + kCallSite_TexMgr_Load4,
                              reinterpret_cast<uintptr_t>(g_rendBase + proffsets::renddx9::kFn_TexMgr_LoadFromFile)) &&
            validateRel32Call(g_rendBase + kCallSite_TexMgr_Load5,
                              reinterpret_cast<uintptr_t>(g_rendBase + proffsets::renddx9::kFn_TexMgr_LoadFromFile)) &&
            validateRel32Call(g_rendBase + kCallSite_LoadFile_Create2D,
                              reinterpret_cast<uintptr_t>(g_rendBase + proffsets::renddx9::kFn_TexMgr_Create2DOrVol)) &&
            validateRel32Call(g_rendBase + kCallSite_TexLock_CreateStage,
                              reinterpret_cast<uintptr_t>(g_rendBase + kFn_CreateStagingSurface));

        if (!sitesValid) {
            if (logFn) logFn("tex_va_opt: skip VA2: one or more RendDX9 call sites failed validation");
            return;
        }

        g_fnTextureAttach = reinterpret_cast<FnTextureAttach>(g_rendBase + proffsets::renddx9::kFn_Texture_Attach);
        g_iidBaseTexture9 = g_rendBase + kGuid_IDirect3DBaseTexture9;
        g_origLoadTexFromFile = reinterpret_cast<FnLoadTexFromFile>(
            g_rendBase + proffsets::renddx9::kFn_TexMgr_LoadFromFile);
        g_origCreate2DOrVol = reinterpret_cast<FnCreate2DOrVol>(
            g_rendBase + proffsets::renddx9::kFn_TexMgr_Create2DOrVol);
        g_origCreateStagingSurf = reinterpret_cast<FnCreateStagingSurf>(
            g_rendBase + kFn_CreateStagingSurface);
        auto* ctorSlot = reinterpret_cast<FnVc71StrCtorCStr*>(
            g_rendBase + proffsets::renddx9::kIat_Vc71Str_CtorCStr);
        auto* dtorSlot = reinterpret_cast<FnVc71StrDtor*>(
            g_rendBase + proffsets::renddx9::kIat_Vc71Str_Dtor);
        if (isReadable(ctorSlot, sizeof(void*)) && isReadable(dtorSlot, sizeof(void*))) {
            g_fnStrCtorCStr = *ctorSlot;
            g_fnStrDtor = *dtorSlot;
        }

        // Detour textureUnlock (RendDX9.dll 0x10014F00) BEFORE enabling staging cache so
        // StagingSlot::inUse tracks exact lock/unlock lifetime without AddRef/Release probing.
        static constexpr uint8_t kUnlockPrologue[8] = { 0x55, 0x8B, 0xEC, 0x56, 0x8B, 0x75, 0x08, 0x57 };
        if (patchDetourWithTrampoline(g_rendBase + kFn_TextureUnlock,
                                      kUnlockPrologue, sizeof(kUnlockPrologue),
                                      reinterpret_cast<const void*>(&hookTextureUnlock),
                                      reinterpret_cast<void**>(&g_origTextureUnlock),
                                      g_texVaStubPage, g_texVaStubUsed,
                                      logFn, "textureUnlock")) {
            g_unlockHooked = true;
            if (g_texVaStubPage) {
                protectExecStubReadOnly(g_texVaStubPage, 4096u);
            }
        }

        // Install staging cache & create2D hook before enabling loadTextureFromFile eligibility.
        const bool stageOk = patchRel32CallRva(g_rendBase, kCallSite_TexLock_CreateStage, kFn_CreateStagingSurface,
                                               reinterpret_cast<const void*>(&hookCreateStagingSurface),
                                               nullptr, logFn, "textureLock->createStagingSurface");
        if (stageOk) {
            g_stagingHooked = true;
        }
        const bool createOk = patchRel32CallRva(g_rendBase, kCallSite_LoadFile_Create2D,
                                                proffsets::renddx9::kFn_TexMgr_Create2DOrVol,
                                                reinterpret_cast<const void*>(&hookCreate2DFromFile),
                                                nullptr, logFn, "loadTextureFromFile->create2D");
        if (stageOk && createOk) {
            struct LoadSitePatch {
                uintptr_t rva;
                const void* fn;
                const char* label;
            };
            const LoadSitePatch loadSites[5] = {
                {kCallSite_TexMgr_Load1, reinterpret_cast<const void*>(&hookReuploadLoadTexFromFile), "TexMgr::reupload->loadTextureFromFile"},
                {kCallSite_TexMgr_Load2, reinterpret_cast<const void*>(&hookLoadTexFromFile), "TexMgr::getTexture->loadTextureFromFile"},
                {kCallSite_TexMgr_Load3, reinterpret_cast<const void*>(&hookLoadTexFromFile), "TexMgr::refreshSuffix#1->loadTextureFromFile"},
                {kCallSite_TexMgr_Load4, reinterpret_cast<const void*>(&hookRefreshUnsuffixedLoadTexFromFile), "TexMgr::refreshSuffix#2->loadTextureFromFile"},
                {kCallSite_TexMgr_Load5, reinterpret_cast<const void*>(&hookRefreshUnsuffixedLoadTexFromFile), "TexMgr::refreshSuffix#3->loadTextureFromFile"},
            };
            int loadPatched = 0;
            int loadFailed = 0;
            for (const auto& s : loadSites) {
                if (patchRel32CallRva(g_rendBase, s.rva, proffsets::renddx9::kFn_TexMgr_LoadFromFile,
                                      s.fn, nullptr, logFn, s.label)) {
                    ++loadPatched;
                } else {
                    ++loadFailed;
                }
            }
            if (loadFailed == 0) {
                g_va2Hooked = true;
                if (logFn) {
                    logFn("tex_va_opt: installed VA2 selective D3DPOOL_DEFAULT 2D DDS (mode=%d, cap=12MB, slots=32, suffix_fix=%d, unlock_track=%d)",
                          g_va2Mode, (g_fnStrCtorCStr && g_fnStrDtor) ? 1 : 0, g_unlockHooked ? 1 : 0);
                }
            } else if (logFn) {
                logFn("WARN tex_va_opt: VA2 partial hook install (%d/5 loadTextureFromFile sites patched, %d failed)",
                      loadPatched, loadFailed);
            }
        }
    }
}

void resetTexVaOptCaches() {
    g_poolSafetyDev = nullptr;
    if (!g_stagingHooked && !g_va2Hooked) return;
    AcquireSRWLockExclusive(&g_stagingLock);
    const uint32_t freed = flushAllStagingLocked();
    ReleaseSRWLockExclusive(&g_stagingLock);
    if (freed > 0u) {
        g_statStagingFreed.fetch_add(freed, std::memory_order_relaxed);
    }
}

void logTexVaOptStats(LogFn logFn) {
    if (!logFn || (!g_psmHooked && !g_va2Hooked && !g_stagingHooked)) return;
    const double bytesMB = static_cast<double>(g_statDefaultPoolBytes.load(std::memory_order_relaxed)) / (1024.0 * 1024.0);
    logFn("tex_va_opt: psmLeaksPrevented=%llu defaultPool(mode=%d ok=%llu fallback=%llu skipped=%llu bytesMB=%.2f) "
          "reuploadFixes(suffix=%llu missing=%llu) staging(hits=%llu misses=%llu freed=%llu)",
          static_cast<unsigned long long>(g_statPsmLeaksPrevented.load(std::memory_order_relaxed)),
          g_va2Mode,
          static_cast<unsigned long long>(g_statDefaultPoolOk.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_statDefaultPoolFallback.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_statDefaultPoolSkipped.load(std::memory_order_relaxed)),
          bytesMB,
          static_cast<unsigned long long>(g_statReuploadSuffixFixes.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_statReuploadMissingFallbacks.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_statStagingHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_statStagingMisses.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_statStagingFreed.load(std::memory_order_relaxed)));
}

} // namespace propti
