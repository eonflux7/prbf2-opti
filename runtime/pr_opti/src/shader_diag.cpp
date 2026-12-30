#include "shader_diag.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"

namespace propti {

namespace {

uintptr_t           g_rendBase = 0;
LogFn               g_diagLogFn = nullptr;
ShaderL2bSnapshotFn g_l2bSnapFn = nullptr;
ShaderL2bSamplesFn  g_l2bSamplesFn = nullptr;
bool                g_shaderDiagApplied = false;
bool                g_shaderDiagEnabled = false;

std::atomic<uint32_t> g_techBuildLogs{0};
std::atomic<uint32_t> g_smMissLogs{0};

using FnBuildTechMasks = uint8_t(__thiscall*)(void* self, const VC71String* mfxPath, const VC71String* prefix,
                                              const char* const* bitNames, void* techMap, void* maskVec);
FnBuildTechMasks g_origBuildTechMasks = nullptr;

using FnSkinnedFindShader = void*(__thiscall*)(void* self, uint32_t bits);
FnSkinnedFindShader g_origSkinnedFindShader = nullptr;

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

PR_HOOK_ALIGN uint8_t __fastcall hookBuildTechniqueMasks(
    void* self, void* /*edx*/,
    const VC71String* mfxPath, const VC71String* prefix,
    const char* const* bitNames, void* techMap, void* maskVec) {
    const uint8_t ok = g_origBuildTechMasks
        ? g_origBuildTechMasks(self, mfxPath, prefix, bitNames, techMap, maskVec)
        : 0u;

    const uint32_t n = g_techBuildLogs.fetch_add(1, std::memory_order_relaxed);
    if (g_diagLogFn && n < 32u) {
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
        ShaderL2bSnapshot l2b{};
        if (g_l2bSnapFn) g_l2bSnapFn(l2b);
        g_diagLogFn("shader_diag tech_build #%u: pfx=%s mfx=%s ok=%u %s masks(%u)=[%s] mapSize=%u l2b(cfx=%u fx=%u) mfx=[%s]",
                    static_cast<unsigned>(n + 1u), pfxBuf, mfxBuf, static_cast<unsigned>(ok),
                    voBuf, static_cast<unsigned>(maskCnt), maskBuf, static_cast<unsigned>(mapSz),
                    static_cast<unsigned>(l2b.cfxSkips),
                    static_cast<unsigned>(l2b.fxReads),
                    mfxCacheBuf);
    }
    return ok;
}

void logSkinnedShaderMiss(uint32_t bits, const char* caller) {
    const uint32_t n = g_smMissLogs.fetch_add(1, std::memory_order_relaxed);
    if (!g_diagLogFn || n >= 8u || !g_rendBase) return;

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

    ShaderL2bSnapshot l2b{};
    if (g_l2bSnapFn) g_l2bSnapFn(l2b);

    g_diagLogFn("WARN shader_diag SM_MISS: caller=%s bits=0x%x(%u) %s pending(stm=%d bm=%d sm=%d firstRel=%d) "
                "mapSz(stm=%u bm=%u sm=%u) smMasks(%u)=[%s] smKeys=[%s] mfx=[%s] "
                "l2b(cfx=%u[bm=%u stm=%u sm=%u oth=%u tag=%s] fx=%u[bm=%u stm=%u sm=%u oth=%u])",
                caller ? caller : "?",
                static_cast<unsigned>(bits), static_cast<unsigned>(bits),
                voBuf, pStm, pBm, pSm, fRel,
                static_cast<unsigned>(stmSz), static_cast<unsigned>(bmSz), static_cast<unsigned>(smSz),
                static_cast<unsigned>(maskCnt), maskBuf, smKeysBuf, mfxCacheBuf,
                static_cast<unsigned>(l2b.cfxSkips),
                static_cast<unsigned>(l2b.cfxSkipsBm),
                static_cast<unsigned>(l2b.cfxSkipsStm),
                static_cast<unsigned>(l2b.cfxSkipsSm),
                static_cast<unsigned>(l2b.cfxSkipsOther),
                l2b.cfxCacheTag[0] ? l2b.cfxCacheTag : "none",
                static_cast<unsigned>(l2b.fxReads),
                static_cast<unsigned>(l2b.fxReadsBm),
                static_cast<unsigned>(l2b.fxReadsStm),
                static_cast<unsigned>(l2b.fxReadsSm),
                static_cast<unsigned>(l2b.fxReadsOther));
    if (g_l2bSamplesFn) g_l2bSamplesFn(g_diagLogFn);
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

} // namespace

bool installShaderDiagHooks(uintptr_t rendBase, LogFn logFn,
                            ShaderL2bSnapshotFn l2bSnapFn,
                            ShaderL2bSamplesFn l2bSamplesFn) {
    g_rendBase = rendBase;
    g_diagLogFn = logFn;
    g_l2bSnapFn = l2bSnapFn;
    g_l2bSamplesFn = l2bSamplesFn;
    g_shaderDiagEnabled = true;

    if (!rendBase) return false;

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

void diagCheckSkinnedShaderLookup(uint32_t bits, const char* caller) {
    if (!g_shaderDiagEnabled || !g_rendBase || !g_diagLogFn) return;
    const auto* smMap = reinterpret_cast<const TechMapRaw*>(
        g_rendBase + proffsets::renddx9::kGlobal_SM_TechniquesMap);
    if (!techMapContainsKey(smMap, bits)) {
        logSkinnedShaderMiss(bits, caller);
    }
}

void logShaderDiagStats(LogFn logFn) {
    if (!logFn || !g_shaderDiagApplied || !g_rendBase) return;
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

} // namespace propti
