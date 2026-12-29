#include "load_opt.h"

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "fx_cache.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "timing.h"

namespace propti {

namespace {

uintptr_t g_exeBase = 0;
uintptr_t g_rendBase = 0;
LoadOptLogFn g_loadLogFn = nullptr;
LoadOptLogFn g_l10LogFn = nullptr;
bool g_gsiPatched = false;
bool g_l2aApplied = false;
bool g_l2bApplied = false;
bool g_l2cApplied = false;
bool g_l9Applied = false;
bool g_l10aApplied = false;
bool g_l10bApplied = false;
bool g_l11Applied = false;
bool g_l12Applied = false;
bool g_shaderDiagApplied = false;
bool g_shaderDiagEnabled = false;
bool g_d3dx24LaaApplied = false;

std::atomic<uint32_t> g_l12Posted{0};
std::atomic<uint32_t> g_l12Skipped{0};
std::atomic<uint32_t> g_l12PresentNoWait{0};
void*   g_l12LastCb = nullptr;
int64_t g_l12LastPostQpc = 0;
bool    g_l12HasPosted = false;
int64_t g_l12MinIntervalQpc = 0;

using FnRendererPresent = uint8_t(__attribute__((thiscall)) *)(void* self, uint32_t mode);
FnRendererPresent g_origRendererPresent = nullptr;

std::atomic<uint32_t> g_gsiFastCalls{0};
std::atomic<uint32_t> g_cfxDoubleReadSkips{0};
std::atomic<uint32_t> g_fxRealReads{0};

// Per-family breakdown of L2b shader reads (bm / stm / sm / other) + sampled .fx paths.
std::atomic<uint32_t> g_cfxSkipsBm{0};
std::atomic<uint32_t> g_cfxSkipsStm{0};
std::atomic<uint32_t> g_cfxSkipsSm{0};
std::atomic<uint32_t> g_cfxSkipsOther{0};
std::atomic<uint32_t> g_fxReadsBm{0};
std::atomic<uint32_t> g_fxReadsStm{0};
std::atomic<uint32_t> g_fxReadsSm{0};
std::atomic<uint32_t> g_fxReadsOther{0};

SRWLOCK g_diagLock = SRWLOCK_INIT;
char g_cfxCacheTag[48] = {};

constexpr size_t kMaxFxReadSamples = 12u;
struct FxReadSample {
    char path[160];
    uint32_t retLen;
};
FxReadSample g_fxReadSamples[kMaxFxReadSamples] = {};
uint32_t g_fxReadSampleCount = 0u;

std::atomic<uint32_t> g_techBuildLogs{0};
std::atomic<uint32_t> g_smMissLogs{0};

using FnReadEffectFile = uint32_t(__thiscall*)(void* thisPtr, const VC71String* path, uint8_t** outBuf);
FnReadEffectFile g_origReadEffectFile = nullptr;

using FnBuildTechMasks = uint8_t(__thiscall*)(void* self, const VC71String* mfxPath, const VC71String* prefix,
                                              const char* const* bitNames, void* techMap, void* maskVec);
FnBuildTechMasks g_origBuildTechMasks = nullptr;

using FnSkinnedFindShader = void*(__thiscall*)(void* self, uint32_t bits);
FnSkinnedFindShader g_origSkinnedFindShader = nullptr;

// ---------------------------------------------------------------------------
// L1: Retail PRBF2.exe 0x005A07C0: GSIStartAvailableCheck(ecx = const char* gamename)
// ---------------------------------------------------------------------------
PR_HOOK_ALIGN void __fastcall fastGsiStartAvailableCheck(const char* gamename) {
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

    if (!patchRel32Jump(fn, kExpectedPrologue, 5u,
                        reinterpret_cast<const void*>(&fastGsiStartAvailableCheck),
                        logFn, "L1 fast_gamespy_check")) {
        return false;
    }
    g_gsiPatched = true;
    if (logFn) {
        logFn("L1 fast_gamespy_check installed at %p -> %p",
              fn, reinterpret_cast<void*>(&fastGsiStartAvailableCheck));
    }
    return true;
}

// ---------------------------------------------------------------------------
// L2a: Clear RendDX9.dll first-load shader reload flag byte (ds:0x10238248).
// ---------------------------------------------------------------------------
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

// ---------------------------------------------------------------------------
// L2b: Eliminate shipped .cfx double-read in EffectManager::compileEffect.
// ---------------------------------------------------------------------------
bool endsWithCfx(const char* p, size_t n) noexcept {
    if (!p || n < 4u || n > 4096u) return false;
    return p[n - 4] == '.' &&
           std::tolower(static_cast<unsigned char>(p[n - 3])) == 'c' &&
           std::tolower(static_cast<unsigned char>(p[n - 2])) == 'f' &&
           std::tolower(static_cast<unsigned char>(p[n - 1])) == 'x';
}

enum class ShaderFamily : uint8_t { Bm = 0, Stm = 1, Sm = 2, Other = 3 };

ShaderFamily classifyShaderPath(const char* p, size_t n) {
    if (!p || n == 0u) return ShaderFamily::Other;
    // Find basename after last '/' or '\\'
    size_t start = 0u;
    for (size_t i = n; i > 0u; --i) {
        if (p[i - 1u] == '/' || p[i - 1u] == '\\') {
            start = i;
            break;
        }
    }
    const char* b = p + start;
    const size_t bn = n - start;
    auto startsWithCI = [&](const char* lit, size_t litLen) {
        if (bn < litLen) return false;
        for (size_t i = 0u; i < litLen; ++i) {
            if (std::tolower(static_cast<unsigned char>(b[i])) != lit[i]) return false;
        }
        return true;
    };
    if (startsWithCI("rashaderstm", 11u)) return ShaderFamily::Stm;
    if (startsWithCI("rashaderbm", 10u))  return ShaderFamily::Bm;
    if (startsWithCI("rashadersm", 10u))  return ShaderFamily::Sm;
    return ShaderFamily::Other;
}

void captureCfxCacheTag(const char* p, size_t n) {
    if (g_cfxCacheTag[0] != '\0' || !p || n < 8u) return;
    // Look for "}_" followed by digits/underscores before '/' (e.g. "{GUID}_3153_2/...")
    for (size_t i = 0u; i + 2u < n; ++i) {
        if (p[i] == '}' && p[i + 1u] == '_') {
            size_t j = i + 1u;
            while (j < n && p[j] != '/' && p[j] != '\\') ++j;
            const size_t len = j - (i + 1u);
            if (len > 0u && len < sizeof(g_cfxCacheTag)) {
                AcquireSRWLockExclusive(&g_diagLock);
                if (g_cfxCacheTag[0] == '\0') {
                    std::memcpy(g_cfxCacheTag, p + i + 1u, len);
                    g_cfxCacheTag[len] = '\0';
                }
                ReleaseSRWLockExclusive(&g_diagLock);
            }
            return;
        }
    }
}

PR_HOOK_ALIGN uint32_t __fastcall hookCompileEffectReadFile(void* thisPtr, void* /*edx*/, const VC71String* path, uint8_t** outBuf) {
    const char* p = nullptr;
    size_t n = 0u;
    const bool hasView = readVc71StringView(path, p, n);
    const ShaderFamily fam = hasView ? classifyShaderPath(p, n) : ShaderFamily::Other;

    if (hasView && endsWithCfx(p, n)) {
        if (outBuf) *outBuf = nullptr;
        g_cfxDoubleReadSkips.fetch_add(1, std::memory_order_relaxed);
        switch (fam) {
            case ShaderFamily::Bm:    g_cfxSkipsBm.fetch_add(1, std::memory_order_relaxed); break;
            case ShaderFamily::Stm:   g_cfxSkipsStm.fetch_add(1, std::memory_order_relaxed); break;
            case ShaderFamily::Sm:    g_cfxSkipsSm.fetch_add(1, std::memory_order_relaxed); break;
            case ShaderFamily::Other: g_cfxSkipsOther.fetch_add(1, std::memory_order_relaxed); break;
        }
        if (hasView && g_cfxCacheTag[0] == '\0') {
            captureCfxCacheTag(p, n);
        }
        return 1u;
    }

    g_fxRealReads.fetch_add(1, std::memory_order_relaxed);
    switch (fam) {
        case ShaderFamily::Bm:    g_fxReadsBm.fetch_add(1, std::memory_order_relaxed); break;
        case ShaderFamily::Stm:   g_fxReadsStm.fetch_add(1, std::memory_order_relaxed); break;
        case ShaderFamily::Sm:    g_fxReadsSm.fetch_add(1, std::memory_order_relaxed); break;
        case ShaderFamily::Other: g_fxReadsOther.fetch_add(1, std::memory_order_relaxed); break;
    }
    const uint32_t ret = g_origReadEffectFile ? g_origReadEffectFile(thisPtr, path, outBuf) : 0u;
    if (g_fxReadSampleCount < kMaxFxReadSamples) {
        AcquireSRWLockExclusive(&g_diagLock);
        if (g_fxReadSampleCount < kMaxFxReadSamples) {
            FxReadSample& s = g_fxReadSamples[g_fxReadSampleCount++];
            s.retLen = ret;
            if (hasView && n > 0u) {
                const size_t cp = n < (sizeof(s.path) - 1u) ? n : (sizeof(s.path) - 1u);
                std::memcpy(s.path, p, cp);
                s.path[cp] = '\0';
            } else {
                std::snprintf(s.path, sizeof(s.path), "<unreadable>");
            }
        }
        ReleaseSRWLockExclusive(&g_diagLock);
    }
    return ret;
}

// ---------------------------------------------------------------------------
// Shader & Technique Diagnostics (zero hot-path overhead)
// ---------------------------------------------------------------------------
struct TechMapNode {
    TechMapNode* left;
    TechMapNode* parent;
    TechMapNode* right;
    uint32_t key;
    void* val;
    uint8_t color;
    uint8_t isNil;
    uint8_t pad[2];
};

struct TechMapRaw {
    uint32_t pad0;
    TechMapNode* head;
    uint32_t size;
};

struct MetaFxMapNode {
    MetaFxMapNode* left;
    MetaFxMapNode* parent;
    MetaFxMapNode* right;
    VC71String key;     // +0x0C (28 bytes)
    uint8_t* metaFx;    // +0x28
    uint8_t color;      // +0x2C
    uint8_t isNil;      // +0x2D
    uint8_t pad[2];
};

bool techMapContainsKey(const TechMapRaw* map, uint32_t key) noexcept {
    if (!map || !isReadable(map, sizeof(TechMapRaw))) return false;
    const TechMapNode* head = map->head;
    if (!head || !isReadable(head, sizeof(TechMapNode))) return false;
    const TechMapNode* cur = head->parent; // _Root()
    uint32_t steps = 0u;
    while (cur && cur != head && isReadable(cur, sizeof(TechMapNode)) && !cur->isNil && steps < 64u) {
        if (key == cur->key) return true;
        cur = (key < cur->key) ? cur->left : cur->right;
        ++steps;
    }
    return false;
}

uint32_t readTechMapSize(uintptr_t mapAddr) noexcept {
    const auto* m = reinterpret_cast<const TechMapRaw*>(mapAddr);
    if (!m || !isReadable(m, sizeof(TechMapRaw))) return 0u;
    return m->size;
}

void formatTechMapKeys(uintptr_t mapAddr, char* buf, size_t cap, uint32_t maxKeys) {
    if (!buf || cap == 0u) return;
    buf[0] = '\0';
    const auto* m = reinterpret_cast<const TechMapRaw*>(mapAddr);
    if (!m || !isReadable(m, sizeof(TechMapRaw)) || m->size == 0u) return;
    const TechMapNode* head = m->head;
    if (!head || !isReadable(head, sizeof(TechMapNode))) return;
    const TechMapNode* cur = head->left; // begin()
    size_t pos = 0u;
    uint32_t emitted = 0u;
    uint32_t guard = 0u;
    while (cur && cur != head && isReadable(cur, sizeof(TechMapNode)) && !cur->isNil && guard < 128u) {
        if (emitted < maxKeys && pos + 16u < cap) {
            pos += static_cast<size_t>(std::snprintf(
                buf + pos, cap - pos, "%s%x%s",
                emitted ? "," : "",
                static_cast<unsigned>(cur->key),
                cur->val ? "" : "(null)"));
            ++emitted;
        }
        cur = vc71NextNode<TechMapNode, &TechMapNode::isNil>(cur);
        ++guard;
    }
    if (m->size > emitted && pos + 8u < cap) {
        std::snprintf(buf + pos, cap - pos, ",+%u", static_cast<unsigned>(m->size - emitted));
    }
}

void formatQualityMasks(const VC71Vector<uint32_t>* vec, char* buf, size_t cap, uint32_t& outCount) {
    outCount = 0u;
    if (!buf || cap == 0u) return;
    buf[0] = '\0';
    if (!vec || !isReadable(vec, sizeof(VC71Vector<uint32_t>))) return;
    if (!vec->first || vec->last < vec->first) return;
    const size_t n = static_cast<size_t>(vec->last - vec->first);
    if (n > 16u || !isReadable(vec->first, n * sizeof(uint32_t))) return;
    outCount = static_cast<uint32_t>(n);
    size_t pos = 0u;
    for (size_t i = 0u; i < n && pos + 12u < cap; ++i) {
        pos += static_cast<size_t>(std::snprintf(
            buf + pos, cap - pos, "%s%08x", i ? "," : "", static_cast<unsigned>(vec->first[i])));
    }
}

void formatVideoState(char* buf, size_t cap) {
    if (!buf || cap == 0u) return;
    buf[0] = '\0';
    if (!g_rendBase) return;
    uint32_t raPath = 0xFFFFFFFFu;
    uint32_t useLodQ = 0xFFFFFFFFu;
    auto** rendPtr = reinterpret_cast<uint8_t**>(g_rendBase + proffsets::renddx9::kGlobal_Renderer);
    if (isReadable(rendPtr, sizeof(void*)) && *rendPtr && isReadable(*rendPtr + 0x6CC, 8)) {
        raPath = *reinterpret_cast<const uint32_t*>(*rendPtr + 0x6CC);
        useLodQ = static_cast<uint32_t>(*reinterpret_cast<const uint8_t*>(*rendPtr + 0x6D0));
    }

    int q[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    auto** basePtr = reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_RendererBase);
    if (isReadable(basePtr, sizeof(void*)) && *basePtr && isReadable(*basePtr, sizeof(void*))) {
        void** vtbl = *reinterpret_cast<void***>(*basePtr);
        if (vtbl && isReadable(vtbl + 0x74 / 4, sizeof(void*))) {
            using FnGetPtr = void*(__thiscall*)(void*);
            void* vo = reinterpret_cast<FnGetPtr>(vtbl[0x74 / 4])(*basePtr);
            if (vo && isReadable(static_cast<const uint8_t*>(vo) + 0x28, sizeof(q))) {
                std::memcpy(q, static_cast<const uint8_t*>(vo) + 0x28, sizeof(q));
            }
        }
    }

    std::snprintf(buf, cap, "raPath=%u useLodQ=%u vo=[t=%d,g=%d,l=%d,dl=%d,ds=%d,fx=%d,tx=%d,tf=%d]",
                  static_cast<unsigned>(raPath), static_cast<unsigned>(useLodQ),
                  q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
}

void formatMetaFxCache(char* buf, size_t cap) {
    if (!buf || cap == 0u) return;
    buf[0] = '\0';
    if (!g_rendBase) return;
    auto** emPtr = reinterpret_cast<uint8_t**>(g_rendBase + proffsets::renddx9::kGlobal_RaEffectManager);
    if (!isReadable(emPtr, sizeof(void*)) || !*emPtr || !isReadable(*emPtr + 0x54, 12)) {
        std::snprintf(buf, cap, "em=null");
        return;
    }
    const uint8_t* em = *emPtr;
    const auto* head = *reinterpret_cast<const MetaFxMapNode* const*>(em + 0x58);
    const uint32_t sz = *reinterpret_cast<const uint32_t*>(em + 0x5C);
    size_t pos = static_cast<size_t>(std::snprintf(buf, cap, "n=%u", static_cast<unsigned>(sz)));
    if (!head || !isReadable(head, sizeof(MetaFxMapNode)) || sz == 0u) return;

    const MetaFxMapNode* cur = head->left;
    uint32_t guard = 0u;
    while (cur && cur != head && isReadable(cur, sizeof(MetaFxMapNode)) && !cur->isNil && guard < 16u) {
        const char* ks = nullptr;
        size_t kl = 0u;
        const bool okKey = readVc71StringView(&cur->key, ks, kl);
        // Extract basename of key for compactness
        const char* base = okKey ? ks : "?";
        if (okKey) {
            for (size_t i = kl; i > 0u; --i) {
                if (ks[i - 1u] == '/' || ks[i - 1u] == '\\') {
                    base = ks + i;
                    break;
                }
            }
        }
        int genCnt = -1;
        int depCnt = -1;
        if (cur->metaFx && isReadable(cur->metaFx + 0x9C, 0x18)) {
            const uintptr_t gFirst = *reinterpret_cast<const uintptr_t*>(cur->metaFx + 0x9C);
            const uintptr_t gLast  = *reinterpret_cast<const uintptr_t*>(cur->metaFx + 0xA0);
            if (gLast >= gFirst && (gLast - gFirst) <= 28u * 4096u) {
                genCnt = static_cast<int>((gLast - gFirst) / 28u);
            }
            const uintptr_t dFirst = *reinterpret_cast<const uintptr_t*>(cur->metaFx + 0xAC);
            const uintptr_t dLast  = *reinterpret_cast<const uintptr_t*>(cur->metaFx + 0xB0);
            if (dLast >= dFirst && (dLast - dFirst) <= 16u * 64u) {
                depCnt = static_cast<int>((dLast - dFirst) / 16u);
            }
        }
        if (pos + 40u < cap) {
            pos += static_cast<size_t>(std::snprintf(
                buf + pos, cap - pos, " %s(gen=%d,dep=%d)", base, genCnt, depCnt));
        }
        cur = vc71NextNode<MetaFxMapNode, &MetaFxMapNode::isNil>(cur);
        ++guard;
    }
}

void logFxReadSamples(LoadOptLogFn logFn) {
    if (!logFn || g_fxReadSampleCount == 0u) return;
    char line[768];
    size_t pos = 0u;
    AcquireSRWLockShared(&g_diagLock);
    const uint32_t cnt = g_fxReadSampleCount;
    for (uint32_t i = 0u; i < cnt && pos + 32u < sizeof(line); ++i) {
        pos += static_cast<size_t>(std::snprintf(
            line + pos, sizeof(line) - pos, "%s%s(len=%u)",
            i ? " " : "",
            g_fxReadSamples[i].path,
            static_cast<unsigned>(g_fxReadSamples[i].retLen)));
    }
    ReleaseSRWLockShared(&g_diagLock);
    logFn("L2b fx_read samples(%u): %s", static_cast<unsigned>(cnt), line);
}

PR_HOOK_ALIGN uint8_t __fastcall hookBuildTechniqueMasks(
    void* self, void* /*edx*/,
    const VC71String* mfxPath, const VC71String* prefix,
    const char* const* bitNames, void* techMap, void* maskVec) {
    const uint8_t ok = g_origBuildTechMasks
        ? g_origBuildTechMasks(self, mfxPath, prefix, bitNames, techMap, maskVec)
        : 0u;

    const uint32_t n = g_techBuildLogs.fetch_add(1, std::memory_order_relaxed);
    if (g_loadLogFn && n < 32u) {
        const char* mp = nullptr; size_t ml = 0u;
        const char* pp = nullptr; size_t pl = 0u;
        char mfxBuf[96] = "?";
        char pfxBuf[16] = "?";
        if (readVc71StringView(mfxPath, mp, ml) && ml > 0u) {
            const size_t cp = ml < sizeof(mfxBuf) - 1u ? ml : sizeof(mfxBuf) - 1u;
            std::memcpy(mfxBuf, mp, cp); mfxBuf[cp] = '\0';
        }
        if (readVc71StringView(prefix, pp, pl) && pl > 0u) {
            const size_t cp = pl < sizeof(pfxBuf) - 1u ? pl : sizeof(pfxBuf) - 1u;
            std::memcpy(pfxBuf, pp, cp); pfxBuf[cp] = '\0';
        }
        char voBuf[128];
        formatVideoState(voBuf, sizeof(voBuf));
        char maskBuf[96];
        uint32_t maskCnt = 0u;
        formatQualityMasks(static_cast<const VC71Vector<uint32_t>*>(maskVec), maskBuf, sizeof(maskBuf), maskCnt);
        const uint32_t mapSz = readTechMapSize(reinterpret_cast<uintptr_t>(techMap));
        char mfxCacheBuf[256];
        formatMetaFxCache(mfxCacheBuf, sizeof(mfxCacheBuf));
        g_loadLogFn("shader_diag tech_build #%u: pfx=%s mfx=%s ok=%u %s masks(%u)=[%s] mapSize=%u l2b(cfx=%u fx=%u) mfx=[%s]",
                    static_cast<unsigned>(n + 1u), pfxBuf, mfxBuf, static_cast<unsigned>(ok),
                    voBuf, static_cast<unsigned>(maskCnt), maskBuf, static_cast<unsigned>(mapSz),
                    static_cast<unsigned>(g_cfxDoubleReadSkips.load(std::memory_order_relaxed)),
                    static_cast<unsigned>(g_fxRealReads.load(std::memory_order_relaxed)),
                    mfxCacheBuf);
    }
    return ok;
}

void logSkinnedShaderMiss(uint32_t bits, const char* caller) {
    const uint32_t n = g_smMissLogs.fetch_add(1, std::memory_order_relaxed);
    if (!g_loadLogFn || n >= 8u || !g_rendBase) return;

    char voBuf[128];
    formatVideoState(voBuf, sizeof(voBuf));

    const auto readByte = [](uintptr_t addr) -> int {
        const auto* p = reinterpret_cast<const uint8_t*>(addr);
        return isReadable(p, 1) ? static_cast<int>(*p) : -1;
    };
    const int pStm = readByte(g_rendBase + proffsets::renddx9::kGlobal_STM_TechniquesPending);
    const int pBm  = readByte(g_rendBase + proffsets::renddx9::kGlobal_BM_TechniquesPending);
    const int pSm  = readByte(g_rendBase + proffsets::renddx9::kGlobal_SM_TechniquesPending);
    const int fRel = readByte(g_rendBase + proffsets::renddx9::kGlobal_FirstLevelShaderReload);

    char maskBuf[96];
    uint32_t maskCnt = 0u;
    formatQualityMasks(reinterpret_cast<const VC71Vector<uint32_t>*>(
        g_rendBase + proffsets::renddx9::kGlobal_SkinnedMeshQualityMasks), maskBuf, sizeof(maskBuf), maskCnt);

    const uint32_t stmSz = readTechMapSize(g_rendBase + proffsets::renddx9::kGlobal_STM_TechniquesMap);
    const uint32_t bmSz  = readTechMapSize(g_rendBase + proffsets::renddx9::kGlobal_BM_TechniquesMap);
    const uint32_t smSz  = readTechMapSize(g_rendBase + proffsets::renddx9::kGlobal_SM_TechniquesMap);

    char smKeysBuf[256];
    formatTechMapKeys(g_rendBase + proffsets::renddx9::kGlobal_SM_TechniquesMap, smKeysBuf, sizeof(smKeysBuf), 24u);

    char mfxCacheBuf[256];
    formatMetaFxCache(mfxCacheBuf, sizeof(mfxCacheBuf));

    g_loadLogFn("WARN shader_diag SM_MISS: caller=%s bits=0x%x(%u) %s pending(stm=%d bm=%d sm=%d firstRel=%d) "
                "mapSz(stm=%u bm=%u sm=%u) smMasks(%u)=[%s] smKeys=[%s] mfx=[%s] "
                "l2b(cfx=%u[bm=%u stm=%u sm=%u oth=%u tag=%s] fx=%u[bm=%u stm=%u sm=%u oth=%u])",
                caller ? caller : "?",
                static_cast<unsigned>(bits), static_cast<unsigned>(bits),
                voBuf, pStm, pBm, pSm, fRel,
                static_cast<unsigned>(stmSz), static_cast<unsigned>(bmSz), static_cast<unsigned>(smSz),
                static_cast<unsigned>(maskCnt), maskBuf, smKeysBuf, mfxCacheBuf,
                static_cast<unsigned>(g_cfxDoubleReadSkips.load(std::memory_order_relaxed)),
                static_cast<unsigned>(g_cfxSkipsBm.load(std::memory_order_relaxed)),
                static_cast<unsigned>(g_cfxSkipsStm.load(std::memory_order_relaxed)),
                static_cast<unsigned>(g_cfxSkipsSm.load(std::memory_order_relaxed)),
                static_cast<unsigned>(g_cfxSkipsOther.load(std::memory_order_relaxed)),
                g_cfxCacheTag[0] ? g_cfxCacheTag : "none",
                static_cast<unsigned>(g_fxRealReads.load(std::memory_order_relaxed)),
                static_cast<unsigned>(g_fxReadsBm.load(std::memory_order_relaxed)),
                static_cast<unsigned>(g_fxReadsStm.load(std::memory_order_relaxed)),
                static_cast<unsigned>(g_fxReadsSm.load(std::memory_order_relaxed)),
                static_cast<unsigned>(g_fxReadsOther.load(std::memory_order_relaxed)));
    logFxReadSamples(g_loadLogFn);
}

PR_HOOK_ALIGN void* __fastcall hookSkinnedFindShader1(void* self, void* /*edx*/, uint32_t bits) {
    if (g_rendBase) {
        const auto* smMap = reinterpret_cast<const TechMapRaw*>(
            g_rendBase + proffsets::renddx9::kGlobal_SM_TechniquesMap);
        if (!techMapContainsKey(smMap, bits)) {
            logSkinnedShaderMiss(bits, "draw_main");
        }
    }
    return g_origSkinnedFindShader ? g_origSkinnedFindShader(self, bits) : nullptr;
}

PR_HOOK_ALIGN void* __fastcall hookSkinnedFindShader2(void* self, void* /*edx*/, uint32_t bits) {
    if (g_rendBase) {
        const auto* smMap = reinterpret_cast<const TechMapRaw*>(
            g_rendBase + proffsets::renddx9::kGlobal_SM_TechniquesMap);
        if (!techMapContainsKey(smMap, bits)) {
            logSkinnedShaderMiss(bits, "draw_ptlight");
        }
    }
    return g_origSkinnedFindShader ? g_origSkinnedFindShader(self, bits) : nullptr;
}

bool installShaderDiagHooks(uintptr_t rendBase, LoadOptLogFn logFn) {
    const uintptr_t expectedBuild = rendBase + proffsets::renddx9::kFn_Mesh_BuildTechniqueMasks;
    const uintptr_t buildSites[3] = {
        proffsets::renddx9::kCallSite_BM_BuildTechMasks,
        proffsets::renddx9::kCallSite_SM_BuildTechMasks,
        proffsets::renddx9::kCallSite_STM_BuildTechMasks,
    };
    int buildPatched = 0;
    for (uintptr_t rva : buildSites) {
        void* orig = nullptr;
        if (patchRel32Call(reinterpret_cast<uint8_t*>(rendBase + rva), expectedBuild,
                           reinterpret_cast<const void*>(&hookBuildTechniqueMasks),
                           &orig, logFn, "shader_diag buildTechMasks")) {
            g_origBuildTechMasks = reinterpret_cast<FnBuildTechMasks>(orig);
            ++buildPatched;
        }
    }

    const uintptr_t expectedFind = rendBase + proffsets::renddx9::kFn_SkinnedMesh_FindShaderBits;
    int findPatched = 0;
    void* origFind = nullptr;
    if (patchRel32Call(reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kCallSite_SkinnedMesh_FindShader1),
                       expectedFind, reinterpret_cast<const void*>(&hookSkinnedFindShader1),
                       &origFind, logFn, "shader_diag smFind1")) {
        g_origSkinnedFindShader = reinterpret_cast<FnSkinnedFindShader>(origFind);
        ++findPatched;
    }
    if (patchRel32Call(reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kCallSite_SkinnedMesh_FindShader2),
                       expectedFind, reinterpret_cast<const void*>(&hookSkinnedFindShader2),
                       &origFind, logFn, "shader_diag smFind2")) {
        g_origSkinnedFindShader = reinterpret_cast<FnSkinnedFindShader>(origFind);
        ++findPatched;
    }

