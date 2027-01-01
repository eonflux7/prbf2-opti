#include "lod_fade_opt.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "pr_engine_abi.h"
#include "pr_vc71.h"
#include "timing.h"

namespace propti::lodfade {

namespace {

constexpr DWORD kPs30Version = 0xFFFF0300u;
constexpr uint32_t kBmObjParamBytes = 0x224u; // BundledMesh::m_parameters (+0x34..+0x257)
constexpr uint32_t kBmArenaCapacity = 128u;   // up to 128 simultaneously fading BundledMeshes/frame

// Configuration
bool g_enabled = false;
float g_durationSec = 0.25f;
float g_lodScale = 1.0f;
LodFadeLogFn g_logFn = nullptr;

// Per-frame timing, zoom-snap & camera stability state
uint32_t g_frameOrdinal = 0;
uint32_t g_framesSinceReset = 0;
int64_t g_lastQpc = 0;
float g_dtSec = 0.016f;
float g_prevInvZoom = 1.0f;
bool g_hasPrevInvZoom = false;
bool g_zoomSnapped = false;
float g_prevCamFwd[3] = {0.0f, 0.0f, 1.0f};
bool g_hasPrevCamFwd = false;
bool g_allowCullFadeIn = false;

// Active per-mesh transitions (only meshes currently mid-fade live here!)
struct ActiveTransition {
    const void* tmpl = nullptr;
    uint32_t geomIdx = 0;
    uint32_t lodCount = 0u;
    uint32_t fromLod = 0;
    uint32_t toLod = 0;
    uint32_t lastSeenFrame = 0;
    float progress = 0.0f;
    bool isBundled = false;
};
std::unordered_map<const void*, ActiveTransition> g_activeTransitions;

// Per-frame open-addressed flat hash map: RenderQueueEntryRaw* -> signedFade
struct EntryFadeSlot {
    const void* entry = nullptr;
    uint32_t gen = 0;
    float signedFade = 0.0f;
};
constexpr uint32_t kEntryMapSize = 8192u; // power of 2
constexpr uint32_t kEntryMapMask = kEntryMapSize - 1u;
EntryFadeSlot g_entryMap[kEntryMapSize];
uint32_t g_entryGen = 0;
uint32_t g_taggedCountThisFrame = 0;

// Per-frame scratch arena for BundledMesh Pass 1 RaObjectParameters copies
alignas(16) uint8_t g_bmObjParamArena[kBmArenaCapacity * kBmObjParamBytes];
uint32_t g_bmArenaUsed = 0;

// Cached rewritten ps_3_0 dither pixel shaders keyed by retail IDirect3DPixelShader9*
struct CachedDitherPs {
    IDirect3DPixelShader9* ditherPs = nullptr;
    uint16_t paramReg = 0;
    bool attempted = false;
};
std::unordered_map<IDirect3DPixelShader9*, CachedDitherPs> g_psCache;

// Telemetry counters
uint64_t g_statSmStarts = 0;
uint64_t g_statBmStarts = 0;
uint64_t g_statCullFadeIns = 0;
uint64_t g_statReversals = 0;
uint64_t g_statZoomSnaps = 0;
uint64_t g_statDualDraws = 0;
uint64_t g_statEntriesTagged = 0;
uint64_t g_statPsCompiledOk = 0;
uint64_t g_statPsCompiledFail = 0;
uint32_t g_statMaxConcurrent = 0;

// ---------------------------------------------------------------------------
// D3D9 SM 3.0 ps_3_0 Bytecode Rewriter (IGN Screen-Door Dither + texkill)
// ---------------------------------------------------------------------------

inline uint32_t decodeRegType(DWORD token) noexcept {
    return ((token & D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) |
           ((token & D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
}

inline uint32_t decodeRegNum(DWORD token) noexcept {
    return token & D3DSP_REGNUM_MASK;
}

inline DWORD encodeRegType(uint32_t rt) noexcept {
    return ((rt & 0x7u) << D3DSP_REGTYPE_SHIFT) |
           ((rt & 0x18u) << D3DSP_REGTYPE_SHIFT2);
}

inline DWORD encodeDstTok(uint32_t rt, uint32_t rn, DWORD writeMask) noexcept {
    return 0x80000000u | encodeRegType(rt) | (rn & D3DSP_REGNUM_MASK) | writeMask;
}

inline DWORD encodeSrcTok(uint32_t rt, uint32_t rn, DWORD swizzle) noexcept {
    return 0x80000000u | encodeRegType(rt) | (rn & D3DSP_REGNUM_MASK) | swizzle;
}

inline DWORD floatToDword(float f) noexcept {
    DWORD d = 0;
    std::memcpy(&d, &f, sizeof(d));
    return d;
}

inline bool opcodeHasNoDst(uint32_t op) noexcept {
    switch (op) {
    case D3DSIO_NOP:
    case D3DSIO_CALL:
    case D3DSIO_CALLNZ:
    case D3DSIO_LOOP:
    case D3DSIO_RET:
    case D3DSIO_ENDLOOP:
    case D3DSIO_LABEL:
    case D3DSIO_REP:
    case D3DSIO_ENDREP:
    case D3DSIO_IF:
    case D3DSIO_IFC:
    case D3DSIO_ELSE:
    case D3DSIO_ENDIF:
    case D3DSIO_BREAK:
    case D3DSIO_BREAKC:
    case D3DSIO_BREAKP:
        return true;
    default:
        return false;
    }
}

inline uint32_t matrixOpRows(uint32_t op) noexcept {
    switch (op) {
    case D3DSIO_M4x4: return 4u;
    case D3DSIO_M4x3: return 3u;
    case D3DSIO_M3x4: return 4u;
    case D3DSIO_M3x3: return 3u;
    case D3DSIO_M3x2: return 2u;
    default:          return 1u;
    }
}

bool buildDitherPixelShader(IDirect3DDevice9* dev,
                            IDirect3DPixelShader9* origPs,
                            CachedDitherPs& out) noexcept {
    out.attempted = true;
    out.ditherPs = nullptr;
    out.paramReg = 0;
    if (!dev || !origPs) return false;

    UINT byteSz = 0;
    if (FAILED(origPs->GetFunction(nullptr, &byteSz)) ||
        byteSz < 16u || byteSz > 256u * 1024u || (byteSz & 3u) != 0u) {
        return false;
    }
    const size_t dwordCount = byteSz / 4u;
    std::vector<DWORD> code(dwordCount);
    if (FAILED(origPs->GetFunction(code.data(), &byteSz))) {
        return false;
    }
    if (code[0] != kPs30Version) {
        return false;
    }

    uint32_t usedRRegMask = 0;
    bool usedCReg[224] = {};
    size_t vPosDclIdx = 0;
    size_t firstExecIdx = 0;
    bool foundEnd = false;

    size_t idx = 1;
    while (idx < dwordCount) {
        const DWORD tok = code[idx];
        const uint32_t op = tok & D3DSI_OPCODE_MASK;
        if (op == D3DSIO_END) {
            foundEnd = true;
            break;
        }
        if (op == D3DSIO_COMMENT) {
            const size_t commentDwords = (tok >> D3DSI_COMMENTSIZE_SHIFT) & 0x7FFFu;
            if (idx + 1 + commentDwords > dwordCount) return false;
            idx += 1 + commentDwords;
            continue;
        }

        const size_t instLen = (tok & D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
        if (idx + 1 + instLen > dwordCount) return false;

        if (op == D3DSIO_DCL) {
            if (instLen != 2) return false;
            const DWORD dstTok = code[idx + 2];
            if (decodeRegType(dstTok) == D3DSPR_MISCTYPE &&
                decodeRegNum(dstTok) == D3DSMO_POSITION) {
                vPosDclIdx = idx;
            }
            idx += 1 + instLen;
            continue;
        }

        if (op == D3DSIO_DEF || op == D3DSIO_DEFI || op == D3DSIO_DEFB) {
            if (op == D3DSIO_DEF && instLen >= 1) {
                const DWORD dstTok = code[idx + 1];
                if (decodeRegType(dstTok) == D3DSPR_CONST) {
                    const uint32_t rn = decodeRegNum(dstTok);
                    if (rn < 224u) usedCReg[rn] = true;
                }
            }
            idx += 1 + instLen;
            continue;
        }

        if (firstExecIdx == 0) firstExecIdx = idx;

        const bool noDst = opcodeHasNoDst(op);
        const bool predicated = (tok & D3DSHADER_INSTRUCTION_PREDICATED) != 0;
        const uint32_t matRows = matrixOpRows(op);

        size_t p = 0;
        uint32_t srcOrdinal = 0;
        while (p < instLen) {
            const DWORD pt = code[idx + 1 + p];
            const uint32_t rt = decodeRegType(pt);
            const uint32_t rn = decodeRegNum(pt);
            const bool isDst = (!noDst && p == 0);
            const bool isRel = (pt & D3DSHADER_ADDRESSMODE_MASK) != 0;

            if (rt == D3DSPR_TEMP) {
                if (isRel) return false;
                if (rn < 32u) usedRRegMask |= (1u << rn);
            } else if (rt == D3DSPR_CONST && !isDst) {
                if (isRel) return false;
                const uint32_t span = (matRows > 1u && srcOrdinal == 1u) ? matRows : 1u;
                for (uint32_t s = 0; s < span; ++s) {
                    if (rn + s < 224u) usedCReg[rn + s] = true;
                }
            }

            if (!isDst && !(predicated && rt == D3DSPR_PREDICATE)) {
                ++srcOrdinal;
            }
            ++p;
            if (isRel) {
                if (p >= instLen) return false;
                ++p;
            }
        }

        idx += 1 + instLen;
    }

    if (!foundEnd || firstExecIdx == 0) return false;

    // Pick 1 unused temp register r0..r31
    int freeR = -1;
    for (int r = 0; r < 32; ++r) {
        if ((usedRRegMask & (1u << r)) == 0u) {
            freeR = r;
            break;
        }
    }
    if (freeR < 0) return false;

    // Pick 2 unused float constant registers from the top down (c223..c0)
    int cParam = -1;
    int cConst = -1;
    for (int c = 223; c >= 0; --c) {
        if (!usedCReg[c]) {
            if (cParam < 0) {
                cParam = c;
            } else {
                cConst = c;
                break;
            }
        }
    }
    if (cParam < 0 || cConst < 0) return false;

    constexpr DWORD kSwizXXXX = (0u << 16) | (0u << 18) | (0u << 20) | (0u << 22);
    constexpr DWORD kSwizYYYY = (1u << 16) | (1u << 18) | (1u << 20) | (1u << 22);
    constexpr DWORD kSwizZZZZ = (2u << 16) | (2u << 18) | (2u << 20) | (2u << 22);
    constexpr DWORD kSwizWWWW = (3u << 16) | (3u << 18) | (3u << 20) | (3u << 22);

    std::vector<DWORD> dst;
    dst.reserve(dwordCount + 40u);

    // 1. Version + all header tokens (comments, existing defs, existing dcls)
    dst.insert(dst.end(), code.begin(), code.begin() + static_cast<ptrdiff_t>(firstExecIdx));

    // Upgrade existing dcl vPos mask to include .xy, or append a new dcl vPos.xy
    if (vPosDclIdx != 0) {
        dst[vPosDclIdx + 2] |= (D3DSP_WRITEMASK_0 | D3DSP_WRITEMASK_1);
    } else {
        dst.push_back(D3DSIO_DCL | (2u << D3DSI_INSTLENGTH_SHIFT));
        dst.push_back(0x80000000u);
        dst.push_back(encodeDstTok(D3DSPR_MISCTYPE, D3DSMO_POSITION,
                                   D3DSP_WRITEMASK_0 | D3DSP_WRITEMASK_1));
    }

    // 2. def cConst, 0.06711056, 0.00583715, 52.9829189, 0.0  (Interleaved Gradient Noise)
    dst.push_back(D3DSIO_DEF | (5u << D3DSI_INSTLENGTH_SHIFT));
    dst.push_back(encodeDstTok(D3DSPR_CONST, static_cast<uint32_t>(cConst), D3DSP_WRITEMASK_ALL));
    dst.push_back(floatToDword(0.06711056f));
    dst.push_back(floatToDword(0.00583715f));
    dst.push_back(floatToDword(52.9829189f));
    dst.push_back(floatToDword(0.0f));

    // 3. 6-instruction IGN screen-door complementary clip prologue:
    //    d = frac(52.9829189 * frac(dot(vPos.xy, (0.06711056, 0.00583715))))
    //    val = cParam.x * d + cParam.y
    //    texkill val  (discards if val < 0)
    const uint32_t rT = static_cast<uint32_t>(freeR);
    const uint32_t cC = static_cast<uint32_t>(cConst);
    const uint32_t cP = static_cast<uint32_t>(cParam);

    // dp2add rT.x, vPos, cConst, cConst.w
    dst.push_back(D3DSIO_DP2ADD | (4u << D3DSI_INSTLENGTH_SHIFT));
    dst.push_back(encodeDstTok(D3DSPR_TEMP, rT, D3DSP_WRITEMASK_0));
    dst.push_back(encodeSrcTok(D3DSPR_MISCTYPE, D3DSMO_POSITION, D3DSP_NOSWIZZLE));
    dst.push_back(encodeSrcTok(D3DSPR_CONST, cC, D3DSP_NOSWIZZLE));
    dst.push_back(encodeSrcTok(D3DSPR_CONST, cC, kSwizWWWW));

    // frc rT.x, rT.x
    dst.push_back(D3DSIO_FRC | (2u << D3DSI_INSTLENGTH_SHIFT));
    dst.push_back(encodeDstTok(D3DSPR_TEMP, rT, D3DSP_WRITEMASK_0));
    dst.push_back(encodeSrcTok(D3DSPR_TEMP, rT, kSwizXXXX));

    // mul rT.x, rT.x, cConst.z
    dst.push_back(D3DSIO_MUL | (3u << D3DSI_INSTLENGTH_SHIFT));
    dst.push_back(encodeDstTok(D3DSPR_TEMP, rT, D3DSP_WRITEMASK_0));
    dst.push_back(encodeSrcTok(D3DSPR_TEMP, rT, kSwizXXXX));
    dst.push_back(encodeSrcTok(D3DSPR_CONST, cC, kSwizZZZZ));

    // frc rT.x, rT.x
    dst.push_back(D3DSIO_FRC | (2u << D3DSI_INSTLENGTH_SHIFT));
    dst.push_back(encodeDstTok(D3DSPR_TEMP, rT, D3DSP_WRITEMASK_0));
    dst.push_back(encodeSrcTok(D3DSPR_TEMP, rT, kSwizXXXX));

    // mad rT.xyzw, rT.xxxx, cParam.xxxx, cParam.yyyy
    dst.push_back(D3DSIO_MAD | (4u << D3DSI_INSTLENGTH_SHIFT));
    dst.push_back(encodeDstTok(D3DSPR_TEMP, rT, D3DSP_WRITEMASK_ALL));
    dst.push_back(encodeSrcTok(D3DSPR_TEMP, rT, kSwizXXXX));
    dst.push_back(encodeSrcTok(D3DSPR_CONST, cP, kSwizXXXX));
    dst.push_back(encodeSrcTok(D3DSPR_CONST, cP, kSwizYYYY));

    // texkill rT
    dst.push_back(D3DSIO_TEXKILL | (1u << D3DSI_INSTLENGTH_SHIFT));
    dst.push_back(encodeDstTok(D3DSPR_TEMP, rT, D3DSP_WRITEMASK_ALL));

    // 4. Original shader body through D3DSIO_END
    dst.insert(dst.end(), code.begin() + static_cast<ptrdiff_t>(firstExecIdx), code.end());

    IDirect3DPixelShader9* ps = nullptr;
    if (FAILED(dev->CreatePixelShader(dst.data(), &ps)) || !ps) {
        return false;
    }
    out.ditherPs = ps;
    out.paramReg = static_cast<uint16_t>(cParam);
    return true;
}

} // namespace

void init(const Config& cfg, LodFadeLogFn logFn) {
    g_logFn = logFn;
    g_lodScale = std::clamp(cfg.lodScale, 0.5f, 4.0f);
    g_durationSec = static_cast<float>(std::clamp(cfg.smoothLodMs, 50, 2000)) * 0.001f;
    g_enabled = cfg.optSmoothLod && cfg.optRaShader && cfg.mtEnqueue;

    if (cfg.optSmoothLod && !g_enabled && g_logFn) {
        g_logFn("lod_fade: requested smooth_lod=1 but requires rashader=1 and mt_enqueue=1; disabled");
    } else if ((g_enabled || std::fabs(g_lodScale - 1.0f) > 1e-4f) && g_logFn) {
        g_logFn("lod_fade: initialized smooth_lod=%d duration_ms=%d lod_scale=%.2f",
                g_enabled ? 1 : 0, cfg.smoothLodMs, static_cast<double>(g_lodScale));
    }
}

bool isEnabled() noexcept {
    return g_enabled;
}

bool shouldCheckCullFadeIn() noexcept {
    return g_allowCullFadeIn;
}

float getLodScale() noexcept {
    return g_lodScale;
}

void beginFrame(uint32_t frameOrdinal, float invZoom, float frameDtSec,
                float camFwdX, float camFwdY, float camFwdZ) noexcept {
    g_frameOrdinal = frameOrdinal;
    ++g_framesSinceReset;
    g_taggedCountThisFrame = 0;
    g_bmArenaUsed = 0;

    if (++g_entryGen == 0u) {
        std::memset(g_entryMap, 0, sizeof(g_entryMap));
        g_entryGen = 1u;
    }

    const int64_t now = qpcNow();
    if (frameDtSec > 0.0f && frameDtSec < 0.25f) {
        // Use engine's exact render frame delta (matches OverGrowth::render and stays
        // frame-locked during timedemo / video-out capture).
        g_dtSec = std::clamp(frameDtSec, 0.0f, 0.05f);
    } else if (g_lastQpc != 0 && now > g_lastQpc) {
        const float rawDt = static_cast<float>(qpcToMs(now - g_lastQpc) * 0.001);
        g_dtSec = std::clamp(rawDt, 0.0f, 0.05f);
    } else {
        g_dtSec = 0.016f;
    }
    g_lastQpc = now;

    // Detect abrupt FOV/zoom jumps (e.g., ADS into a 4x/8x optic or seat switch)
    g_zoomSnapped = false;
    if (g_hasPrevInvZoom) {
        const float denom = (g_prevInvZoom > 1e-4f) ? g_prevInvZoom : 1e-4f;
        const float relDelta = std::fabs(invZoom - g_prevInvZoom) / denom;
        if (relDelta > 0.08f) {
            g_zoomSnapped = true;
            ++g_statZoomSnaps;
        }
    }
    g_prevInvZoom = invZoom;
    g_hasPrevInvZoom = true;

    // Detect fast camera rotation (suppress 0%->100% cull fade-in during rapid mouse turns)
    bool camStable = false;
    const float fwdLenSq = camFwdX * camFwdX + camFwdY * camFwdY + camFwdZ * camFwdZ;
    if (fwdLenSq > 1e-6f) {
        const float invLen = 1.0f / std::sqrt(fwdLenSq);
        const float fx = camFwdX * invLen;
        const float fy = camFwdY * invLen;
        const float fz = camFwdZ * invLen;
        if (g_hasPrevCamFwd) {
            const float dot = fx * g_prevCamFwd[0] + fy * g_prevCamFwd[1] + fz * g_prevCamFwd[2];
            camStable = (dot > 0.9985f); // < ~3.1 deg/frame turn
        }
        g_prevCamFwd[0] = fx;
        g_prevCamFwd[1] = fy;
        g_prevCamFwd[2] = fz;
        g_hasPrevCamFwd = true;
    }

    g_allowCullFadeIn = g_enabled && !g_zoomSnapped && camStable && (g_framesSinceReset > 15u);

    if (g_zoomSnapped) {
        // Snap any in-progress transitions immediately so scoped targets/cover never shimmer.
        g_activeTransitions.clear();
    } else if (!g_activeTransitions.empty() && (frameOrdinal & 31u) == 0u) {
        // Sweep transitions for meshes culled/destroyed while fading.
        for (auto it = g_activeTransitions.begin(); it != g_activeTransitions.end(); ) {
            if (frameOrdinal - it->second.lastSeenFrame > 4u) {
                it = g_activeTransitions.erase(it);
            } else {
                ++it;
            }
        }
    }
}

bool hasActiveMeshTransitions() noexcept {
    return !g_activeTransitions.empty();
}

bool isMeshTransitionActive(const void* mesh) noexcept {
    if (g_activeTransitions.empty() || !mesh) return false;
    return g_activeTransitions.find(mesh) != g_activeTransitions.end();
}

bool evaluateTransition(void* mesh,
                        const void* tmpl,
                        uint32_t geomIdx,
                        uint32_t lodCount,
                        uint32_t curLod,
                        uint32_t desiredLod,
                        uint32_t lastFrameDrawn,
                        bool isBundledMesh,
                        float distance,
                        const float worldPos[3],
                        const float viewProj[16],
                        uint32_t& outFromLod,
                        uint32_t& outToLod,
                        float& outProgress) noexcept {
    if (!g_enabled || !mesh) return false;

    const bool validLods = (lodCount > 0u && desiredLod < lodCount &&
                            (curLod < lodCount || curLod == kCullFadeInLod));
    const float step = (g_durationSec > 1e-4f) ? (g_dtSec / g_durationSec) : 1.0f;
    auto it = g_activeTransitions.find(mesh);

    if (it != g_activeTransitions.end()) {
        ActiveTransition& tr = it->second;
        // Abort cleanly if slab-reused (tmpl/type/lastFrameDrawn changed), geom changed
        // (e.g., 1P<->3P, wreck/damage), LOD indices out of bounds, zoom snapped,
        // or mesh was culled/invisible for >4 frames.
        if (g_zoomSnapped ||
            !validLods ||
            tr.tmpl != tmpl ||
            tr.isBundled != isBundledMesh ||
            tr.geomIdx != geomIdx ||
            lastFrameDrawn == 0u ||
            (tr.fromLod != kCullFadeInLod && tr.fromLod >= lodCount) ||
            tr.toLod >= lodCount ||
            (g_frameOrdinal - tr.lastSeenFrame) > 4u) {
            g_activeTransitions.erase(it);
            return false;
        }
        tr.lastSeenFrame = g_frameOrdinal;

        if (tr.fromLod == kCullFadeInLod) {
            // Single-pass 0% -> 100% cull-distance fade-in
            tr.toLod = desiredLod;
            tr.progress += step;
        } else if (desiredLod == tr.toLod) {
            tr.progress += step;
        } else if (desiredLod == tr.fromLod) {
            // Smooth mid-fade reversal when walking back across a LOD boundary
            std::swap(tr.fromLod, tr.toLod);
            tr.progress = (1.0f - tr.progress) + step;
            ++g_statReversals;
        } else {
            // Rapid jump to a 3rd LOD: start fresh from the currently dominant LOD
            tr.fromLod = (tr.progress >= 0.5f) ? tr.toLod : tr.fromLod;
            tr.toLod = desiredLod;
            tr.progress = step;
        }

        if (tr.progress >= 1.0f || tr.fromLod == tr.toLod) {
            g_activeTransitions.erase(it);
            return false;
        }

        outFromLod = tr.fromLod;
        outToLod = tr.toLod;
        outProgress = std::clamp(tr.progress, 0.02f, 0.98f);
        ++g_statDualDraws;
        return true;
    }

    if (g_zoomSnapped || step >= 1.0f || !validLods) {
        return false;
    }

    const bool newlyAppeared = (lastFrameDrawn == 0u || g_frameOrdinal <= lastFrameDrawn ||
                                (g_frameOrdinal - lastFrameDrawn) > 8u);
    if (newlyAppeared) {
        // Check for far cull-distance pop-in (0% -> 100% fade-in) on distant objects
        // appearing inside the viewport (not sweeping in across the screen edges).
        if (!isBundledMesh && g_allowCullFadeIn && distance >= 45.0f && worldPos && viewProj) {
            const float x = worldPos[0];
            const float y = worldPos[1];
            const float z = worldPos[2];
            const float cx = x * viewProj[0] + y * viewProj[4] + z * viewProj[8]  + viewProj[12];
            const float cy = x * viewProj[1] + y * viewProj[5] + z * viewProj[9]  + viewProj[13];
            const float cw = x * viewProj[3] + y * viewProj[7] + z * viewProj[11] + viewProj[15];
            if (cw > 1.0f) {
                const float invW = 1.0f / cw;
                const float ndcX = cx * invW;
                const float ndcY = cy * invW;
                if (std::fabs(ndcX) < 0.90f && std::fabs(ndcY) < 0.90f) {
                    ActiveTransition tr{};
                    tr.tmpl = tmpl;
                    tr.geomIdx = geomIdx;
                    tr.lodCount = lodCount;
                    tr.fromLod = kCullFadeInLod;
                    tr.toLod = desiredLod;
                    tr.lastSeenFrame = g_frameOrdinal;
                    tr.progress = step;
                    tr.isBundled = false;
                    g_activeTransitions[mesh] = tr;
                    ++g_statCullFadeIns;
                    const uint32_t sz = static_cast<uint32_t>(g_activeTransitions.size());
                    if (sz > g_statMaxConcurrent) g_statMaxConcurrent = sz;

                    outFromLod = kCullFadeInLod;
                    outToLod = desiredLod;
                    outProgress = std::clamp(tr.progress, 0.02f, 0.98f);
                    ++g_statDualDraws;
                    return true;
                }
            }
        }
        return false;
    }

    // Recently visible mesh: only start dual-LOD cross-fade if LOD changed
    if (desiredLod == curLod || (g_frameOrdinal - lastFrameDrawn) > 4u) {
        return false;
    }

    ActiveTransition tr{};
    tr.tmpl = tmpl;
    tr.geomIdx = geomIdx;
    tr.lodCount = lodCount;
    tr.fromLod = curLod;
    tr.toLod = desiredLod;
    tr.lastSeenFrame = g_frameOrdinal;
    tr.progress = step;
    tr.isBundled = isBundledMesh;
    g_activeTransitions[mesh] = tr;

    if (isBundledMesh) ++g_statBmStarts;
    else ++g_statSmStarts;
    const uint32_t sz = static_cast<uint32_t>(g_activeTransitions.size());
    if (sz > g_statMaxConcurrent) g_statMaxConcurrent = sz;

    outFromLod = tr.fromLod;
    outToLod = tr.toLod;
    outProgress = std::clamp(tr.progress, 0.02f, 0.98f);
    ++g_statDualDraws;
    return true;
}

bool computeStaticMeshDesiredLod(const uint8_t* sm,
                                 const uint8_t* tmpl,
                                 float lodDistance,
                                 float lodScale,
                                 uint32_t geomIdx,
                                 uint32_t curLod,
                                 bool useHysteresis,
                                 uint32_t& outDesiredLod) noexcept {
    if (!sm || !tmpl) return false;
    const uint32_t* lodCounts = cfieldAt<const uint32_t*>(sm, 0x370);
    const uint8_t* geomsBase = cfieldAt<const uint8_t*>(tmpl, 0xE0);
    const uint8_t* geomsEnd  = cfieldAt<const uint8_t*>(tmpl, 0xE4);
    if (!lodCounts || !geomsBase || geomsEnd <= geomsBase) return false;
    const uint32_t geomCount = static_cast<uint32_t>((geomsEnd - geomsBase) / 0x20u);
    if (geomIdx >= geomCount) return false;

    const int count = static_cast<int>(lodCounts[geomIdx]);
    if (count <= 0) {
        outDesiredLod = 0u;
        return true;
    }

    const uint8_t* gEntry = geomsBase + geomIdx * 0x20u;
    const auto* distVec = reinterpret_cast<const VC71Vector<float>*>(gEntry + 0x10);
    if (!distVec->first || static_cast<int>(distVec->last - distVec->first) < count) {
        return false;
    }

    const float hystUp   = useHysteresis ? 1.025f : 1.0f;
    const float hystDown = useHysteresis ? 0.975f : 1.0f;
    const float* switchDists = distVec->first;
    uint32_t selected = 0u;
    for (int i = count - 1; i >= 0; --i) {
        const uint32_t candLod = static_cast<uint32_t>(i + 1);
        const float hyst = (candLod > curLod) ? hystUp : hystDown;
        if (lodScale * switchDists[i] * hyst < lodDistance) {
            selected = candLod;
            break;
        }
    }
    outDesiredLod = selected;
    return true;
}

bool computeBundledMeshDesiredLod(const uint8_t* bm,
                                  const uint8_t* tmpl,
                                  float distance,
                                  float invZoom,
                                  float lodScale,
                                  uint32_t geomIdx,
                                  uint32_t curLod,
                                  bool useHysteresis,
                                  uint32_t& outDesiredLod) noexcept {
    if (!bm || !tmpl) return false;
    // BundledMeshTemplate::m_geoms is VC71Vector<BundledMeshGeom> at +0x110 (stride 0x20)
    const auto* geomsVec = reinterpret_cast<const VC71Vector<uint8_t>*>(tmpl + 0x110);
    if (!geomsVec->first || geomsVec->last <= geomsVec->first) return false;
    const uint32_t geomCount = static_cast<uint32_t>((geomsVec->last - geomsVec->first) / 0x20u);
    if (geomIdx >= geomCount) return false;

    const uint8_t* gEntry = geomsVec->first + geomIdx * 0x20u;
    const auto* lodsVec = reinterpret_cast<const VC71Vector<uint8_t>*>(gEntry + 0x00);
    const auto* distVec = reinterpret_cast<const VC71Vector<float>*>(gEntry + 0x10);
    if (!lodsVec->first || lodsVec->last <= lodsVec->first) return false;
    const uint32_t lodCount = static_cast<uint32_t>((lodsVec->last - lodsVec->first) / 72u);
    if (lodCount <= 1u) {
        outDesiredLod = 0u;
        return true;
    }

    // BundledMeshLod::bounds is at +0x04; MeshBounds::radius is +0x1C -> +0x20; dirty is +0x24
    const uint8_t* lod0 = lodsVec->first;
    if (cfieldAt<uint8_t>(lod0, 0x24) != 0) {
        // Bounds not yet finalized -> let retail run first
        return false;
    }
    const float radius = cfieldAt<float>(lod0, 0x20);
    const float threshold = invZoom * distance - radius;

    const uint32_t distCount = (distVec->first && distVec->last > distVec->first)
        ? static_cast<uint32_t>(distVec->last - distVec->first) : 0u;
    const float* dists = distVec->first;

    const float hystUp   = useHysteresis ? 1.025f : 1.0f;
    const float hystDown = useHysteresis ? 0.975f : 1.0f;
    uint32_t selected = 0u;
    for (uint32_t i = 0u; i < distCount; ++i) {
        const uint32_t candLod = i + 1u;
        if (candLod >= lodCount) break;
        const float hyst = (candLod > curLod) ? hystUp : hystDown;
        if (dists[i] * lodScale * hyst < threshold) {
            selected = candLod;
        }
    }
    outDesiredLod = selected;
    return true;
}

void* allocBundledObjParamCopy(const void* srcObjParams) noexcept {
    if (!srcObjParams || g_bmArenaUsed >= kBmArenaCapacity) return nullptr;
    uint8_t* dst = g_bmObjParamArena + static_cast<size_t>(g_bmArenaUsed++) * kBmObjParamBytes;
    std::memcpy(dst, srcObjParams, kBmObjParamBytes);
    return dst;
}

void tagEntryFade(const void* entry, float signedFade) noexcept {
    if (!entry || signedFade == 0.0f) return;
    if (g_taggedCountThisFrame >= (kEntryMapSize >> 1)) return;
    uint32_t h = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(entry)) * 2654435761u >> 5) & kEntryMapMask;
    for (uint32_t probe = 0; probe < kEntryMapSize; ++probe) {
        EntryFadeSlot& sl = g_entryMap[h];
        if (sl.gen != g_entryGen) {
            sl.entry = entry;
            sl.gen = g_entryGen;
            sl.signedFade = signedFade;
            ++g_taggedCountThisFrame;
            ++g_statEntriesTagged;
            return;
        }
        if (sl.entry == entry) {
            sl.signedFade = signedFade;
            return;
        }
        h = (h + 1u) & kEntryMapMask;
    }
}

bool hasTaggedEntriesThisFrame() noexcept {
    return g_taggedCountThisFrame != 0u;
}

float lookupEntryFade(const void* entry) noexcept {
    if (g_taggedCountThisFrame == 0u || !entry) return 0.0f;
    uint32_t h = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(entry)) * 2654435761u >> 5) & kEntryMapMask;
    for (uint32_t probe = 0; probe < kEntryMapSize; ++probe) {
        const EntryFadeSlot& sl = g_entryMap[h];
        if (sl.gen != g_entryGen) return 0.0f;
        if (sl.entry == entry) return sl.signedFade;
        h = (h + 1u) & kEntryMapMask;
    }
    return 0.0f;
}

bool getOrCreateDitherPs(IDirect3DDevice9* dev,
                         IDirect3DPixelShader9* origPs,
                         DitherPsInfo& out) noexcept {
    out.ditherPs = nullptr;
    out.paramReg = 0;
    if (!dev || !origPs) return false;

    auto it = g_psCache.find(origPs);
    if (it != g_psCache.end()) {
        if (!it->second.ditherPs) return false;
        out.ditherPs = it->second.ditherPs;
        out.paramReg = it->second.paramReg;
        return true;
    }

    CachedDitherPs rec{};
    const bool ok = buildDitherPixelShader(dev, origPs, rec);
    g_psCache[origPs] = rec;
    if (ok) {
        ++g_statPsCompiledOk;
        out.ditherPs = rec.ditherPs;
        out.paramReg = rec.paramReg;
        return true;
    }
    ++g_statPsCompiledFail;
    return false;
}

void resetLevelCaches() noexcept {
    g_activeTransitions.clear();
    g_taggedCountThisFrame = 0;
    g_bmArenaUsed = 0;
    g_framesSinceReset = 0;
    g_hasPrevInvZoom = false;
    g_hasPrevCamFwd = false;
    g_allowCullFadeIn = false;
    g_lastQpc = 0;
    resetDeviceCaches();
}

void resetDeviceCaches() noexcept {
    for (auto& kv : g_psCache) {
        if (kv.second.ditherPs) {
            kv.second.ditherPs->Release();
            kv.second.ditherPs = nullptr;
        }
    }
    g_psCache.clear();
}

void logStats(LodFadeLogFn logFn) {
    if (!logFn) return;
    if (!g_enabled && std::fabs(g_lodScale - 1.0f) <= 1e-4f) return;
    logFn("lod_fade stats: enabled=%d dur_ms=%d lod_scale=%.2f sm_starts=%llu bm_starts=%llu "
          "cull_fade_ins=%llu reversals=%llu zoom_snaps=%llu dual_draws=%llu max_concurrent=%u "
          "entries_tagged=%llu ps_ok=%llu ps_fail=%llu",
          g_enabled ? 1 : 0,
          static_cast<int>(g_durationSec * 1000.0f + 0.5f),
          static_cast<double>(g_lodScale),
          static_cast<unsigned long long>(g_statSmStarts),
          static_cast<unsigned long long>(g_statBmStarts),
          static_cast<unsigned long long>(g_statCullFadeIns),
          static_cast<unsigned long long>(g_statReversals),
          static_cast<unsigned long long>(g_statZoomSnaps),
          static_cast<unsigned long long>(g_statDualDraws),
          static_cast<unsigned>(g_statMaxConcurrent),
          static_cast<unsigned long long>(g_statEntriesTagged),
          static_cast<unsigned long long>(g_statPsCompiledOk),
          static_cast<unsigned long long>(g_statPsCompiledFail));
}

} // namespace propti::lodfade