    g_shaderDiagApplied = (buildPatched > 0 || findPatched > 0);
    if (logFn) {
        logFn("shader_diag installed: techBuild=%d/3 smFind=%d/2", buildPatched, findPatched);
    }
    return g_shaderDiagApplied;
}

bool installSingleReadCfx(uintptr_t rendBase, LoadOptLogFn logFn) {
    uint8_t* site = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kCallSite_CompileEffect_Read);
    const uintptr_t expected = rendBase + proffsets::renddx9::kFn_EffectMgr_ReadEffectFile;
    void* orig = nullptr;
    if (!patchRel32Call(site, expected, reinterpret_cast<const void*>(&hookCompileEffectReadFile),
                        &orig, logFn, "L2b single_read_cfx")) {
        return false;
    }
    g_origReadEffectFile = reinterpret_cast<FnReadEffectFile>(orig);
    g_l2bApplied = true;
    if (logFn) logFn("L2b single_read_cfx installed at %p", site);
    return true;
}

// ---------------------------------------------------------------------------
// L2c: Default GSDeferredShaderPermutation to true (opt-in, off by default).
// ---------------------------------------------------------------------------
bool applyDeferredShaders(uintptr_t rendBase, LoadOptLogFn logFn) {
    struct PatchSite {
        uintptr_t rva;
        uint8_t expected[4];
        const char* label;
    };
    static const PatchSite kSites[2] = {
        {proffsets::renddx9::kPatch_DeferredShaderDef1, {0xC6, 0x45, 0x0F, 0x00}, "L2c deferred_shaders[1]"},
        {proffsets::renddx9::kPatch_DeferredShaderDef2, {0xC6, 0x45, 0x0B, 0x00}, "L2c deferred_shaders[2]"},
    };

    for (const auto& s : kSites) {
        uint8_t* p = reinterpret_cast<uint8_t*>(rendBase + s.rva);
        if (!isReadable(p, 4) || std::memcmp(p, s.expected, 4) != 0) {
            if (logFn) logFn("L2c deferred_shaders: byte mismatch at %p, aborting", p);
            return false;
        }
    }

    static const uint8_t kExpectedImm = 0x00;
    static const uint8_t kNewImm = 0x01;
    int patched = 0;
    for (const auto& s : kSites) {
        uint8_t* p = reinterpret_cast<uint8_t*>(rendBase + s.rva);
        if (patchBytes(p + 3, &kExpectedImm, &kNewImm, 1u, logFn, s.label)) {
            ++patched;
        } else if (logFn) {
            logFn("L2c deferred_shaders: failed to patch %s at %p (patched=%d/2)", s.label, p + 3, patched);
        }
    }
    g_l2cApplied = (patched == 2);
    if (logFn) logFn("L2c deferred_shaders patched %d/2 sites", patched);
    return g_l2cApplied;
}

// ---------------------------------------------------------------------------
// L9: Shorten RendDX9 CPU MHz RDTSC/QPC Sleep(1000) -> Sleep(20).
// Verified at RendDX9+0x00ED8F: 68 E8 03 00 00 (push 0x3E8) -> push 0x14 (20ms).
// ---------------------------------------------------------------------------
bool applyFastCpuProbe(uintptr_t rendBase, LoadOptLogFn logFn) {
    static const uint8_t kExpected[5] = {0x68, 0xE8, 0x03, 0x00, 0x00};
    uint8_t* p = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kPatch_CpuProbe_SleepMs);
    if (!isReadable(p, sizeof(kExpected)) || std::memcmp(p, kExpected, sizeof(kExpected)) != 0) {
        if (logFn) logFn("L9 fast_cpu_probe: byte mismatch at %p, skipping", p);
        return false;
    }
    static const uint8_t kNewMs[4] = {0x14, 0x00, 0x00, 0x00};
    if (!patchBytes(p + 1, kExpected + 1, kNewMs, sizeof(kNewMs), logFn, "L9 fast_cpu_probe")) {
        return false;
    }
    g_l9Applied = true;
    if (logFn) logFn("L9 fast_cpu_probe patched at %p (Sleep 1000ms -> 20ms)", p);
    return true;
}

// ---------------------------------------------------------------------------
// L10: Persistent binary FX cache for ShaderManager & DiceEffect .fx compiles.
// Caches official D3DX9 compiled binary effect blobs (ID3DXEffectCompiler::CompileEffect)
// keyed by 128-bit hash of (source + macros + flags + literal params) + #include hashes.
// ---------------------------------------------------------------------------
struct D3DXMacro {
    const char* Name;
    const char* Definition;
};

struct ID3DXBufferVtbl {
    HRESULT (__stdcall* QueryInterface)(void*, const void*, void**);
    ULONG   (__stdcall* AddRef)(void*);
    ULONG   (__stdcall* Release)(void*);
    void*   (__stdcall* GetBufferPointer)(void*);
    DWORD   (__stdcall* GetBufferSize)(void*);
};

struct ID3DXBufferMin {
    ID3DXBufferVtbl* lpVtbl;
};

struct ID3DXIncludeVtbl {
    HRESULT (__stdcall* Open)(void* self, int includeType, const char* pFileName,
                              const void* pParentData, const void** ppData, UINT* pBytes);
    HRESULT (__stdcall* Close)(void* self, const void* pData);
};

struct ID3DXIncludeMin {
    ID3DXIncludeVtbl* lpVtbl;
};

using FnD3DXCreateEffect = HRESULT(__stdcall*)(
    void* pDevice, const void* pSrcData, UINT SrcDataLen,
    const D3DXMacro* pDefines, void* pInclude, DWORD Flags,
    void* pPool, void** ppEffect, void** ppCompilationErrors);

using FnD3DXCreateEffectCompiler = HRESULT(__stdcall*)(
    const void* pSrcData, UINT SrcDataLen,
    const D3DXMacro* pDefines, void* pInclude, DWORD Flags,
    void** ppEffectCompiler, void** ppParseErrors);

using FnD3DXCreateBuffer = HRESULT(__stdcall*)(DWORD NumBytes, void** ppBuffer);

using FnCompGetParamByName = const char*(__stdcall*)(void* self, const char* hParent, const char* pName);
using FnCompSetInt = HRESULT(__stdcall*)(void* self, const char* hParam, int n);
using FnCompSetLiteral = HRESULT(__stdcall*)(void* self, const char* hParam, BOOL literal);
using FnCompCompileEffect = HRESULT(__stdcall*)(void* self, DWORD Flags, void** ppEffect, void** ppErrorMsgs);
using FnIUnknownRelease = ULONG(__stdcall*)(void* self);

FnD3DXCreateEffect g_origD3DXCreateEffect = nullptr;
FnD3DXCreateEffectCompiler g_origD3DXCreateEffectCompiler = nullptr;
FnD3DXCreateBuffer g_fnD3DXCreateBuffer = nullptr;

std::atomic<uint32_t> g_l10DiceHits{0};
std::atomic<uint32_t> g_l10DiceMisses{0};
std::atomic<uint32_t> g_l10MgrHits{0};
std::atomic<uint32_t> g_l10MgrMisses{0};
std::atomic<uint32_t> g_l10Fallbacks{0};
std::atomic<int64_t>  g_l10HitTicks{0};
std::atomic<int64_t>  g_l10MissTicks{0};

void hashDefines(StreamHash128& sh, const D3DXMacro* pDefines) {
    if (!pDefines) {
        sh.updateU32(0u);
        return;
    }
    uint32_t n = 0;
    while (n < 256u && isReadable(&pDefines[n], sizeof(D3DXMacro)) && pDefines[n].Name != nullptr) {
        sh.updateStr(pDefines[n].Name);
        sh.updateStr(pDefines[n].Definition);
        ++n;
    }
    sh.updateU32(n);
}

// Tracking ID3DXInclude proxy for Site 10B (captures every #include opened on miss)
struct TrackingInclude {
    ID3DXIncludeVtbl* lpVtbl;
    ID3DXIncludeMin* inner;
    std::vector<IncludeDep>* deps;

    PR_HOOK_ALIGN static HRESULT __stdcall vOpen(void* self, int includeType, const char* pFileName,
                                   const void* pParentData, const void** ppData, UINT* pBytes) {
        auto* t = static_cast<TrackingInclude*>(self);
        if (!t || !t->inner || !t->inner->lpVtbl || !t->inner->lpVtbl->Open) return E_FAIL;
        HRESULT hr = t->inner->lpVtbl->Open(t->inner, includeType, pFileName, pParentData, ppData, pBytes);
        if (SUCCEEDED(hr) && pFileName && ppData && *ppData && pBytes && *pBytes > 0) {
            uint64_t h = fnv1a64(*ppData, *pBytes);
            const std::string_view nameView(pFileName);
            if (t->deps) {
                bool found = false;
                for (const auto& d : *t->deps) {
                    if (d.includeType == includeType && d.name == nameView) {
                        found = true;
                        break;
                    }
                }
                if (!found && t->deps->size() < 64u) {
                    t->deps->push_back(IncludeDep{includeType, std::string(nameView), h});
                }
            }
            fxCacheSetSessionIncHash(includeType, nameView, true, h);
        }
        return hr;
    }

    PR_HOOK_ALIGN static HRESULT __stdcall vClose(void* self, const void* pData) {
        auto* t = static_cast<TrackingInclude*>(self);
        if (!t || !t->inner || !t->inner->lpVtbl || !t->inner->lpVtbl->Close) return E_FAIL;
        return t->inner->lpVtbl->Close(t->inner, pData);
    }
};

ID3DXIncludeVtbl g_trackingIncludeVtbl = {
    &TrackingInclude::vOpen,
    &TrackingInclude::vClose,
};

bool verifyIncludeDeps(void* pInclude, const std::vector<IncludeDep>& deps) {
    if (deps.empty()) return true;
    auto* inc = reinterpret_cast<ID3DXIncludeMin*>(pInclude);
    if (!inc || !inc->lpVtbl || !inc->lpVtbl->Open || !inc->lpVtbl->Close) return false;

    for (const auto& dep : deps) {
        bool knownOk = false;
        uint64_t knownHash = 0;

        const bool known = fxCacheGetSessionIncHash(dep.includeType, dep.name, knownOk, knownHash);

        if (!known) {
            const void* data = nullptr;
            UINT bytes = 0;
            HRESULT hr = inc->lpVtbl->Open(inc, dep.includeType, dep.name.c_str(), nullptr, &data, &bytes);
            if (SUCCEEDED(hr) && data && bytes > 0) {
                knownOk = true;
                knownHash = fnv1a64(data, bytes);
                inc->lpVtbl->Close(inc, data);
            } else {
                knownOk = false;
                knownHash = 0;
            }
            fxCacheSetSessionIncHash(dep.includeType, dep.name, knownOk, knownHash);
        }

        if (!knownOk || knownHash != dep.contentHash) return false;
    }
    return true;
}

// Site 10A: Deferred ID3DXEffectCompiler shim for DiceEffect::compile (RendDX9+0x01B2A1).
// Defers real D3DXCreateEffectCompiler until CompileEffect(), checking binary FX cache first!
struct RecordedParam {
    std::string name;
    bool hasLiteral = false;
    BOOL literalVal = FALSE;
    bool hasInt = false;
    int intVal = 0;
};

struct DeferredEffectCompilerShim {
    void** lpVtbl;
    std::atomic<LONG> refCount;
    std::vector<uint8_t> srcData;
    std::vector<std::pair<std::string, std::string>> defines;
    void* pInclude;
    DWORD createFlags;
    std::vector<RecordedParam> params;

    static void logUnimplSlot(int arity, const char* retKind) noexcept {
        static std::atomic<uint32_t> sLogCount{0u};
        const uint32_t n = sLogCount.fetch_add(1u, std::memory_order_relaxed);
        LoadOptLogFn fn = g_l10LogFn ? g_l10LogFn : g_loadLogFn;
        if (fn && n < 16u) {
            fn("WARN L10a DeferredEffectCompilerShim: unimplemented slot called (arity=%d ret=%s)",
               arity, retKind);
        }
    }

    PR_HOOK_ALIGN static HRESULT __stdcall vStubNotImpl0(void*) {
        logUnimplSlot(0, "E_NOTIMPL");
        return E_NOTIMPL;
    }
    PR_HOOK_ALIGN static HRESULT __stdcall vStubNotImpl1(void*, void*) {
        logUnimplSlot(1, "E_NOTIMPL");
        return E_NOTIMPL;
    }
    PR_HOOK_ALIGN static HRESULT __stdcall vStubNotImpl2(void*, void*, void*) {
        logUnimplSlot(2, "E_NOTIMPL");
        return E_NOTIMPL;
    }
    PR_HOOK_ALIGN static HRESULT __stdcall vStubNotImpl3(void*, void*, void*, void*) {
        logUnimplSlot(3, "E_NOTIMPL");
        return E_NOTIMPL;
    }
    PR_HOOK_ALIGN static HRESULT __stdcall vStubNotImpl4(void*, void*, void*, void*, void*) {
        logUnimplSlot(4, "E_NOTIMPL");
        return E_NOTIMPL;
    }
    PR_HOOK_ALIGN static HRESULT __stdcall vStubNotImpl5(void*, void*, void*, void*, void*, void*) {
        logUnimplSlot(5, "E_NOTIMPL");
        return E_NOTIMPL;
    }
    PR_HOOK_ALIGN static HRESULT __stdcall vStubNotImpl6(void*, void*, void*, void*, void*, void*, void*) {
        logUnimplSlot(6, "E_NOTIMPL");
        return E_NOTIMPL;
    }
    PR_HOOK_ALIGN static const char* __stdcall vStubNull1(void*, void*) {
        logUnimplSlot(1, "NULL");
        return nullptr;
    }
    PR_HOOK_ALIGN static const char* __stdcall vStubNull2(void*, void*, void*) {
        logUnimplSlot(2, "NULL");
        return nullptr;
    }

    PR_HOOK_ALIGN static HRESULT __stdcall vQueryInterface(void* self, const void*, void** ppv) {
        if (!ppv) return E_POINTER;
        *ppv = self;
        vAddRef(self);
        return S_OK;
    }

    PR_HOOK_ALIGN static ULONG __stdcall vAddRef(void* self) {
        auto* s = static_cast<DeferredEffectCompilerShim*>(self);
        return static_cast<ULONG>(s->refCount.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    PR_HOOK_ALIGN static ULONG __stdcall vRelease(void* self) {
        auto* s = static_cast<DeferredEffectCompilerShim*>(self);
        LONG r = s->refCount.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (r <= 0) {
            delete s;
            return 0;
        }
        return static_cast<ULONG>(r);
    }

    // Slot 9 (+0x24): GetParameterByName(D3DXHANDLE hParameter, LPCSTR pName)
    PR_HOOK_ALIGN static const char* __stdcall vGetParameterByName(void* self, const char* /*hParent*/, const char* pName) {
        auto* s = static_cast<DeferredEffectCompilerShim*>(self);
        if (!pName) return nullptr;
        for (size_t i = 0; i < s->params.size(); ++i) {
            if (s->params[i].name == pName) {
                return reinterpret_cast<const char*>(static_cast<uintptr_t>(i + 1u));
            }
        }
        s->params.push_back(RecordedParam{std::string(pName), false, FALSE, false, 0});
        return reinterpret_cast<const char*>(static_cast<uintptr_t>(s->params.size()));
    }

    // Slot 26 (+0x68): SetInt(D3DXHANDLE hParameter, INT n)
    PR_HOOK_ALIGN static HRESULT __stdcall vSetInt(void* self, const char* hParam, int n) {
        auto* s = static_cast<DeferredEffectCompilerShim*>(self);
        uintptr_t idx = reinterpret_cast<uintptr_t>(hParam);
        if (idx == 0 || idx > s->params.size()) return S_OK;
        s->params[idx - 1u].hasInt = true;
        s->params[idx - 1u].intVal = n;
        return S_OK;
    }

    // Slot 57 (+0xE4): SetLiteral(D3DXHANDLE hParameter, BOOL Literal)
    PR_HOOK_ALIGN static HRESULT __stdcall vSetLiteral(void* self, const char* hParam, BOOL literal) {
        auto* s = static_cast<DeferredEffectCompilerShim*>(self);
        uintptr_t idx = reinterpret_cast<uintptr_t>(hParam);
        if (idx == 0 || idx > s->params.size()) return S_OK;
        s->params[idx - 1u].hasLiteral = true;
        s->params[idx - 1u].literalVal = literal;
        return S_OK;
    }

    // Slot 59 (+0xEC): CompileEffect(DWORD Flags, LPD3DXBUFFER* ppEffect, LPD3DXBUFFER* ppErrorMsgs)
    PR_HOOK_ALIGN static HRESULT __stdcall vCompileEffect(void* self, DWORD compileFlags, void** ppEffect, void** ppErrorMsgs) {
        auto* s = static_cast<DeferredEffectCompilerShim*>(self);
        if (ppEffect) *ppEffect = nullptr;
        if (ppErrorMsgs) *ppErrorMsgs = nullptr;

        const int64_t t0 = qpcNow();
        StreamHash128 sh;
        sh.updateU32(0x44494345u); // 'DICE'
        sh.updateU32(static_cast<uint32_t>(s->srcData.size()));
        if (!s->srcData.empty()) sh.update(s->srcData.data(), s->srcData.size());
        sh.updateU32(static_cast<uint32_t>(s->defines.size()));
        for (const auto& def : s->defines) {
            sh.updateStr(def.first.c_str());
            sh.updateStr(def.second.c_str());
        }
        sh.updateU32(s->createFlags);
        sh.updateU32(compileFlags);
        sh.updateU32(static_cast<uint32_t>(s->params.size()));
        for (const auto& p : s->params) {
            sh.updateStr(p.name.c_str());
            sh.updateU32(p.hasLiteral ? 1u : 0u);
            sh.updateU32(static_cast<uint32_t>(p.literalVal));
            sh.updateU32(p.hasInt ? 1u : 0u);
            sh.updateU32(static_cast<uint32_t>(p.intVal));
        }
        Hash128 key = sh.finish();

        // Check binary FX cache first (shared_ptr keeps immutable entry alive if overwritten)
        std::shared_ptr<const FxCacheEntry> cachedEntry = fxCacheLookup(key);

        bool staleHit = false;
        if (cachedEntry) {
            if (verifyIncludeDeps(s->pInclude, cachedEntry->deps)) {
                if (g_fnD3DXCreateBuffer && ppEffect) {
                    void* bufObj = nullptr;
                    if (SUCCEEDED(g_fnD3DXCreateBuffer(static_cast<DWORD>(cachedEntry->blob.size()), &bufObj)) && bufObj) {
                        auto* b = reinterpret_cast<ID3DXBufferMin*>(bufObj);
                        void* ptr = b->lpVtbl->GetBufferPointer(b);
                        if (ptr) {
                            std::memcpy(ptr, cachedEntry->blob.data(), cachedEntry->blob.size());
                            *ppEffect = bufObj;
                            g_l10DiceHits.fetch_add(1, std::memory_order_relaxed);
                            g_l10HitTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
                            return S_OK;
                        }
                        b->lpVtbl->Release(b);
                    }
                }
            } else {
                staleHit = true;
            }
        }

        // Cache miss: compile via real D3DXCreateEffectCompiler with TrackingInclude
        std::vector<D3DXMacro> macros;
        const D3DXMacro* macroPtr = nullptr;
        if (!s->defines.empty()) {
            macros.reserve(s->defines.size() + 1);
            for (const auto& d : s->defines) {
                macros.push_back(D3DXMacro{d.first.c_str(), d.second.c_str()});
            }
            macros.push_back(D3DXMacro{nullptr, nullptr});
            macroPtr = macros.data();
        }

        std::vector<IncludeDep> deps;
        TrackingInclude tracker{&g_trackingIncludeVtbl, reinterpret_cast<ID3DXIncludeMin*>(s->pInclude), &deps};
        void* includeArg = s->pInclude ? static_cast<void*>(&tracker) : nullptr;
        void* realComp = nullptr;
        HRESULT hr = g_origD3DXCreateEffectCompiler(
            s->srcData.data(), static_cast<UINT>(s->srcData.size()),
            macroPtr, includeArg, s->createFlags, &realComp, ppErrorMsgs);
        if (FAILED(hr) || !realComp) {
            g_l10Fallbacks.fetch_add(1, std::memory_order_relaxed);
            return hr;
        }

        void** compVt = *reinterpret_cast<void***>(realComp);
        auto fnGetParam = reinterpret_cast<FnCompGetParamByName>(compVt[0x24 / 4]);
        auto fnSetInt = reinterpret_cast<FnCompSetInt>(compVt[0x68 / 4]);
        auto fnSetLit = reinterpret_cast<FnCompSetLiteral>(compVt[0xE4 / 4]);
        auto fnCompile = reinterpret_cast<FnCompCompileEffect>(compVt[0xEC / 4]);
        auto fnRelease = reinterpret_cast<FnIUnknownRelease>(compVt[0x08 / 4]);

        for (const auto& p : s->params) {
            const char* h = fnGetParam(realComp, nullptr, p.name.c_str());
            if (p.hasLiteral) fnSetLit(realComp, h, p.literalVal);
            if (p.hasInt) fnSetInt(realComp, h, p.intVal);
        }

        hr = fnCompile(realComp, compileFlags, ppEffect, ppErrorMsgs);
        fnRelease(realComp);

        if (SUCCEEDED(hr) && ppEffect && *ppEffect) {
            auto* b = reinterpret_cast<ID3DXBufferMin*>(*ppEffect);
            void* ptr = b->lpVtbl->GetBufferPointer(b);
            DWORD sz = b->lpVtbl->GetBufferSize(b);
            if (ptr && sz >= 8u && sz <= 16u * 1024u * 1024u) {
                fxCacheStore(key, std::move(deps), ptr, sz, staleHit);
            }
        }
        g_l10DiceMisses.fetch_add(1, std::memory_order_relaxed);
        g_l10MissTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
        return hr;
    }

    static void* sVtable[64];
    static INIT_ONCE sVtableOnce;

    PR_HOOK_ALIGN static BOOL CALLBACK initVtableOnce(PINIT_ONCE, PVOID, PVOID*) {
        // Default unmapped trailing slots (61..63) to 0-arg stub.
        for (int i = 0; i < 64; ++i) {
            sVtable[i] = reinterpret_cast<void*>(&vStubNotImpl0);
        }
        // ID3DXBaseEffect / ID3DXEffectCompiler exact x86-32 __stdcall slot arities (excluding `this`),
        // verified against mingw-w64 d3dx9effect.h.
        // 0..2: IUnknown
        sVtable[0]  = reinterpret_cast<void*>(&vQueryInterface);
        sVtable[1]  = reinterpret_cast<void*>(&vAddRef);
        sVtable[2]  = reinterpret_cast<void*>(&vRelease);
        // 3..7: Get*Desc
        sVtable[3]  = reinterpret_cast<void*>(&vStubNotImpl1); // GetDesc(desc)
        sVtable[4]  = reinterpret_cast<void*>(&vStubNotImpl2); // GetParameterDesc(param, desc)
        sVtable[5]  = reinterpret_cast<void*>(&vStubNotImpl2); // GetTechniqueDesc(tech, desc)
        sVtable[6]  = reinterpret_cast<void*>(&vStubNotImpl2); // GetPassDesc(pass, desc)
        sVtable[7]  = reinterpret_cast<void*>(&vStubNotImpl2); // GetFunctionDesc(shader, desc)
        // 8..19: Get* handle lookups (return nullptr on miss, never E_NOTIMPL)
        sVtable[8]  = reinterpret_cast<void*>(&vStubNull2);    // GetParameter(param, index)
        sVtable[9]  = reinterpret_cast<void*>(&vGetParameterByName); // GetParameterByName(param, name)
        sVtable[10] = reinterpret_cast<void*>(&vStubNull2);    // GetParameterBySemantic(param, semantic)
        sVtable[11] = reinterpret_cast<void*>(&vStubNull2);    // GetParameterElement(param, index)
        sVtable[12] = reinterpret_cast<void*>(&vStubNull1);    // GetTechnique(index)
        sVtable[13] = reinterpret_cast<void*>(&vStubNull1);    // GetTechniqueByName(name)
        sVtable[14] = reinterpret_cast<void*>(&vStubNull2);    // GetPass(tech, index)
        sVtable[15] = reinterpret_cast<void*>(&vStubNull2);    // GetPassByName(tech, name)
        sVtable[16] = reinterpret_cast<void*>(&vStubNull1);    // GetFunction(index)
        sVtable[17] = reinterpret_cast<void*>(&vStubNull1);    // GetFunctionByName(name)
        sVtable[18] = reinterpret_cast<void*>(&vStubNull2);    // GetAnnotation(obj, index)
        sVtable[19] = reinterpret_cast<void*>(&vStubNull2);    // GetAnnotationByName(obj, name)
        // 20..56: Set/Get parameter accessors
        sVtable[20] = reinterpret_cast<void*>(&vStubNotImpl3); // SetValue(param, data, bytes)
        sVtable[21] = reinterpret_cast<void*>(&vStubNotImpl3); // GetValue(param, data, bytes)
        sVtable[22] = reinterpret_cast<void*>(&vStubNotImpl2); // SetBool(param, b)
        sVtable[23] = reinterpret_cast<void*>(&vStubNotImpl2); // GetBool(param, b)
        sVtable[24] = reinterpret_cast<void*>(&vStubNotImpl3); // SetBoolArray(param, b, count)
        sVtable[25] = reinterpret_cast<void*>(&vStubNotImpl3); // GetBoolArray(param, b, count)
        sVtable[26] = reinterpret_cast<void*>(&vSetInt);       // SetInt(param, n)
        sVtable[27] = reinterpret_cast<void*>(&vStubNotImpl2); // GetInt(param, n)
        sVtable[28] = reinterpret_cast<void*>(&vStubNotImpl3); // SetIntArray(param, n, count)
        sVtable[29] = reinterpret_cast<void*>(&vStubNotImpl3); // GetIntArray(param, n, count)
        sVtable[30] = reinterpret_cast<void*>(&vStubNotImpl2); // SetFloat(param, f)
        sVtable[31] = reinterpret_cast<void*>(&vStubNotImpl2); // GetFloat(param, f)
        sVtable[32] = reinterpret_cast<void*>(&vStubNotImpl3); // SetFloatArray(param, f, count)
        sVtable[33] = reinterpret_cast<void*>(&vStubNotImpl3); // GetFloatArray(param, f, count)
        sVtable[34] = reinterpret_cast<void*>(&vStubNotImpl2); // SetVector(param, vec)
        sVtable[35] = reinterpret_cast<void*>(&vStubNotImpl2); // GetVector(param, vec)
        sVtable[36] = reinterpret_cast<void*>(&vStubNotImpl3); // SetVectorArray(param, vec, count)
        sVtable[37] = reinterpret_cast<void*>(&vStubNotImpl3); // GetVectorArray(param, vec, count)
        sVtable[38] = reinterpret_cast<void*>(&vStubNotImpl2); // SetMatrix(param, mat)
        sVtable[39] = reinterpret_cast<void*>(&vStubNotImpl2); // GetMatrix(param, mat)
        sVtable[40] = reinterpret_cast<void*>(&vStubNotImpl3); // SetMatrixArray(param, mat, count)
        sVtable[41] = reinterpret_cast<void*>(&vStubNotImpl3); // GetMatrixArray(param, mat, count)
        sVtable[42] = reinterpret_cast<void*>(&vStubNotImpl3); // SetMatrixPointerArray(param, mat, count)
        sVtable[43] = reinterpret_cast<void*>(&vStubNotImpl3); // GetMatrixPointerArray(param, mat, count)
        sVtable[44] = reinterpret_cast<void*>(&vStubNotImpl2); // SetMatrixTranspose(param, mat)
        sVtable[45] = reinterpret_cast<void*>(&vStubNotImpl2); // GetMatrixTranspose(param, mat)
        sVtable[46] = reinterpret_cast<void*>(&vStubNotImpl3); // SetMatrixTransposeArray(param, mat, count)
        sVtable[47] = reinterpret_cast<void*>(&vStubNotImpl3); // GetMatrixTransposeArray(param, mat, count)
        sVtable[48] = reinterpret_cast<void*>(&vStubNotImpl3); // SetMatrixTransposePointerArray(param, mat, count)
        sVtable[49] = reinterpret_cast<void*>(&vStubNotImpl3); // GetMatrixTransposePointerArray(param, mat, count)
        sVtable[50] = reinterpret_cast<void*>(&vStubNotImpl2); // SetString(param, str)
        sVtable[51] = reinterpret_cast<void*>(&vStubNotImpl2); // GetString(param, str)
        sVtable[52] = reinterpret_cast<void*>(&vStubNotImpl2); // SetTexture(param, tex)
        sVtable[53] = reinterpret_cast<void*>(&vStubNotImpl2); // GetTexture(param, tex)
        sVtable[54] = reinterpret_cast<void*>(&vStubNotImpl2); // GetPixelShader(param, shader)
        sVtable[55] = reinterpret_cast<void*>(&vStubNotImpl2); // GetVertexShader(param, shader)
        sVtable[56] = reinterpret_cast<void*>(&vStubNotImpl3); // SetArrayRange(param, start, end)
        // 57..60: ID3DXEffectCompiler
        sVtable[57] = reinterpret_cast<void*>(&vSetLiteral);   // SetLiteral(param, literal)
        sVtable[58] = reinterpret_cast<void*>(&vStubNotImpl2); // GetLiteral(param, literal)
        sVtable[59] = reinterpret_cast<void*>(&vCompileEffect);// CompileEffect(flags, effect, err)
        sVtable[60] = reinterpret_cast<void*>(&vStubNotImpl6); // CompileShader(fn, target, flags, sh, err, ct)
        return TRUE;
    }

    static void** getVtable() {
        InitOnceExecuteOnce(&sVtableOnce, &initVtableOnce, nullptr, nullptr);
        return sVtable;
    }
};

void* DeferredEffectCompilerShim::sVtable[64] = {};
INIT_ONCE DeferredEffectCompilerShim::sVtableOnce = INIT_ONCE_STATIC_INIT;

PR_HOOK_ALIGN HRESULT __stdcall hookDiceCreateEffectCompiler(
    const void* pSrcData, UINT SrcDataLen,
    const D3DXMacro* pDefines, void* pInclude, DWORD Flags,
    void** ppEffectCompiler, void** ppParseErrors) {
    if (!pSrcData || SrcDataLen == 0 || !ppEffectCompiler || !g_fnD3DXCreateBuffer) {
        return g_origD3DXCreateEffectCompiler(
            pSrcData, SrcDataLen, pDefines, pInclude, Flags, ppEffectCompiler, ppParseErrors);
    }
    if (ppParseErrors) *ppParseErrors = nullptr;
    auto* shim = new DeferredEffectCompilerShim();
    shim->lpVtbl = DeferredEffectCompilerShim::getVtable();
    shim->refCount.store(1, std::memory_order_relaxed);
    shim->srcData.assign(static_cast<const uint8_t*>(pSrcData),
                         static_cast<const uint8_t*>(pSrcData) + SrcDataLen);
    if (pDefines) {
        for (uint32_t i = 0; i < 256u && isReadable(&pDefines[i], sizeof(D3DXMacro)) && pDefines[i].Name; ++i) {
            shim->defines.emplace_back(
                std::string(pDefines[i].Name),
                pDefines[i].Definition ? std::string(pDefines[i].Definition) : std::string());
        }
    }
    shim->pInclude = pInclude;
    shim->createFlags = Flags;
    *ppEffectCompiler = shim;
    return S_OK;
}

std::atomic<uint32_t> g_l10DiagLogs{0};

// Site 10B: Cached ShaderManager::loadEffectFromFile -> D3DXCreateEffect (RendDX9+0x01E459).
PR_HOOK_ALIGN HRESULT __stdcall hookShaderMgrCreateEffect(
    void* pDevice, const void* pSrcData, UINT SrcDataLen,
    const D3DXMacro* pDefines, void* pInclude, DWORD Flags,
    void* pPool, void** ppEffect, void** ppCompilationErrors) {
    if (!pDevice || !pSrcData || SrcDataLen == 0 || !ppEffect) {
        return g_origD3DXCreateEffect(
            pDevice, pSrcData, SrcDataLen, pDefines, pInclude, Flags, pPool, ppEffect, ppCompilationErrors);
    }

    // Already a binary FX blob? (D3DX9 binary effect magic starts with 0xFEFF0901)
    if (SrcDataLen >= 4) {
        uint32_t sig = 0;
        std::memcpy(&sig, pSrcData, 4);
        if (sig == 0xFEFF0901u) {
            return g_origD3DXCreateEffect(
                pDevice, pSrcData, SrcDataLen, pDefines, pInclude, Flags, pPool, ppEffect, ppCompilationErrors);
        }
    }

    const int64_t t0 = qpcNow();
    StreamHash128 sh;
    sh.updateU32(0x534D4752u); // 'SMGR'
    sh.updateU32(SrcDataLen);
    sh.update(pSrcData, SrcDataLen);
    hashDefines(sh, pDefines);
    sh.updateU32(Flags);
    Hash128 key = sh.finish();

    // shared_ptr keeps immutable entry alive across concurrent stale overwrites
    std::shared_ptr<const FxCacheEntry> cachedEntry = fxCacheLookup(key);

    bool staleHit = false;
    if (cachedEntry) {
        if (verifyIncludeDeps(pInclude, cachedEntry->deps)) {
            HRESULT hr = g_origD3DXCreateEffect(
                pDevice, cachedEntry->blob.data(), static_cast<UINT>(cachedEntry->blob.size()),
                nullptr, nullptr, Flags, pPool, ppEffect, ppCompilationErrors);
            if (SUCCEEDED(hr) && *ppEffect) {
                g_l10MgrHits.fetch_add(1, std::memory_order_relaxed);
                g_l10HitTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
                return hr;
            }
            staleHit = true;
        } else {
            staleHit = true;
        }
    }

    // Cache miss: compile via D3DXCreateEffectCompiler + TrackingInclude so we get the binary blob
    if (g_origD3DXCreateEffectCompiler) {
        std::vector<IncludeDep> deps;
        TrackingInclude tracker{&g_trackingIncludeVtbl, reinterpret_cast<ID3DXIncludeMin*>(pInclude), &deps};
        void* includeArg = pInclude ? static_cast<void*>(&tracker) : nullptr;
        void* compiler = nullptr;
        void* compErr = nullptr;
        HRESULT hrC = g_origD3DXCreateEffectCompiler(
            pSrcData, SrcDataLen, pDefines, includeArg, Flags, &compiler, &compErr);
        if (FAILED(hrC) && g_l10LogFn && g_l10DiagLogs.fetch_add(1) < 5) {
            const char* em = (compErr && reinterpret_cast<ID3DXBufferMin*>(compErr)->lpVtbl->GetBufferPointer(compErr))
                ? static_cast<const char*>(reinterpret_cast<ID3DXBufferMin*>(compErr)->lpVtbl->GetBufferPointer(compErr))
                : "";
            g_l10LogFn("L10b diag: CreateEffectCompiler failed hr=0x%08X flags=0x%08X len=%u inc=%p err=%.120s",
                       static_cast<unsigned>(hrC), static_cast<unsigned>(Flags),
                       static_cast<unsigned>(SrcDataLen), pInclude, em);
        }
        if (compErr) {
            reinterpret_cast<ID3DXBufferMin*>(compErr)->lpVtbl->Release(compErr);
            compErr = nullptr;
        }
        if (SUCCEEDED(hrC) && compiler) {
            void** compVt = *reinterpret_cast<void***>(compiler);
            auto fnCompile = reinterpret_cast<FnCompCompileEffect>(compVt[0xEC / 4]);
            auto fnRelease = reinterpret_cast<FnIUnknownRelease>(compVt[0x08 / 4]);
            void* compiledBuf = nullptr;
            // Strip D3DXFX_NOT_CLONEABLE (0x800) and D3DXFX_LARGEADDRESSAWARE (0x20000)
            // which D3DXCreateEffect accepts but ID3DXEffectCompiler::CompileEffect rejects (X3116).
            const DWORD compileFlags = Flags & ~0x00020800u;
            HRESULT hrB = fnCompile(compiler, compileFlags, &compiledBuf, &compErr);
            if (FAILED(hrB) && g_l10LogFn && g_l10DiagLogs.fetch_add(1) < 5) {
                const char* em = (compErr && reinterpret_cast<ID3DXBufferMin*>(compErr)->lpVtbl->GetBufferPointer(compErr))
                    ? static_cast<const char*>(reinterpret_cast<ID3DXBufferMin*>(compErr)->lpVtbl->GetBufferPointer(compErr))
                    : "";
                g_l10LogFn("L10b diag: CompileEffect failed hr=0x%08X flags=0x%08X err=%.120s",
                           static_cast<unsigned>(hrB), static_cast<unsigned>(Flags), em);
            }
            fnRelease(compiler);
            if (compErr) {
                reinterpret_cast<ID3DXBufferMin*>(compErr)->lpVtbl->Release(compErr);
                compErr = nullptr;
            }
            if (SUCCEEDED(hrB) && compiledBuf) {
                auto* b = reinterpret_cast<ID3DXBufferMin*>(compiledBuf);
                void* ptr = b->lpVtbl->GetBufferPointer(b);
                DWORD sz = b->lpVtbl->GetBufferSize(b);
                if (ptr && sz >= 8u && sz <= 16u * 1024u * 1024u) {
                    HRESULT hrE = g_origD3DXCreateEffect(
                        pDevice, ptr, sz, nullptr, nullptr, Flags, pPool, ppEffect, ppCompilationErrors);
                    if (FAILED(hrE) && g_l10LogFn && g_l10DiagLogs.fetch_add(1) < 5) {
                        g_l10LogFn("L10b diag: CreateEffect(blob) failed hr=0x%08X sz=%u flags=0x%08X",
                                   static_cast<unsigned>(hrE), static_cast<unsigned>(sz), static_cast<unsigned>(Flags));
                    }
                    if (SUCCEEDED(hrE) && *ppEffect) {
                        fxCacheStore(key, std::move(deps), ptr, sz, staleHit);
                        b->lpVtbl->Release(b);
                        g_l10MgrMisses.fetch_add(1, std::memory_order_relaxed);
                        g_l10MissTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
                        return hrE;
                    }
                }
                b->lpVtbl->Release(b);
            }
        }
    }

    // Fallback to unmodified D3DXCreateEffect
    g_l10Fallbacks.fetch_add(1, std::memory_order_relaxed);
    HRESULT hr = g_origD3DXCreateEffect(
        pDevice, pSrcData, SrcDataLen, pDefines, pInclude, Flags, pPool, ppEffect, ppCompilationErrors);
    g_l10MissTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
    return hr;
}

bool installShaderFxCache(uintptr_t rendBase, const char* fallbackDir, LoadOptLogFn logFn) {
    g_l10LogFn = logFn;
    fxCacheInit(fallbackDir, logFn);

    g_fnD3DXCreateBuffer = reinterpret_cast<FnD3DXCreateBuffer>(
        rendBase + proffsets::renddx9::kThunk_D3DXCreateBuffer);
    g_origD3DXCreateEffectCompiler = reinterpret_cast<FnD3DXCreateEffectCompiler>(
        rendBase + proffsets::renddx9::kThunk_D3DXCreateEffectCompiler);
    g_origD3DXCreateEffect = reinterpret_cast<FnD3DXCreateEffect>(
        rendBase + proffsets::renddx9::kThunk_D3DXCreateEffect);

    // Site 10A: DiceEffect::compile -> D3DXCreateEffectCompiler
    uint8_t* site10a = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kCallSite_DiceEffect_CreateComp);
    const uintptr_t exp10a = rendBase + proffsets::renddx9::kThunk_D3DXCreateEffectCompiler;
    void* orig10a = nullptr;
    if (patchRel32Call(site10a, exp10a, reinterpret_cast<const void*>(&hookDiceCreateEffectCompiler),
                       &orig10a, logFn, "L10a dice_fx_cache")) {
        g_origD3DXCreateEffectCompiler = reinterpret_cast<FnD3DXCreateEffectCompiler>(orig10a);
        g_l10aApplied = true;
    }

    // Site 10B: ShaderManager::loadEffectFromFile -> D3DXCreateEffect
    uint8_t* site10b = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kCallSite_ShaderMgr_CreateEffect);
    const uintptr_t exp10b = rendBase + proffsets::renddx9::kThunk_D3DXCreateEffect;
    void* orig10b = nullptr;
    if (patchRel32Call(site10b, exp10b, reinterpret_cast<const void*>(&hookShaderMgrCreateEffect),
                       &orig10b, logFn, "L10b shadermgr_fx_cache")) {
        g_origD3DXCreateEffect = reinterpret_cast<FnD3DXCreateEffect>(orig10b);
        g_l10bApplied = true;
    }

    if (logFn) {
        logFn("L10 shader_fx_cache installed: dice=%d shadermgr=%d d3dx_ts=0x%08X path=%s",
              g_l10aApplied ? 1 : 0, g_l10bApplied ? 1 : 0,
              static_cast<unsigned>(fxCacheGetD3dxTimestamp()), fxCacheGetPath());
    }
    return g_l10aApplied || g_l10bApplied;
}

// ---------------------------------------------------------------------------
// L11: Fast Swiff/UI texture load (RendDX9+0x1BA720).
// Replaces non-Ex D3DXCreateTextureFromFileInMemory (which runs x87 RGBA32F
// D3DX_FILTER_TRIANGLE | D3DX_FILTER_DITHER + 11 CPU mip levels on 2D UI images)
// with D3DXCreateTextureFromFileInMemoryEx using MipLevels=1 (or D3DX_FROM_FILE
// for DDS with pre-baked mips) and D3DX_FILTER_LINEAR / D3DX_FILTER_NONE.
// ---------------------------------------------------------------------------
struct D3DXImageInfo {
    UINT Width;
    UINT Height;
    UINT Depth;
    UINT MipLevels;
    UINT Format;
    UINT ResourceType;
    UINT ImageFileFormat; // D3DXIFF_DDS == 4
};

using FnD3DXCreateTexFromMem = HRESULT(__stdcall*)(
    void* pDevice, const void* pSrcData, UINT SrcDataSize, void** ppTexture);

using FnD3DXCreateTexFromMemEx = HRESULT(__stdcall*)(
    void* pDevice, const void* pSrcData, UINT SrcDataSize,
    UINT Width, UINT Height, UINT MipLevels, DWORD Usage,
    UINT Format, UINT Pool, DWORD Filter, DWORD MipFilter,
    DWORD ColorKey, D3DXImageInfo* pSrcInfo, void* pPalette, void** ppTexture);

FnD3DXCreateTexFromMem g_origSwiffCreateTexFromMem = nullptr;
FnD3DXCreateTexFromMemEx g_fnCreateTexFromMemEx = nullptr;

std::atomic<uint32_t> g_l11FastCalls{0};
std::atomic<uint32_t> g_l11Fallbacks{0};
std::atomic<int64_t>  g_l11Ticks{0};

PR_HOOK_ALIGN HRESULT __stdcall hookSwiffCreateTexFromMem(
    void* pDevice, const void* pSrcData, UINT SrcDataSize, void** ppTexture) {
    const int64_t t0 = qpcNow();
    if (g_fnCreateTexFromMemEx && pDevice && pSrcData && SrcDataSize > 0 && ppTexture) {
        // Verified d3dx9.h constants:
        constexpr UINT kD3DXDefault        = 0xFFFFFFFFu; // (UINT)-1
        constexpr UINT kD3DXDefaultNonPow2 = 0xFFFFFFFEu; // (UINT)-2
        constexpr UINT kD3DXFromFile       = 0xFFFFFFFDu; // (UINT)-3
        constexpr DWORD kFilterNone   = 1u;
        constexpr DWORD kFilterLinear = 3u;
        constexpr UINT kPoolManaged   = 1u;
        constexpr uint32_t kDdsdMipMapCount = 0x20000u;

        // Direct DDS header inspection (522/523 flashmenu/*.png are actually DDS).
        UINT mips = 1u;
        const auto* src = static_cast<const uint8_t*>(pSrcData);
        if (SrcDataSize >= 128u && std::memcmp(src, "DDS ", 4) == 0) {
            uint32_t dwSize = 0u;
            uint32_t dwFlags = 0u;
            uint32_t dwMipMapCount = 0u;
            std::memcpy(&dwSize, src + 4, 4);
            std::memcpy(&dwFlags, src + 8, 4);
            std::memcpy(&dwMipMapCount, src + 28, 4);
            if (dwSize == 124u && (dwFlags & kDdsdMipMapCount) != 0u && dwMipMapCount > 1u) {
                mips = kD3DXFromFile;
            }
        }

        // Fast path: preserve non-pow2 dimensions & native format (avoids DXT5->RGBA32F->pow2->DXT5).
        HRESULT hr = g_fnCreateTexFromMemEx(
            pDevice, pSrcData, SrcDataSize,
            kD3DXDefaultNonPow2, kD3DXDefaultNonPow2, mips,
            0u, 0u /* D3DFMT_UNKNOWN */, kPoolManaged,
            kFilterNone, kFilterNone,
            0u, nullptr, nullptr, ppTexture);
        if (SUCCEEDED(hr) && *ppTexture) {
            g_l11FastCalls.fetch_add(1, std::memory_order_relaxed);
            g_l11Ticks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
            return hr;
        }

        // Fallback to pow2 dimensions + linear filter if device rejects non-pow2 textures.
        hr = g_fnCreateTexFromMemEx(
            pDevice, pSrcData, SrcDataSize,
            kD3DXDefault, kD3DXDefault, mips,
            0u, 0u /* D3DFMT_UNKNOWN */, kPoolManaged,
            kFilterLinear, kFilterNone,
            0u, nullptr, nullptr, ppTexture);
        if (SUCCEEDED(hr) && *ppTexture) {
            g_l11FastCalls.fetch_add(1, std::memory_order_relaxed);
            g_l11Ticks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
            return hr;
        }
    }

    g_l11Fallbacks.fetch_add(1, std::memory_order_relaxed);
    HRESULT hr = g_origSwiffCreateTexFromMem(pDevice, pSrcData, SrcDataSize, ppTexture);
    g_l11Ticks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
    return hr;
}

bool installFastUiTexLoad(uintptr_t rendBase, LoadOptLogFn logFn) {
    HMODULE d3dxMod = GetModuleHandleA("d3dx9_43.dll");
    if (!d3dxMod) {
        if (logFn) logFn("L11 fast_ui_tex_load: d3dx9_43.dll not loaded");
        return false;
    }
    g_fnCreateTexFromMemEx = reinterpret_cast<FnD3DXCreateTexFromMemEx>(
        reinterpret_cast<void*>(GetProcAddress(d3dxMod, "D3DXCreateTextureFromFileInMemoryEx")));
    if (!g_fnCreateTexFromMemEx) {
        if (logFn) logFn("L11 fast_ui_tex_load: D3DXCreateTextureFromFileInMemoryEx export missing");
        return false;
    }

    uint8_t* site = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kCallSite_Swiff_CreateTexFromMem);
    const uintptr_t expected = rendBase + proffsets::renddx9::kThunk_D3DXCreateTexFromMem;
    void* orig = nullptr;
    if (!patchRel32Call(site, expected, reinterpret_cast<const void*>(&hookSwiffCreateTexFromMem),
                        &orig, logFn, "L11 fast_ui_tex_load")) {
        return false;
    }
    g_origSwiffCreateTexFromMem = reinterpret_cast<FnD3DXCreateTexFromMem>(orig);
    g_l11Applied = true;
    if (logFn) logFn("L11 fast_ui_tex_load installed at %p", site);
    return true;
}

// ---------------------------------------------------------------------------
// d3dx9_24.dll Large-Address-Aware (>2GB) Fix:
// Retail RendDX9.dll+0x3D410 explicitly loads Feb-2005 d3dx9_24.dll to parse
// RaShader{STM,BM,SM}.mfx (and fallback .fx compiles). Unlike d3dx9_43.dll,
// d3dx9_24.dll ignores D3DXFX_LARGEADDRESSAWARE (0x20000) and encodes every
// D3DXHANDLE as bitwise-NOT (~ptr), decoding via signed (int32_t)h <= 0.
// When an LAA 4GB PRBF2 process allocates ID3DXEffectCompiler or its parameter
// tables >= 0x80000000 (commonly during lazy SkinnedMesh::init on Spawn),
// ~ptr clears bit 31, d3dx9_24.dll mistakes handles for string names, and
// GetParameterDesc / GetString silently fail — either looping endlessly on
// uninitialized DeprecationList.Elements (OOM crash in MSVCP71.dll) or leaving
// g_skinnedMeshTechniques empty (SkinnedMeshTemplate.cpp:918 crash on Spawn).
//
// Fix: pre-reserve a small low-2GB private Win32 heap + 16 MiB VirtualAlloc
// reserve pool at DLL init (when VA < 200 MiB) and redirect d3dx9_24.dll's
// allocator IAT entries to them on first use.
// ---------------------------------------------------------------------------
using FnD3dx24CreateComp = HRESULT(__fastcall*)(
    const void* pSrcData, UINT SrcDataLen,
    const void* pDefines, void* pInclude, DWORD Flags,
    void** ppEffectCompiler, void** ppParseErrors);

using FnCrtMalloc  = void*(__cdecl*)(size_t);
using FnCrtCalloc  = void*(__cdecl*)(size_t, size_t);
using FnCrtRealloc = void*(__cdecl*)(void*, size_t);
using FnCrtFree    = void(__cdecl*)(void*);
using FnCrtStrdup  = char*(__cdecl*)(const char*);
using FnWinHeapAlloc    = LPVOID(WINAPI*)(HANDLE, DWORD, SIZE_T);
using FnWinHeapReAlloc  = LPVOID(WINAPI*)(HANDLE, DWORD, LPVOID, SIZE_T);
using FnWinHeapFree     = BOOL(WINAPI*)(HANDLE, DWORD, LPVOID);
using FnWinVirtualAlloc = LPVOID(WINAPI*)(LPVOID, SIZE_T, DWORD, DWORD);
using FnWinVirtualFree  = BOOL(WINAPI*)(LPVOID, SIZE_T, DWORD);

constexpr uintptr_t kLow2GbCeiling = 0x7FFF0000u;
constexpr SIZE_T    kD3dx24LowHeapMaxBytes = 32u * 1024u * 1024u;
constexpr size_t    kD3dx24VaSlotBytes = 64u * 1024u;
constexpr size_t    kD3dx24VaPoolSlots = 256u; // 16 MiB reserve (0 RAM at rest)
constexpr size_t    kD3dx24VaPoolBytes = kD3dx24VaPoolSlots * kD3dx24VaSlotBytes;

FnD3dx24CreateComp g_origD3dx24CreateComp = nullptr;
HANDLE             g_d3dx24LowHeap = nullptr;
uint8_t*           g_d3dx24VaPool = nullptr;
uint64_t           g_d3dx24VaBitmap[4] = {};
uint16_t           g_d3dx24VaSlotCount[kD3dx24VaPoolSlots] = {};
SRWLOCK            g_d3dx24Lock = SRWLOCK_INIT;
SRWLOCK            g_d3dx24VaLock = SRWLOCK_INIT;
std::atomic<bool>  g_d3dx24IatPatched{false};

struct D3dx24AllocTracker {
    std::unordered_map<void*, size_t> crtAllocs;
    std::unordered_set<void*>         heapAllocs;
};

// Intentionally immortal (never destroyed on process exit) so d3dx9_24.dll's
// DLL_PROCESS_DETACH can still safely invoke our IAT free/delete hooks even if
// pr_opti.dll runs static destructors first.
D3dx24AllocTracker* g_d3dx24Tracker = nullptr;

FnCrtMalloc       g_origD3dx24Malloc = nullptr;
FnCrtCalloc       g_origD3dx24Calloc = nullptr;
FnCrtRealloc      g_origD3dx24Realloc = nullptr;
FnCrtFree         g_origD3dx24Free = nullptr;
FnCrtMalloc       g_origD3dx24OpNew = nullptr;
FnCrtFree         g_origD3dx24OpDelete = nullptr;
FnCrtMalloc       g_origD3dx24OpNewArr = nullptr;
FnCrtFree         g_origD3dx24OpDeleteArr = nullptr;
FnCrtStrdup       g_origD3dx24Strdup = nullptr;
FnWinHeapAlloc    g_origD3dx24HeapAlloc = nullptr;
FnWinHeapReAlloc  g_origD3dx24HeapReAlloc = nullptr;
FnWinHeapFree     g_origD3dx24HeapFree = nullptr;
FnWinVirtualAlloc g_origD3dx24VirtualAlloc = nullptr;
FnWinVirtualFree  g_origD3dx24VirtualFree = nullptr;

std::atomic<uint32_t> g_d3dx24Calls{0};
std::atomic<uint32_t> g_d3dx24LowMallocs{0};
std::atomic<uint32_t> g_d3dx24LowHeapAllocs{0};
std::atomic<uint32_t> g_d3dx24LowVaAllocs{0};
std::atomic<uint32_t> g_d3dx24HighSeen{0};

bool isBelow2Gb(const void* p, size_t sz) noexcept {
    if (!p) return false;
    const uintptr_t addr = reinterpret_cast<uintptr_t>(p);
    return addr < kLow2GbCeiling && sz <= (kLow2GbCeiling - addr);
}

bool initD3dx24LowPools(LoadOptLogFn logFn) {
    if (!g_d3dx24Tracker) {
        g_d3dx24Tracker = new D3dx24AllocTracker();
    }
    if (!g_d3dx24LowHeap) {
        HANDLE h = HeapCreate(0, 64u * 1024u, kD3dx24LowHeapMaxBytes);
        if (h) {
            void* probe = HeapAlloc(h, 0, 64u);
            if (probe && isBelow2Gb(probe, 64u)) {
                HeapFree(h, 0, probe);
                g_d3dx24LowHeap = h;
            } else {
                if (probe) HeapFree(h, 0, probe);
                HeapDestroy(h);
                if (logFn) logFn("d3dx9_24_laa: low HeapCreate landed >= 2GB (probe=%p), skipping heap", probe);
            }
        }
    }

    if (!g_d3dx24VaPool) {
        void* vp = VirtualAlloc(nullptr, kD3dx24VaPoolBytes, MEM_RESERVE, PAGE_NOACCESS);
        if (vp && isBelow2Gb(vp, kD3dx24VaPoolBytes)) {
            g_d3dx24VaPool = static_cast<uint8_t*>(vp);
        } else if (vp) {
            VirtualFree(vp, 0, MEM_RELEASE);
            if (logFn) logFn("d3dx9_24_laa: VirtualAlloc reserve landed >= 2GB (%p)", vp);
        }
    }

    return g_d3dx24LowHeap != nullptr || g_d3dx24VaPool != nullptr;
}

void* allocD3dx24CrtLow(size_t req, DWORD heapFlags) noexcept {
    if (!g_d3dx24LowHeap || !g_d3dx24Tracker) return nullptr;
    void* p = HeapAlloc(g_d3dx24LowHeap, heapFlags, req);
    if (!p) return nullptr;
    if (!isBelow2Gb(p, req)) g_d3dx24HighSeen.fetch_add(1, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&g_d3dx24Lock);
    g_d3dx24Tracker->crtAllocs[p] = req;
    ReleaseSRWLockExclusive(&g_d3dx24Lock);
    g_d3dx24LowMallocs.fetch_add(1, std::memory_order_relaxed);
    return p;
}

bool freeD3dx24CrtLow(void* p) noexcept {
    if (!g_d3dx24LowHeap || !g_d3dx24Tracker) return false;
    bool owned = false;
    AcquireSRWLockExclusive(&g_d3dx24Lock);
    auto it = g_d3dx24Tracker->crtAllocs.find(p);
    if (it != g_d3dx24Tracker->crtAllocs.end()) {
        g_d3dx24Tracker->crtAllocs.erase(it);
        HeapFree(g_d3dx24LowHeap, 0, p);
        owned = true;
    }
    ReleaseSRWLockExclusive(&g_d3dx24Lock);
    return owned;
}

PR_HOOK_ALIGN void* __cdecl hookD3dx24Malloc(size_t sz) {
    const size_t req = (sz == 0u) ? 1u : sz;
    if (void* p = allocD3dx24CrtLow(req, 0)) return p;
    return g_origD3dx24Malloc ? g_origD3dx24Malloc(sz) : nullptr;
}

PR_HOOK_ALIGN void* __cdecl hookD3dx24Calloc(size_t n, size_t sz) {
    if (n != 0u && sz > (std::numeric_limits<size_t>::max() / n)) return nullptr;
    const size_t total = (n * sz == 0u) ? 1u : (n * sz);
    if (void* p = allocD3dx24CrtLow(total, HEAP_ZERO_MEMORY)) return p;
    return g_origD3dx24Calloc ? g_origD3dx24Calloc(n, sz) : nullptr;
}

PR_HOOK_ALIGN void __cdecl hookD3dx24Free(void* p) {
    if (!p) return;
    if (freeD3dx24CrtLow(p)) return;
    if (g_origD3dx24Free) g_origD3dx24Free(p);
}

PR_HOOK_ALIGN void* __cdecl hookD3dx24OpNew(size_t sz) {
    const size_t req = (sz == 0u) ? 1u : sz;
    if (void* p = allocD3dx24CrtLow(req, 0)) return p;
    return g_origD3dx24OpNew ? g_origD3dx24OpNew(sz) : nullptr;
}

PR_HOOK_ALIGN void __cdecl hookD3dx24OpDelete(void* p) {
    if (!p) return;
    if (freeD3dx24CrtLow(p)) return;
    if (g_origD3dx24OpDelete) g_origD3dx24OpDelete(p);
    else if (g_origD3dx24Free) g_origD3dx24Free(p);
}

PR_HOOK_ALIGN void* __cdecl hookD3dx24OpNewArr(size_t sz) {
    const size_t req = (sz == 0u) ? 1u : sz;
    if (void* p = allocD3dx24CrtLow(req, 0)) return p;
    return g_origD3dx24OpNewArr ? g_origD3dx24OpNewArr(sz) : nullptr;
}

PR_HOOK_ALIGN void __cdecl hookD3dx24OpDeleteArr(void* p) {
    if (!p) return;
    if (freeD3dx24CrtLow(p)) return;
    if (g_origD3dx24OpDeleteArr) g_origD3dx24OpDeleteArr(p);
    else if (g_origD3dx24OpDelete) g_origD3dx24OpDelete(p);
    else if (g_origD3dx24Free) g_origD3dx24Free(p);
}

PR_HOOK_ALIGN char* __cdecl hookD3dx24Strdup(const char* s) {
    if (!s) return nullptr;
    const size_t len = std::strlen(s) + 1u;
    if (char* copy = static_cast<char*>(allocD3dx24CrtLow(len, 0))) {
        std::memcpy(copy, s, len);
        return copy;
    }
    return g_origD3dx24Strdup ? g_origD3dx24Strdup(s) : nullptr;
}

PR_HOOK_ALIGN void* __cdecl hookD3dx24Realloc(void* p, size_t sz) {
    if (!p) return hookD3dx24Malloc(sz);
    if (sz == 0u) {
        hookD3dx24Free(p);
        return nullptr;
    }
    if (g_d3dx24LowHeap && g_d3dx24Tracker) {
        bool owned = false;
        void* np = nullptr;
        AcquireSRWLockExclusive(&g_d3dx24Lock);
        auto it = g_d3dx24Tracker->crtAllocs.find(p);
        if (it != g_d3dx24Tracker->crtAllocs.end()) {
            owned = true;
            const size_t oldSz = it->second;
            np = HeapReAlloc(g_d3dx24LowHeap, 0, p, sz);
            if (!np) {
                // Allocate fresh in low heap if in-place grow failed.
                np = HeapAlloc(g_d3dx24LowHeap, 0, sz);
                if (np) {
                    std::memcpy(np, p, oldSz < sz ? oldSz : sz);
                    HeapFree(g_d3dx24LowHeap, 0, p);
                }
            }
            if (np) {
                if (np != p) {
                    g_d3dx24Tracker->crtAllocs.erase(it);
                    g_d3dx24Tracker->crtAllocs[np] = sz;
                } else {
                    it->second = sz;
                }
            }
        }
        ReleaseSRWLockExclusive(&g_d3dx24Lock);
        if (owned) {
            if (np) {
                if (!isBelow2Gb(np, sz)) g_d3dx24HighSeen.fetch_add(1, std::memory_order_relaxed);
                g_d3dx24LowMallocs.fetch_add(1, std::memory_order_relaxed);
            }
            return np;
        }
    }
    return g_origD3dx24Realloc ? g_origD3dx24Realloc(p, sz) : nullptr;
}

PR_HOOK_ALIGN HANDLE WINAPI hookD3dx24GetProcessHeap() {
    return g_d3dx24LowHeap ? g_d3dx24LowHeap : GetProcessHeap();
}

PR_HOOK_ALIGN LPVOID WINAPI hookD3dx24HeapAlloc(HANDLE hHeap, DWORD dwFlags, SIZE_T dwBytes) {
    if (g_d3dx24LowHeap && g_d3dx24Tracker && hHeap == g_d3dx24LowHeap) {
        LPVOID p = HeapAlloc(g_d3dx24LowHeap, dwFlags, dwBytes);
        if (p) {
            if (!isBelow2Gb(p, dwBytes)) g_d3dx24HighSeen.fetch_add(1, std::memory_order_relaxed);
            AcquireSRWLockExclusive(&g_d3dx24Lock);
            g_d3dx24Tracker->heapAllocs.insert(p);
            ReleaseSRWLockExclusive(&g_d3dx24Lock);
            g_d3dx24LowHeapAllocs.fetch_add(1, std::memory_order_relaxed);
        }
        return p;
    }
    return g_origD3dx24HeapAlloc ? g_origD3dx24HeapAlloc(hHeap, dwFlags, dwBytes)
                                 : HeapAlloc(hHeap, dwFlags, dwBytes);
}

PR_HOOK_ALIGN LPVOID WINAPI hookD3dx24HeapReAlloc(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem, SIZE_T dwBytes) {
    if (!lpMem) {
        return hookD3dx24HeapAlloc(hHeap, dwFlags, dwBytes);
    }
    if (g_d3dx24LowHeap && g_d3dx24Tracker && hHeap == g_d3dx24LowHeap) {
        bool owned = false;
        LPVOID np = nullptr;
        AcquireSRWLockExclusive(&g_d3dx24Lock);
        auto it = g_d3dx24Tracker->heapAllocs.find(lpMem);
        if (it != g_d3dx24Tracker->heapAllocs.end()) {
            owned = true;
            // Mask off HEAP_GENERATE_EXCEPTIONS while holding g_d3dx24Lock so an SEH
            // exception cannot unwind past ReleaseSRWLockExclusive and deadlock the lock.
            np = HeapReAlloc(g_d3dx24LowHeap, dwFlags & ~HEAP_GENERATE_EXCEPTIONS, lpMem, dwBytes);
            if (np && np != lpMem) {
                g_d3dx24Tracker->heapAllocs.erase(it);
                g_d3dx24Tracker->heapAllocs.insert(np);
            }
        }
        ReleaseSRWLockExclusive(&g_d3dx24Lock);
        if (owned) {
            if (np) {
                if (!isBelow2Gb(np, dwBytes)) g_d3dx24HighSeen.fetch_add(1, std::memory_order_relaxed);
                g_d3dx24LowHeapAllocs.fetch_add(1, std::memory_order_relaxed);
            }
            return np;
        }
        // Fallback if pointer was allocated from real process heap before IAT patch.
        return g_origD3dx24HeapReAlloc ? g_origD3dx24HeapReAlloc(GetProcessHeap(), dwFlags, lpMem, dwBytes)
                                       : HeapReAlloc(GetProcessHeap(), dwFlags, lpMem, dwBytes);
    }
    return g_origD3dx24HeapReAlloc ? g_origD3dx24HeapReAlloc(hHeap, dwFlags, lpMem, dwBytes)
                                   : HeapReAlloc(hHeap, dwFlags, lpMem, dwBytes);
}

PR_HOOK_ALIGN BOOL WINAPI hookD3dx24HeapFree(HANDLE hHeap, DWORD dwFlags, LPVOID lpMem) {
    if (!lpMem) return TRUE;
    if (g_d3dx24LowHeap && g_d3dx24Tracker && hHeap == g_d3dx24LowHeap) {
        bool owned = false;
        BOOL ok = FALSE;
        AcquireSRWLockExclusive(&g_d3dx24Lock);
        auto it = g_d3dx24Tracker->heapAllocs.find(lpMem);
        if (it != g_d3dx24Tracker->heapAllocs.end()) {
            g_d3dx24Tracker->heapAllocs.erase(it);
            ok = HeapFree(g_d3dx24LowHeap, dwFlags & ~HEAP_GENERATE_EXCEPTIONS, lpMem);
            owned = true;
        }
        ReleaseSRWLockExclusive(&g_d3dx24Lock);
        if (owned) {
            return ok;
        }
        // Fallback if pointer was allocated from real process heap before IAT patch.
        return HeapFree(GetProcessHeap(), dwFlags, lpMem);
    }
    return g_origD3dx24HeapFree ? g_origD3dx24HeapFree(hHeap, dwFlags, lpMem)
                                : HeapFree(hHeap, dwFlags, lpMem);
}

bool vaBitIsSet(size_t idx) noexcept {
    return (g_d3dx24VaBitmap[idx >> 6u] & (1ULL << (idx & 63u))) != 0ULL;
}

void vaSetBits(size_t start, size_t count, bool val) noexcept {
    for (size_t i = 0u; i < count; ++i) {
        const size_t idx = start + i;
        if (val) {
            g_d3dx24VaBitmap[idx >> 6u] |= (1ULL << (idx & 63u));
        } else {
            g_d3dx24VaBitmap[idx >> 6u] &= ~(1ULL << (idx & 63u));
        }
    }
}

PR_HOOK_ALIGN LPVOID WINAPI hookD3dx24VirtualAlloc(LPVOID lpAddress, SIZE_T dwSize,
                                                   DWORD flAllocationType, DWORD flProtect) {
    if (lpAddress == nullptr && g_d3dx24VaPool != nullptr && dwSize > 0u && dwSize <= kD3dx24VaPoolBytes) {
        const size_t needSlots = (dwSize + kD3dx24VaSlotBytes - 1u) / kD3dx24VaSlotBytes;
        size_t foundStart = kD3dx24VaPoolSlots;

        AcquireSRWLockExclusive(&g_d3dx24VaLock);
        size_t run = 0u;
        for (size_t i = 0u; i < kD3dx24VaPoolSlots; ++i) {
            if (!vaBitIsSet(i)) {
                ++run;
                if (run == needSlots) {
                    foundStart = i + 1u - needSlots;
                    vaSetBits(foundStart, needSlots, true);
                    g_d3dx24VaSlotCount[foundStart] = static_cast<uint16_t>(needSlots);
                    break;
                }
            } else {
                run = 0u;
            }
        }
        ReleaseSRWLockExclusive(&g_d3dx24VaLock);

        if (foundStart < kD3dx24VaPoolSlots) {
            uint8_t* addr = g_d3dx24VaPool + foundStart * kD3dx24VaSlotBytes;
            if ((flAllocationType & MEM_COMMIT) != 0u) {
                LPVOID committed = VirtualAlloc(addr, dwSize, MEM_COMMIT, flProtect);
                if (!committed) {
                    AcquireSRWLockExclusive(&g_d3dx24VaLock);
                    vaSetBits(foundStart, needSlots, false);
                    g_d3dx24VaSlotCount[foundStart] = 0u;
                    ReleaseSRWLockExclusive(&g_d3dx24VaLock);
                    return nullptr;
                }
            }
            g_d3dx24LowVaAllocs.fetch_add(1, std::memory_order_relaxed);
            return addr;
        }
    }

    LPVOID p = g_origD3dx24VirtualAlloc
        ? g_origD3dx24VirtualAlloc(lpAddress, dwSize, flAllocationType, flProtect)
        : VirtualAlloc(lpAddress, dwSize, flAllocationType, flProtect);
    if (lpAddress == nullptr && p && !isBelow2Gb(p, dwSize)) {
        g_d3dx24HighSeen.fetch_add(1, std::memory_order_relaxed);
    }
    return p;
}

PR_HOOK_ALIGN BOOL WINAPI hookD3dx24VirtualFree(LPVOID lpAddress, SIZE_T dwSize, DWORD dwFreeType) {
    if (lpAddress != nullptr && g_d3dx24VaPool != nullptr) {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(lpAddress);
        const uintptr_t base = reinterpret_cast<uintptr_t>(g_d3dx24VaPool);
        if (addr >= base && addr < base + kD3dx24VaPoolBytes) {
            if ((dwFreeType & MEM_RELEASE) != 0u) {
                const size_t off = static_cast<size_t>(addr - base);
                if ((off & (kD3dx24VaSlotBytes - 1u)) == 0u) {
                    const size_t start = off / kD3dx24VaSlotBytes;
                    size_t count = 0u;
                    AcquireSRWLockExclusive(&g_d3dx24VaLock);
                    count = g_d3dx24VaSlotCount[start];
                    if (count > 0u && start + count <= kD3dx24VaPoolSlots) {
                        g_d3dx24VaSlotCount[start] = 0u;
                    } else {
                        count = 0u;
                    }
                    ReleaseSRWLockExclusive(&g_d3dx24VaLock);
                    if (count > 0u) {
                        // Decommit BEFORE clearing bitmap bits so a concurrent VirtualAlloc
                        // cannot reallocate and commit this range out from under MEM_DECOMMIT.
                        if (VirtualFree(lpAddress, count * kD3dx24VaSlotBytes, MEM_DECOMMIT)) {
                            AcquireSRWLockExclusive(&g_d3dx24VaLock);
                            vaSetBits(start, count, false);
                            ReleaseSRWLockExclusive(&g_d3dx24VaLock);
                        }
                        return TRUE;
                    }
                }
                return TRUE;
            }
            return VirtualFree(lpAddress, dwSize, dwFreeType);
        }
    }
    return g_origD3dx24VirtualFree
        ? g_origD3dx24VirtualFree(lpAddress, dwSize, dwFreeType)
        : VirtualFree(lpAddress, dwSize, dwFreeType);
}

bool equalsCI(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (std::tolower(static_cast<unsigned char>(*a)) !=
            std::tolower(static_cast<unsigned char>(*b))) {
            return false;
        }
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

int patchD3dx24Iat(HMODULE mod) {
    if (!mod) return 0;
    auto* base = reinterpret_cast<uint8_t*>(mod);
    if (!isReadable(base, sizeof(IMAGE_DOS_HEADER))) return 0;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 || dos->e_lfanew > 0x10000) return 0;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (!isReadable(nt, sizeof(IMAGE_NT_HEADERS32)) || nt->Signature != IMAGE_NT_SIGNATURE) return 0;

    const auto& impDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (impDir.VirtualAddress == 0u || impDir.Size < sizeof(IMAGE_IMPORT_DESCRIPTOR)) return 0;

    auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + impDir.VirtualAddress);
    int patched = 0;

    for (; isReadable(desc, sizeof(IMAGE_IMPORT_DESCRIPTOR)) && desc->Name != 0u; ++desc) {
        const char* dllName = reinterpret_cast<const char*>(base + desc->Name);
        if (!isReadable(dllName, 1u)) continue;

        const bool isKernel32 = equalsCI(dllName, "kernel32.dll");
        const bool isMsvcrt   = equalsCI(dllName, "msvcrt.dll");
        if (!isKernel32 && !isMsvcrt) continue;

        const DWORD origRva = desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk;
        if (origRva == 0u || desc->FirstThunk == 0u) continue;

        const auto* origThunk = reinterpret_cast<const IMAGE_THUNK_DATA32*>(base + origRva);
        auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA32*>(base + desc->FirstThunk);

        for (; isReadable(origThunk, sizeof(IMAGE_THUNK_DATA32)) &&
               isReadable(iatThunk, sizeof(IMAGE_THUNK_DATA32)) &&
               origThunk->u1.AddressOfData != 0u;
             ++origThunk, ++iatThunk) {
            if ((origThunk->u1.Ordinal & IMAGE_ORDINAL_FLAG32) != 0u) continue;
            const auto* ibn = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
            if (!isReadable(ibn, sizeof(IMAGE_IMPORT_BY_NAME))) continue;
            const char* fnName = reinterpret_cast<const char*>(ibn->Name);

            void* replacement = nullptr;
            void** origOut = nullptr;
            if (isMsvcrt && g_d3dx24LowHeap) {
                if (std::strcmp(fnName, "malloc") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24Malloc);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24Malloc);
                } else if (std::strcmp(fnName, "calloc") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24Calloc);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24Calloc);
                } else if (std::strcmp(fnName, "realloc") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24Realloc);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24Realloc);
                } else if (std::strcmp(fnName, "free") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24Free);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24Free);
                } else if (std::strcmp(fnName, "??2@YAPAXI@Z") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24OpNew);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24OpNew);
                } else if (std::strcmp(fnName, "??3@YAXPAX@Z") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24OpDelete);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24OpDelete);
                } else if (std::strcmp(fnName, "??_U@YAPAXI@Z") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24OpNewArr);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24OpNewArr);
                } else if (std::strcmp(fnName, "??_V@YAXPAX@Z") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24OpDeleteArr);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24OpDeleteArr);
                } else if (std::strcmp(fnName, "_strdup") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24Strdup);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24Strdup);
                }
            } else if (isKernel32) {
                if (g_d3dx24LowHeap && std::strcmp(fnName, "GetProcessHeap") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24GetProcessHeap);
                } else if (g_d3dx24LowHeap && std::strcmp(fnName, "HeapAlloc") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24HeapAlloc);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24HeapAlloc);
                } else if (g_d3dx24LowHeap && std::strcmp(fnName, "HeapReAlloc") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24HeapReAlloc);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24HeapReAlloc);
                } else if (g_d3dx24LowHeap && std::strcmp(fnName, "HeapFree") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24HeapFree);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24HeapFree);
                } else if (g_d3dx24VaPool && std::strcmp(fnName, "VirtualAlloc") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24VirtualAlloc);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24VirtualAlloc);
                } else if (g_d3dx24VaPool && std::strcmp(fnName, "VirtualFree") == 0) {
                    replacement = reinterpret_cast<void*>(&hookD3dx24VirtualFree);
                    origOut = reinterpret_cast<void**>(&g_origD3dx24VirtualFree);
                }
            }

            if (!replacement) continue;
            ScopedProtect guard(&iatThunk->u1.Function, sizeof(DWORD), PAGE_READWRITE);
            if (!guard.ok()) continue;
            if (origOut && *origOut == nullptr) {
                *origOut = reinterpret_cast<void*>(static_cast<uintptr_t>(iatThunk->u1.Function));
            }
            iatThunk->u1.Function = static_cast<DWORD>(reinterpret_cast<uintptr_t>(replacement));
            ++patched;
        }
    }
    return patched;
}

void ensureD3dx24Patched() {
    if (g_d3dx24IatPatched.load(std::memory_order_acquire)) return;
    AcquireSRWLockExclusive(&g_d3dx24Lock);
    if (!g_d3dx24IatPatched.load(std::memory_order_relaxed)) {
        HMODULE mod = GetModuleHandleA("d3dx9_24.dll");
        if (!mod) mod = LoadLibraryA("d3dx9_24.dll");
        const int slots = mod ? patchD3dx24Iat(mod) : 0;
        g_d3dx24IatPatched.store(true, std::memory_order_release);
        if (g_loadLogFn) {
            g_loadLogFn("d3dx9_24_laa: patched d3dx9_24.dll IAT (mod=%p slots=%d lowHeap=%p vaPool=%p)",
                        mod, slots, g_d3dx24LowHeap, g_d3dx24VaPool);
        }
    }
    ReleaseSRWLockExclusive(&g_d3dx24Lock);
}

PR_HOOK_ALIGN HRESULT __fastcall hookD3dx24CreateEffectCompiler(
    const void* pSrcData, UINT SrcDataLen,
    const void* pDefines, void* pInclude, DWORD Flags,
    void** ppEffectCompiler, void** ppParseErrors) {
    ensureD3dx24Patched();
    g_d3dx24Calls.fetch_add(1, std::memory_order_relaxed);
    HRESULT hr = g_origD3dx24CreateComp
        ? g_origD3dx24CreateComp(pSrcData, SrcDataLen, pDefines, pInclude, Flags, ppEffectCompiler, ppParseErrors)
        : E_FAIL;
    if (SUCCEEDED(hr) && ppEffectCompiler && *ppEffectCompiler &&
        !isBelow2Gb(*ppEffectCompiler, sizeof(void*))) {
        g_d3dx24HighSeen.fetch_add(1, std::memory_order_relaxed);
        if (g_loadLogFn) {
            g_loadLogFn("WARN d3dx9_24_laa: compiler object landed >= 2GB (%p)", *ppEffectCompiler);
        }
    }
    return hr;
}

bool installD3dx24LaaFix(uintptr_t rendBase, LoadOptLogFn logFn) {
    if (!initD3dx24LowPools(logFn)) {
        if (logFn) logFn("d3dx9_24_laa: failed to reserve low-2GB pools, skipping");
        return false;
    }

    const uintptr_t expected = rendBase + proffsets::renddx9::kFn_D3DX24_CreateEffectCompiler;
    const uintptr_t sites[2] = {
        proffsets::renddx9::kCallSite_EffectMgr_D3DX24Comp,
        proffsets::renddx9::kCallSite_Permutator_D3DX24Comp,
    };
    int patched = 0;
    for (uintptr_t rva : sites) {
        void* orig = nullptr;
        if (patchRel32Call(reinterpret_cast<uint8_t*>(rendBase + rva), expected,
                           reinterpret_cast<const void*>(&hookD3dx24CreateEffectCompiler),
                           &orig, logFn, "d3dx9_24_laa")) {
            g_origD3dx24CreateComp = reinterpret_cast<FnD3dx24CreateComp>(orig);
            ++patched;
        }
    }
    g_d3dx24LaaApplied = (patched > 0);
    if (logFn) {
        logFn("d3dx9_24_laa installed: sites=%d/2 lowHeap=%p vaPool=%p",
              patched, g_d3dx24LowHeap, g_d3dx24VaPool);
    }
    return g_d3dx24LaaApplied;
}

// ---------------------------------------------------------------------------
// L12: Throttle unthrottled shaderLoadingEvent() UI redraws (~30 Hz) and
//      switch Renderer::present mode=2 to D3DPRESENT_DONOTWAIT during loads.
// ---------------------------------------------------------------------------
PR_HOOK_ALIGN void __stdcall throttledPostShaderLoadEvent(float percent) {
    if (!g_rendBase) return;
    auto** evtMgrSlot = reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_RendEventManager);
    if (!isReadable(evtMgrSlot, sizeof(void*)) || !*evtMgrSlot) return;
    void* evtMgr = *evtMgrSlot;

    void* cb = nullptr;
    auto** loadStatSlot = reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_RendLoadStat);
    if (isReadable(loadStatSlot, sizeof(void*)) && *loadStatSlot &&
        isReadable(*loadStatSlot, sizeof(void*))) {
        cb = *reinterpret_cast<void**>(*loadStatSlot);
    }

    const int64_t now = qpcNow();
    const bool passThrough = !g_l12HasPosted ||
                             cb != g_l12LastCb ||
                             percent >= 99.9f ||
                             percent <= 0.01f ||
                             (now - g_l12LastPostQpc) >= g_l12MinIntervalQpc;
    if (!passThrough) {
        g_l12Skipped.fetch_add(1u, std::memory_order_relaxed);
        return;
    }

    g_l12LastCb = cb;
    g_l12LastPostQpc = now;
    g_l12HasPosted = true;
    g_l12Posted.fetch_add(1u, std::memory_order_relaxed);

    void** vtbl = *reinterpret_cast<void***>(evtMgr);
    if (!vtbl || !isReadable(vtbl + (0x10 / 4), sizeof(void*))) return;
    using FnPostEvent = void(__attribute__((thiscall)) *)(void*, int, int, const void*, float);
    reinterpret_cast<FnPostEvent>(vtbl[0x10 / 4])(evtMgr, 10, 4, &percent, 0.0f);
}

PR_HOOK_ALIGN uint8_t __attribute__((thiscall)) hookRendererPresent(void* self, uint32_t mode) {
    if (mode == 2u && g_rendBase && self) {
        void* cb = nullptr;
        static uintptr_t s_cachedBase = 0u;
        static bool s_slotReadable = false;
        static void* s_lastLoadStat = nullptr;
        static bool s_lastStatReadable = false;
        auto** loadStatSlot = reinterpret_cast<void**>(g_rendBase + proffsets::renddx9::kGlobal_RendLoadStat);
        if (s_cachedBase != g_rendBase) {
            s_cachedBase = g_rendBase;
            s_slotReadable = isReadable(loadStatSlot, sizeof(void*));
            s_lastLoadStat = nullptr;
            s_lastStatReadable = false;
        }
        if (s_slotReadable) {
            void* ls = *loadStatSlot;
            if (!ls) {
                s_lastLoadStat = nullptr;
                s_lastStatReadable = false;
            } else {
                if (ls != s_lastLoadStat) {
                    s_lastLoadStat = ls;
                    s_lastStatReadable = isReadable(ls, sizeof(void*));
                }
                if (s_lastStatReadable) {
                    cb = *reinterpret_cast<void**>(ls);
                }
            }
        }
        const uint8_t spinIfBusy = *reinterpret_cast<const uint8_t*>(static_cast<const uint8_t*>(self) + 0x3AD);
        if (cb != nullptr && spinIfBusy == 0u) {
            g_l12PresentNoWait.fetch_add(1u, std::memory_order_relaxed);
            return g_origRendererPresent ? g_origRendererPresent(self, 1u) : 0u;
        }
    }
    return g_origRendererPresent ? g_origRendererPresent(self, mode) : 0u;
}

bool installThrottleShaderLoadUi(uintptr_t rendBase, LoadOptLogFn logFn) {
    g_l12MinIntervalQpc = (qpcFreq() * 33) / 1000;

    // Site 1: ShaderManager (0x1002328D, 24 bytes)
    //   orig: D9 5D 08 | 8B 0D <evtMgrVa> 8B 11 6A 00 8D 45 08 50 6A 04 6A 0A FF 52 10
    //   new : D9 5D 08 | FF 75 08 E8 <rel32> <13 NOPs>
    const uint32_t evtMgrVa = static_cast<uint32_t>(rendBase + proffsets::renddx9::kGlobal_RendEventManager);
    uint8_t expectedShaderEvt[24] = {
        0xD9, 0x5D, 0x08, 0x8B, 0x0D, 0x00, 0x00, 0x00,
        0x00, 0x8B, 0x11, 0x6A, 0x00, 0x8D, 0x45, 0x08,
        0x50, 0x6A, 0x04, 0x6A, 0x0A, 0xFF, 0x52, 0x10,
    };
    std::memcpy(expectedShaderEvt + 5, &evtMgrVa, sizeof(evtMgrVa));

    // Site 2: EffectManager::compileEffect (0x10036661, 24 bytes)
    //   orig: 8B 0D <evtMgrVa> D9 5D 10 8B 11 6A 00 8D 45 10 50 6A 04 6A 0A FF 52 10
    //   new : D9 5D 10 | FF 75 10 E8 <rel32> <13 NOPs>
    uint8_t expectedEffectEvt[24] = {
        0x8B, 0x0D, 0x00, 0x00, 0x00, 0x00, 0xD9, 0x5D,
        0x10, 0x8B, 0x11, 0x6A, 0x00, 0x8D, 0x45, 0x10,
        0x50, 0x6A, 0x04, 0x6A, 0x0A, 0xFF, 0x52, 0x10,
    };
    std::memcpy(expectedEffectEvt + 2, &evtMgrVa, sizeof(evtMgrVa));

    auto buildPatch = [](uint8_t out[24], uint8_t ebpOff, uint8_t* site) {
        out[0] = 0xD9; out[1] = 0x5D; out[2] = ebpOff; // fstp dword ptr [ebp+off]
        out[3] = 0xFF; out[4] = 0x75; out[5] = ebpOff; // push dword ptr [ebp+off]
        out[6] = 0xE8;                                 // call throttledPostShaderLoadEvent
        const intptr_t diff =
            static_cast<intptr_t>(reinterpret_cast<uintptr_t>(&throttledPostShaderLoadEvent)) -
            static_cast<intptr_t>(reinterpret_cast<uintptr_t>(site + 11));
        const int32_t rel = static_cast<int32_t>(diff);
        std::memcpy(out + 7, &rel, sizeof(rel));
        std::memset(out + 11, 0x90, 13u);
    };

    int evtPatched = 0;
    uint8_t* site1 = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kPatch_ShaderMgr_LoadEvent);
    uint8_t repl1[24];
    buildPatch(repl1, 0x08u, site1);
    if (patchBytes(site1, expectedShaderEvt, repl1, sizeof(repl1), logFn, "L12 shader_load_evt[1]")) {
        ++evtPatched;
    }

    uint8_t* site2 = reinterpret_cast<uint8_t*>(rendBase + proffsets::renddx9::kPatch_EffectMgr_LoadEvent);
    uint8_t repl2[24];
    buildPatch(repl2, 0x10u, site2);
    if (patchBytes(site2, expectedEffectEvt, repl2, sizeof(repl2), logFn, "L12 shader_load_evt[2]")) {
        ++evtPatched;
    }

    int presentPatched = 0;
    const uintptr_t expectedPresent = rendBase + proffsets::renddx9::kFn_Renderer_Present;
    void* orig1 = nullptr;
    if (patchVtableSlotAt(reinterpret_cast<void**>(rendBase + proffsets::renddx9::kVtableSlot_Rend_Present1),
                          expectedPresent, reinterpret_cast<const void*>(&hookRendererPresent),
                          &orig1, logFn, "L12 rend_present[1]")) {
        g_origRendererPresent = reinterpret_cast<FnRendererPresent>(orig1);
        ++presentPatched;
    }
    void* orig2 = nullptr;
    if (patchVtableSlotAt(reinterpret_cast<void**>(rendBase + proffsets::renddx9::kVtableSlot_Rend_Present2),
                          expectedPresent, reinterpret_cast<const void*>(&hookRendererPresent),
                          &orig2, logFn, "L12 rend_present[2]")) {
        if (!g_origRendererPresent) {
            g_origRendererPresent = reinterpret_cast<FnRendererPresent>(orig2);
        }
        ++presentPatched;
    }

    g_l12Applied = (evtPatched > 0 || presentPatched > 0);
    if (logFn) {
        logFn("L12 throttle_shader_load_ui installed: evt=%d/2 present=%d/2",
              evtPatched, presentPatched);
    }
    return g_l12Applied;
}

} // namespace

void installLoadOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg,
                         const char* cacheFallbackDir, LoadOptLogFn logFn) {
    g_exeBase = reinterpret_cast<uintptr_t>(exeMod);
    g_rendBase = reinterpret_cast<uintptr_t>(rendMod);
    g_loadLogFn = logFn;
    g_shaderDiagEnabled = cfg.shaderDiag;
    uintptr_t rendBase = g_rendBase;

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
        if (cfg.optFastCpuProbe) {
            applyFastCpuProbe(rendBase, logFn);
        }
        if (cfg.optShaderFxCache) {
            installShaderFxCache(rendBase, cacheFallbackDir, logFn);
        }
        if (cfg.optFastUiTexLoad) {
            installFastUiTexLoad(rendBase, logFn);
        }
        if (cfg.optThrottleShaderLoadUi) {
            installThrottleShaderLoadUi(rendBase, logFn);
        }
        installD3dx24LaaFix(rendBase, logFn);
        if (cfg.shaderDiag) {
            installShaderDiagHooks(rendBase, logFn);
        }
    }
}

void diagCheckSkinnedShaderLookup(uint32_t bits, const char* caller) {
    if (!g_shaderDiagEnabled || !g_rendBase || !g_loadLogFn) return;
    const auto* smMap = reinterpret_cast<const TechMapRaw*>(
        g_rendBase + proffsets::renddx9::kGlobal_SM_TechniquesMap);
    if (!techMapContainsKey(smMap, bits)) {
        logSkinnedShaderMiss(bits, caller);
    }
}

void resetLoadOptSessionCaches() {
    fxCacheResetSession();
    g_l12LastCb = nullptr;
    g_l12LastPostQpc = 0;
    g_l12HasPosted = false;
}

void flushLoadOptCaches() {
    if (!g_l10aApplied && !g_l10bApplied) return;
    fxCacheFlush();
}

void logLoadOptStats(LoadOptLogFn logFn) {
    flushLoadOptCaches();
    if (!logFn) return;
    const int64_t freq = qpcFreq();
    const double toMs = freq > 0 ? (1000.0 / static_cast<double>(freq)) : 0.0;
    if (g_gsiPatched) {
        logFn("L1 fast_gamespy_check stats: bypassed_calls=%u",
              static_cast<unsigned>(g_gsiFastCalls.load(std::memory_order_relaxed)));
    }
    if (g_l2bApplied) {
        logFn("L2b single_read_cfx stats: cfx_double_read_skips=%u(bm=%u stm=%u sm=%u other=%u tag=%s) "
              "fx_reads=%u(bm=%u stm=%u sm=%u other=%u)",
              static_cast<unsigned>(g_cfxDoubleReadSkips.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_cfxSkipsBm.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_cfxSkipsStm.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_cfxSkipsSm.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_cfxSkipsOther.load(std::memory_order_relaxed)),
              g_cfxCacheTag[0] ? g_cfxCacheTag : "none",
              static_cast<unsigned>(g_fxRealReads.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_fxReadsBm.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_fxReadsStm.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_fxReadsSm.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_fxReadsOther.load(std::memory_order_relaxed)));
        logFxReadSamples(logFn);
    }
    if (g_shaderDiagApplied && g_rendBase) {
        char voBuf[128];
        formatVideoState(voBuf, sizeof(voBuf));
        const auto readByte = [](uintptr_t addr) -> int {
            const auto* p = reinterpret_cast<const uint8_t*>(addr);
            return isReadable(p, 1) ? static_cast<int>(*p) : -1;
        };
        char smMaskBuf[96];
        uint32_t smMaskCnt = 0u;
        formatQualityMasks(reinterpret_cast<const VC71Vector<uint32_t>*>(
            g_rendBase + proffsets::renddx9::kGlobal_SkinnedMeshQualityMasks), smMaskBuf, sizeof(smMaskBuf), smMaskCnt);
        char mfxCacheBuf[256];
        formatMetaFxCache(mfxCacheBuf, sizeof(mfxCacheBuf));
        logFn("shader_diag state: %s pending(stm=%d bm=%d sm=%d firstRel=%d) "
              "mapSz(stm=%u bm=%u sm=%u) smMasks(%u)=[%s] mfx=[%s]",
              voBuf,
              readByte(g_rendBase + proffsets::renddx9::kGlobal_STM_TechniquesPending),
              readByte(g_rendBase + proffsets::renddx9::kGlobal_BM_TechniquesPending),
              readByte(g_rendBase + proffsets::renddx9::kGlobal_SM_TechniquesPending),
              readByte(g_rendBase + proffsets::renddx9::kGlobal_FirstLevelShaderReload),
              static_cast<unsigned>(readTechMapSize(g_rendBase + proffsets::renddx9::kGlobal_STM_TechniquesMap)),
              static_cast<unsigned>(readTechMapSize(g_rendBase + proffsets::renddx9::kGlobal_BM_TechniquesMap)),
              static_cast<unsigned>(readTechMapSize(g_rendBase + proffsets::renddx9::kGlobal_SM_TechniquesMap)),
              static_cast<unsigned>(smMaskCnt), smMaskBuf, mfxCacheBuf);
    }
    if (g_l10aApplied || g_l10bApplied) {
        size_t totalEntries = 0;
        size_t totalBytes = 0;
        uint32_t loadedEntries = 0;
        fxCacheGetStats(totalEntries, totalBytes, loadedEntries);
        logFn("L10 shader_fx_cache stats: loaded=%u entries=%u (%.1fKB) dice(hit=%u miss=%u) mgr(hit=%u miss=%u) fb=%u hitMs=%.1f missMs=%.1f",
              static_cast<unsigned>(loadedEntries),
              static_cast<unsigned>(totalEntries),
              static_cast<double>(totalBytes) / 1024.0,
              static_cast<unsigned>(g_l10DiceHits.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_l10DiceMisses.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_l10MgrHits.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_l10MgrMisses.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_l10Fallbacks.load(std::memory_order_relaxed)),
              static_cast<double>(g_l10HitTicks.load(std::memory_order_relaxed)) * toMs,
              static_cast<double>(g_l10MissTicks.load(std::memory_order_relaxed)) * toMs);
    }
    if (g_l11Applied) {
        logFn("L11 fast_ui_tex_load stats: fast=%u fb=%u totalMs=%.1f",
              static_cast<unsigned>(g_l11FastCalls.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_l11Fallbacks.load(std::memory_order_relaxed)),
              static_cast<double>(g_l11Ticks.load(std::memory_order_relaxed)) * toMs);
    }
    if (g_l12Applied) {
        logFn("L12 shader_load_ui: posted=%u skipped=%u presentNoWait=%u",
              static_cast<unsigned>(g_l12Posted.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_l12Skipped.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_l12PresentNoWait.load(std::memory_order_relaxed)));
    }
    if (g_d3dx24LaaApplied) {
        size_t liveCrt = 0u;
        if (g_d3dx24Tracker) {
            AcquireSRWLockShared(&g_d3dx24Lock);
            liveCrt = g_d3dx24Tracker->crtAllocs.size();
            ReleaseSRWLockShared(&g_d3dx24Lock);
        }
        logFn("d3dx9_24_laa stats: calls=%u lowMalloc=%u lowHeap=%u lowVa=%u liveCrt=%u highSeen=%u",
              static_cast<unsigned>(g_d3dx24Calls.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_d3dx24LowMallocs.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_d3dx24LowHeapAllocs.load(std::memory_order_relaxed)),
              static_cast<unsigned>(g_d3dx24LowVaAllocs.load(std::memory_order_relaxed)),
              static_cast<unsigned>(liveCrt),
              static_cast<unsigned>(g_d3dx24HighSeen.load(std::memory_order_relaxed)));
    }
}

} // namespace propti
