#include "ra_instancing.h"
#include "ra_internal.h"
#include "lod_fade_opt.h"

#include <algorithm>
#include <cstring>

namespace propti {

namespace {

constexpr DWORD kVs30Version = 0xFFFE0300u;

inline uint32_t decodeRegType(DWORD token) {
    return ((token & D3DSP_REGTYPE_MASK) >> D3DSP_REGTYPE_SHIFT) |
           ((token & D3DSP_REGTYPE_MASK2) >> D3DSP_REGTYPE_SHIFT2);
}

inline uint32_t decodeRegNum(DWORD token) {
    return token & D3DSP_REGNUM_MASK;
}

inline bool opcodeHasNoDst(uint32_t op) {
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

inline uint32_t matrixOpRows(uint32_t op) {
    switch (op) {
    case D3DSIO_M4x4: return 4u;
    case D3DSIO_M4x3: return 3u;
    case D3DSIO_M3x4: return 4u;
    case D3DSIO_M3x3: return 3u;
    case D3DSIO_M3x2: return 2u;
    default:          return 1u;
    }
}

} // namespace

bool buildInstancedVs(IDirect3DDevice9* dev,
                      IDirect3DVertexShader9* origVs,
                      const uint16_t* candidateCRegs,
                      size_t candidateCount,
                      InstancedVsProgram& out) {
    out.release();
    out.origVs = origVs;
    out.attempted = true;
    if (!dev || !origVs || !candidateCRegs || candidateCount == 0 || candidateCount > 12) {
        return false;
    }

    UINT byteSz = 0;
    if (FAILED(origVs->GetFunction(nullptr, &byteSz)) || byteSz < 16 || byteSz > 256 * 1024 || (byteSz & 3u) != 0) {
        return false;
    }
    const size_t dwordCount = byteSz / 4u;
    std::vector<DWORD> code(dwordCount);
    if (FAILED(origVs->GetFunction(code.data(), &byteSz))) {
        return false;
    }
    if (code[0] != kVs30Version) {
        return false;
    }

    bool isCandidate[256] = {};
    for (size_t i = 0; i < candidateCount; ++i) {
        if (candidateCRegs[i] < 256u) isCandidate[candidateCRegs[i]] = true;
    }

    uint32_t usedVRegMask = 0;
    uint32_t usedRRegMask = 0;
    uint32_t dclTexMask = 0;
    bool refCReg[256] = {};
    size_t lastDclEnd = 0;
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
            const DWORD usageTok = code[idx + 1];
            const DWORD dstTok = code[idx + 2];
            const uint32_t rt = decodeRegType(dstTok);
            const uint32_t rn = decodeRegNum(dstTok);
            if (rt == D3DSPR_INPUT) {
                if (rn < 16u) usedVRegMask |= (1u << rn);
                const uint32_t usage = (usageTok & D3DSP_DCL_USAGE_MASK) >> D3DSP_DCL_USAGE_SHIFT;
                const uint32_t uIdx = (usageTok & D3DSP_DCL_USAGEINDEX_MASK) >> D3DSP_DCL_USAGEINDEX_SHIFT;
                if (usage == D3DDECLUSAGE_TEXCOORD && uIdx < 16u) {
                    dclTexMask |= (1u << uIdx);
                }
            }
            lastDclEnd = idx + 1 + instLen;
            idx += 1 + instLen;
            continue;
        }

        if (op == D3DSIO_DEF || op == D3DSIO_DEFI || op == D3DSIO_DEFB) {
            if (op == D3DSIO_DEF && instLen >= 1) {
                const DWORD dstTok = code[idx + 1];
                if (decodeRegType(dstTok) == D3DSPR_CONST) {
                    const uint32_t rn = decodeRegNum(dstTok);
                    if (rn < 256u && isCandidate[rn]) return false;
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
            const bool isRel = (pt & D3DVS_ADDRMODE_RELATIVE) != 0;

            if (rt == D3DSPR_TEMP) {
                if (isRel) return false;
                if (rn < 32u) usedRRegMask |= (1u << rn);
            } else if (rt == D3DSPR_INPUT) {
                if (isRel) return false;
                if (rn < 16u) usedVRegMask |= (1u << rn);
            } else if (rt == D3DSPR_CONST && !isDst) {
                if (isRel) return false;
                const uint32_t span = (matRows > 1u && srcOrdinal == 1u) ? matRows : 1u;
                for (uint32_t s = 0; s < span; ++s) {
                    if (rn + s < 256u) refCReg[rn + s] = true;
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

    std::vector<uint16_t> activeCRegs;
    activeCRegs.reserve(candidateCount);
    for (size_t i = 0; i < candidateCount; ++i) {
        const uint16_t r = candidateCRegs[i];
        if (r < 256u && refCReg[r]) {
            if (std::find(activeCRegs.begin(), activeCRegs.end(), r) == activeCRegs.end()) {
                activeCRegs.push_back(r);
            }
        }
    }
    const size_t needed = activeCRegs.size();
    if (needed == 0 || needed > 12) return false;

    std::vector<uint8_t> freeV;
    freeV.reserve(needed);
    for (uint8_t v = 0; v < 16 && freeV.size() < needed; ++v) {
        if ((usedVRegMask & (1u << v)) == 0) freeV.push_back(v);
    }
    if (freeV.size() < needed) return false;

    int baseR = -1;
    for (int start = 0; start + static_cast<int>(needed) <= 32; ++start) {
        bool ok = true;
        for (size_t k = 0; k < needed; ++k) {
            if (usedRRegMask & (1u << (start + k))) {
                ok = false;
                break;
            }
        }
        if (ok) {
            baseR = start;
            break;
        }
    }
    if (baseR < 0) return false;

    std::vector<uint8_t> freeTc;
    freeTc.reserve(needed);
    for (int tc = 15; tc >= 0 && freeTc.size() < needed; --tc) {
        if ((dclTexMask & (1u << tc)) == 0) freeTc.push_back(static_cast<uint8_t>(tc));
    }
    if (freeTc.size() < needed) return false;
    std::reverse(freeTc.begin(), freeTc.end());

    int16_t cToR[256];
    for (int i = 0; i < 256; ++i) cToR[i] = -1;

    out.slots.resize(needed);
    uint32_t tcMask = 0;
    for (size_t k = 0; k < needed; ++k) {
        out.slots[k].vsReg = activeCRegs[k];
        out.slots[k].vReg = freeV[k];
        out.slots[k].rReg = static_cast<uint8_t>(baseR + static_cast<int>(k));
        out.slots[k].tcIndex = freeTc[k];
        cToR[activeCRegs[k]] = static_cast<int16_t>(out.slots[k].rReg);
        tcMask |= (1u << freeTc[k]);
    }
    out.strideBytes = static_cast<uint32_t>(needed * 16u);
    out.usedTexCoordMask = tcMask;

    std::vector<DWORD> dst;
    dst.reserve(dwordCount + needed * 6u + 4u);
    dst.push_back(kVs30Version);

    bool dclsInserted = false;
    bool movsInserted = false;

    auto emitNewDcls = [&]() {
        if (dclsInserted) return;
        dclsInserted = true;
        for (const auto& sl : out.slots) {
            dst.push_back(D3DSIO_DCL | (2u << D3DSI_INSTLENGTH_SHIFT));
            dst.push_back(0x80000000u |
                          (static_cast<DWORD>(D3DDECLUSAGE_TEXCOORD) << D3DSP_DCL_USAGE_SHIFT) |
                          (static_cast<DWORD>(sl.tcIndex) << D3DSP_DCL_USAGEINDEX_SHIFT));
            dst.push_back(0x80000000u |
                          (static_cast<DWORD>(D3DSPR_INPUT) << D3DSP_REGTYPE_SHIFT) |
                          D3DSP_WRITEMASK_ALL |
                          static_cast<DWORD>(sl.vReg));
        }
    };

    auto emitInitMovs = [&]() {
        if (movsInserted) return;
        movsInserted = true;
        for (const auto& sl : out.slots) {
            dst.push_back(D3DSIO_MOV | (2u << D3DSI_INSTLENGTH_SHIFT));
            dst.push_back(0x80000000u |
                          (static_cast<DWORD>(D3DSPR_TEMP) << D3DSP_REGTYPE_SHIFT) |
                          D3DSP_WRITEMASK_ALL |
                          static_cast<DWORD>(sl.rReg));
            dst.push_back(0x80000000u |
                          (static_cast<DWORD>(D3DSPR_INPUT) << D3DSP_REGTYPE_SHIFT) |
                          D3DVS_NOSWIZZLE |
                          static_cast<DWORD>(sl.vReg));
        }
    };

    idx = 1;
    while (idx < dwordCount) {
        const DWORD tok = code[idx];
        const uint32_t op = tok & D3DSI_OPCODE_MASK;
        if (op == D3DSIO_END) {
            dst.push_back(tok);
            break;
        }
        if (op == D3DSIO_COMMENT) {
            const size_t commentDwords = (tok >> D3DSI_COMMENTSIZE_SHIFT) & 0x7FFFu;
            idx += 1 + commentDwords;
            continue;
        }

        const size_t instLen = (tok & D3DSI_INSTLENGTH_MASK) >> D3DSI_INSTLENGTH_SHIFT;
        if (op == D3DSIO_DCL) {
            for (size_t k = 0; k <= instLen; ++k) dst.push_back(code[idx + k]);
            idx += 1 + instLen;
            if (idx == lastDclEnd) emitNewDcls();
            continue;
        }
        if (op == D3DSIO_DEF || op == D3DSIO_DEFI || op == D3DSIO_DEFB) {
            for (size_t k = 0; k <= instLen; ++k) dst.push_back(code[idx + k]);
            idx += 1 + instLen;
            continue;
        }

        if (!dclsInserted) emitNewDcls();
        if (!movsInserted) emitInitMovs();

        dst.push_back(tok);
        const bool noDst = opcodeHasNoDst(op);
        const bool predicated = (tok & D3DSHADER_INSTRUCTION_PREDICATED) != 0;
        const uint32_t matRows = matrixOpRows(op);

        size_t p = 0;
        uint32_t srcOrdinal = 0;
        while (p < instLen) {
            DWORD pt = code[idx + 1 + p];
            const uint32_t rt = decodeRegType(pt);
            const uint32_t rn = decodeRegNum(pt);
            const bool isDst = (!noDst && p == 0);
            const bool isRel = (pt & D3DVS_ADDRMODE_RELATIVE) != 0;

            if (rt == D3DSPR_CONST && !isDst && rn < 256u) {
                if (matRows > 1u && srcOrdinal == 1u) {
                    bool anyMapped = false;
                    for (uint32_t s = 0; s < matRows; ++s) {
                        if (rn + s < 256u && cToR[rn + s] >= 0) {
                            anyMapped = true;
                            break;
                        }
                    }
                    if (anyMapped) {
                        if (cToR[rn] < 0) {
                            out.release();
                            out.attempted = true;
                            return false;
                        }
                        for (uint32_t s = 1; s < matRows; ++s) {
                            if (rn + s >= 256u || cToR[rn + s] != cToR[rn] + static_cast<int16_t>(s)) {
                                out.release();
                                out.attempted = true;
                                return false;
                            }
                        }
                        pt = (pt & ~(D3DSP_REGTYPE_MASK | D3DSP_REGTYPE_MASK2 | D3DSP_REGNUM_MASK)) |
                             (static_cast<DWORD>(D3DSPR_TEMP) << D3DSP_REGTYPE_SHIFT) |
                             static_cast<DWORD>(cToR[rn]);
                    }
                } else if (cToR[rn] >= 0) {
                    pt = (pt & ~(D3DSP_REGTYPE_MASK | D3DSP_REGTYPE_MASK2 | D3DSP_REGNUM_MASK)) |
                         (static_cast<DWORD>(D3DSPR_TEMP) << D3DSP_REGTYPE_SHIFT) |
                         static_cast<DWORD>(cToR[rn]);
                }
            }
            dst.push_back(pt);

            if (!isDst && !(predicated && rt == D3DSPR_PREDICATE)) {
                ++srcOrdinal;
            }
            ++p;
            if (isRel) {
                dst.push_back(code[idx + 1 + p]);
                ++p;
            }
        }
        idx += 1 + instLen;
    }

    IDirect3DVertexShader9* created = nullptr;
    if (FAILED(dev->CreateVertexShader(dst.data(), &created)) || !created) {
        out.release();
        out.attempted = true;
        return false;
    }

    out.instVs = created;
    out.valid = true;
    return true;
}

void InstDeclCache::rebuildHash(size_t newCap) {
    if (newCap < 512u) newCap = 512u;
    // Ensure power of two
    size_t cap = 512u;
    while (cap < newCap) cap <<= 1;
    hashIdx.assign(cap, 0u);
    const size_t mask = cap - 1u;
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        size_t h = static_cast<size_t>(
            ((reinterpret_cast<uintptr_t>(e.origDecl) ^ (reinterpret_cast<uintptr_t>(e.instVs) * 2654435761u)) >> 4)) & mask;
        while (hashIdx[h] != 0u) {
            h = (h + 1u) & mask;
        }
        hashIdx[h] = static_cast<uint32_t>(i + 1u);
    }
}

void InstDeclCache::invalidateForVs(IDirect3DVertexShader9* deadVs) {
    if (!deadVs) return;
    if (lastInstVs == deadVs) {
        lastOrigDecl = nullptr;
        lastInstVs = nullptr;
        lastInstDecl = nullptr;
        lastInstStream = 0;
    }
    bool removedAny = false;
    size_t writeIdx = 0;
    for (size_t i = 0; i < entries.size(); ++i) {
        if (entries[i].instVs == deadVs) {
            if (entries[i].instDecl) entries[i].instDecl->Release();
            if (entries[i].origDecl) entries[i].origDecl->Release();
            removedAny = true;
        } else {
            if (writeIdx != i) entries[writeIdx] = entries[i];
            ++writeIdx;
        }
    }
    if (removedAny) {
        entries.resize(writeIdx);
        if (!hashIdx.empty()) {
            rebuildHash(hashIdx.size());
        }
    }
}

IDirect3DVertexDeclaration9* InstDeclCache::getOrCreate(IDirect3DDevice9* dev,
                                                        IDirect3DVertexDeclaration9* origDecl,
                                                        const InstancedVsProgram& prog,
                                                        uint8_t& outInstStream) {
    if (!dev || !origDecl || !prog.valid || !prog.instVs) return nullptr;

    // 1-slot MRU fast hit
    if (__builtin_expect(origDecl == lastOrigDecl && prog.instVs == lastInstVs && lastInstDecl != nullptr, 1)) {
        outInstStream = lastInstStream;
        return lastInstDecl;
    }

    if (!hashIdx.empty()) {
        const size_t mask = hashIdx.size() - 1u;
        const size_t hSlot = static_cast<size_t>(
            ((reinterpret_cast<uintptr_t>(origDecl) ^ (reinterpret_cast<uintptr_t>(prog.instVs) * 2654435761u)) >> 4)) & mask;
        for (size_t probe = 0u; probe < hashIdx.size(); ++probe) {
            const uint32_t idx1 = hashIdx[(hSlot + probe) & mask];
            if (idx1 == 0u) break;
            const auto& e = entries[idx1 - 1u];
            if (e.origDecl == origDecl && e.instVs == prog.instVs) {
                lastOrigDecl = e.origDecl;
                lastInstVs = e.instVs;
                lastInstDecl = e.instDecl;
                lastInstStream = e.instStream;
                outInstStream = e.instStream;
                return e.instDecl;
            }
        }
    }

    D3DVERTEXELEMENT9 elems[MAXD3DDECLLENGTH + 1];
    UINT num = 0;
    if (FAILED(origDecl->GetDeclaration(elems, &num)) || num == 0 || num > MAXD3DDECLLENGTH) {
        return nullptr;
    }

    uint32_t baseCount = 0;
    uint32_t usedStreams = 0;
    uint32_t maxUsedStream = 0;
    uint32_t usedTex = 0;
    for (UINT i = 0; i < num; ++i) {
        if (elems[i].Stream == 0xFF) break;
        ++baseCount;
        if (elems[i].Stream < 16) {
            usedStreams |= (1u << elems[i].Stream);
            if (elems[i].Stream > maxUsedStream) maxUsedStream = elems[i].Stream;
        }
        if (elems[i].Usage == D3DDECLUSAGE_TEXCOORD && elems[i].UsageIndex < 16) {
            usedTex |= (1u << elems[i].UsageIndex);
        }
    }

    if ((usedTex & prog.usedTexCoordMask) != 0) {
        return nullptr;
    }

    // Pick the highest unused stream strictly above all geometry streams (typically stream 15
    // on SM 3.0 GPUs). This guarantees ascending Stream order in D3DVERTEXELEMENT9[] and avoids
    // colliding with RendDX9 StateManager's cached geometry streams (StaticMesh 0..5, Terrain 0..2).
    uint8_t instStream = 0xFF;
    const uint32_t maxStreams = std::min<uint32_t>(16u, ra::g_instMaxStreams);
    for (int s = static_cast<int>(maxStreams) - 1; s > static_cast<int>(maxUsedStream); --s) {
        if ((usedStreams & (1u << static_cast<uint32_t>(s))) == 0) {
            instStream = static_cast<uint8_t>(s);
            break;
        }
    }
    if (instStream == 0xFF) return nullptr;
    if (baseCount + prog.slots.size() + 1 > MAXD3DDECLLENGTH) return nullptr;

    D3DVERTEXELEMENT9 merged[MAXD3DDECLLENGTH + 1];
    std::memcpy(merged, elems, baseCount * sizeof(D3DVERTEXELEMENT9));
    uint32_t outIdx = baseCount;
    for (size_t k = 0; k < prog.slots.size(); ++k) {
        D3DVERTEXELEMENT9& ve = merged[outIdx++];
        ve.Stream = instStream;
        ve.Offset = static_cast<WORD>(k * 16u);
        ve.Type = D3DDECLTYPE_FLOAT4;
        ve.Method = D3DDECLMETHOD_DEFAULT;
        ve.Usage = D3DDECLUSAGE_TEXCOORD;
        ve.UsageIndex = prog.slots[k].tcIndex;
    }
    merged[outIdx++] = D3DDECL_END();

    IDirect3DVertexDeclaration9* created = nullptr;
    if (FAILED(dev->CreateVertexDeclaration(merged, &created)) || !created) {
        return nullptr;
    }

    origDecl->AddRef();
    entries.push_back(Entry{origDecl, prog.instVs, created, instStream});
    if (hashIdx.empty() || (entries.size() * 10u) >= (hashIdx.size() * 6u)) {
        rebuildHash(hashIdx.empty() ? 512u : hashIdx.size() * 2u);
    } else {
        const size_t mask = hashIdx.size() - 1u;
        size_t h = static_cast<size_t>(
            ((reinterpret_cast<uintptr_t>(origDecl) ^ (reinterpret_cast<uintptr_t>(prog.instVs) * 2654435761u)) >> 4)) & mask;
        while (hashIdx[h] != 0u) {
            h = (h + 1u) & mask;
        }
        hashIdx[h] = static_cast<uint32_t>(entries.size());
    }
    lastOrigDecl = origDecl;
    lastInstVs = prog.instVs;
    lastInstDecl = created;
    lastInstStream = instStream;
    outInstStream = instStream;
    return created;
}

void InstDeclCache::releaseAll() {
    for (auto& e : entries) {
        if (e.instDecl) e.instDecl->Release();
        if (e.origDecl) e.origDecl->Release();
    }
    entries.clear();
    hashIdx.clear();
    lastOrigDecl = nullptr;
    lastInstVs = nullptr;
    lastInstDecl = nullptr;
    lastInstStream = 0;
}

void* InstanceBufferRing::map(IDirect3DDevice9* dev, uint32_t bytes, uint32_t& outByteOffset) {
    if (!dev || bytes == 0 || bytes > kCapacityBytes) return nullptr;

    if (vb && ownerDev != dev) {
        release();
    }
    if (!vb) {
        if (FAILED(dev->CreateVertexBuffer(kCapacityBytes,
                                           D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY,
                                           0,
                                           D3DPOOL_DEFAULT,
                                           &vb,
                                           nullptr)) || !vb) {
            vb = nullptr;
            ownerDev = nullptr;
            return nullptr;
        }
        ownerDev = dev;
        writeOffset = 0;
    }

    const uint32_t alignedOffset = (writeOffset + 15u) & ~15u;
    const bool needDiscard = (writeOffset == 0u) || (alignedOffset + bytes > kCapacityBytes);
    const uint32_t lockOffset = needDiscard ? 0u : alignedOffset;
    const uint32_t lockBytes = needDiscard ? 0u : bytes; // 0,0 full-buffer discard avoids partial-rename driver quirks
    const DWORD flags = needDiscard ? D3DLOCK_DISCARD : D3DLOCK_NOOVERWRITE;

    void* ptr = nullptr;
    if (FAILED(vb->Lock(lockOffset, lockBytes, &ptr, flags)) || !ptr) {
        return nullptr;
    }
    if (needDiscard && writeOffset != 0u) {
        ++discards;
    }
    outByteOffset = lockOffset;
    writeOffset = lockOffset + bytes;
    ++locks;
    return ptr;
}

void InstanceBufferRing::unmap() {
    if (vb) {
        vb->Unlock();
    }
}

void InstanceBufferRing::release() {
    if (vb) {
        vb->Release();
        vb = nullptr;
    }
    ownerDev = nullptr;
    writeOffset = 0;
}

// ---------------------------------------------------------------------------
// Instanced walkNear orchestration (propti::ra)
// ---------------------------------------------------------------------------

namespace ra {

bool g_optInstancing = false;
bool g_instCapsChecked = false;
bool g_instCapsOk = false;
uint32_t g_instMaxStreams = 16u;
InstDeclCache g_instDeclCache;
InstanceBufferRing g_instVbRing;
uint64_t g_statInstShadersBuilt = 0;
uint64_t g_statInstShadersFailed = 0;
uint64_t g_statInstBatches = 0;
uint64_t g_statInstInstances = 0;
uint64_t g_statInstDrawsSaved = 0;
uint64_t g_statInstFallbacks = 0;

static std::vector<InstSortEntry> g_instBucketBuf;
static std::vector<InstBucketRange> g_instBucketRanges;

static inline uint64_t fastMixU64(uint64_t h, uint64_t v) noexcept {
    h ^= v;
    h *= 11400714819323198485ULL;
    return h ^ (h >> 33);
}

// Non-pointlight PS_Leaf (rashaderleaf.fx) reads only Lights[0].color (f[6..9]);
// Lights[0].dir is consumed solely in VS_Leaf (promoted to Stream N per instance).
static inline uint64_t mixLightPsFields(uint64_t h, const float* f, uint16_t psCount) noexcept {
    if (!f) return fastMixU64(h, 0ULL);
    uint64_t lo, hi;
    // color (f[6..9])
    std::memcpy(&lo, f + 6, 8);
    std::memcpy(&hi, f + 8, 8);
    h = fastMixU64(fastMixU64(h, lo), hi);
    if (psCount >= 4u) {
        // specularColor (f[10..13])
        std::memcpy(&lo, f + 10, 8);
        std::memcpy(&hi, f + 12, 8);
        h = fastMixU64(fastMixU64(h, lo), hi);
    }
    if (psCount >= 5u) {
        // attenuation (f[14])
        uint32_t att;
        std::memcpy(&att, f + 14, 4);
        h = fastMixU64(h, att);
    }
    return h;
}

static inline uint64_t computeInstBatchKey(const PassPlan* plan,
                                           RenderQueueEntryRaw* e,
                                           uint8_t* globalConstBlk) noexcept {
    using namespace proffsets::renddx9;
    uint64_t h = 0x9E3779B97F4A7C15ULL;
    uint8_t* blocks[5];
    fillEntryBlocks(blocks, e, globalConstBlk);

    for (const DirectOp& op : plan->instanceFallbackOps) {
        uint8_t* blk = blocks[op.blockIdx];
        if (!blk) continue;
        const uint8_t* payload = blk + op.byteOffset + 4;
        uint64_t v = (op.kind == HolderKind::RenderStateBool)
            ? ((*payload != 0) ? 1ULL : 0ULL)
            : static_cast<uint32_t>(*reinterpret_cast<const int32_t*>(payload));
        h = fastMixU64(h, (static_cast<uint64_t>(op.u.rs.rsD3dState) << 32) | v);
    }

    for (const DirectOp& op : plan->instBatchSharedOps) {
        uint8_t* blk = blocks[op.blockIdx];
        if (!blk) continue;
        const uint8_t* payload = blk + op.byteOffset + 4;
        switch (op.kind) {
        case HolderKind::Texture: {
            void* tex = *reinterpret_cast<void* const*>(payload);
            h = fastMixU64(h, reinterpret_cast<uintptr_t>(tex));
            break;
        }
        case HolderKind::EngineTexture: {
            const uint8_t* engTex = *reinterpret_cast<const uint8_t* const*>(payload);
            void* tex = engTex ? *reinterpret_cast<void* const*>(engTex + kEngineTex_BaseTexOff) : nullptr;
            h = fastMixU64(h, reinterpret_cast<uintptr_t>(tex));
            break;
        }
        case HolderKind::Vec4: {
            uint64_t lo, hi;
            std::memcpy(&lo, payload, 8);
            std::memcpy(&hi, payload + 8, 8);
            h = fastMixU64(fastMixU64(h, lo), hi);
            break;
        }
        case HolderKind::Float:
        case HolderKind::FloatSplat: {
            uint32_t v;
            std::memcpy(&v, payload, 4);
            h = fastMixU64(h, v);
            break;
        }
        case HolderKind::LightRecordPtr: {
            const float* f = *reinterpret_cast<const float* const*>(payload);
            h = mixLightPsFields(h, f, op.psCount);
            break;
        }
        default:
            break;
        }
    }

    if (plan->instStmPsFixup.active) {
        uint8_t* blk = blocks[plan->instStmPsFixup.lightsBlockIdx];
        if (blk) {
            const float* f = *reinterpret_cast<const float* const*>(
                blk + plan->instStmPsFixup.lightsByteOffset + 4);
            h = mixLightPsFields(h, f, plan->instStmPsFixup.lightsPsCount);
        }
    }
    return h;
}

static inline void uploadInstBatchSharedState(IDirect3DDevice9* dev,
                                              ID3DXEffect* eff,
                                              const PassPlan* plan,
                                              RenderQueueEntryRaw* e,
                                              uint8_t* globalConstBlk,
                                              bool& ioWorldPsUploaded,
                                              bool& ioLightsPsUploaded,
                                              uint32_t ioLastLightKey[9]) {
    if (!plan->instBatchSharedOps.empty()) {
        executeDirectOps(dev, eff, e,
                         plan->instBatchSharedOps.data(),
                         static_cast<uint32_t>(plan->instBatchSharedOps.size()),
                         nullptr, globalConstBlk, false);
    }
    if (plan->instStmPsFixup.active) {
        const auto& fx = plan->instStmPsFixup;
        if (!ioWorldPsUploaded) {
            alignas(16) static constexpr float kIdentity4x4[16] = {
                1.0f, 0.0f, 0.0f, 0.0f,
                0.0f, 1.0f, 0.0f, 0.0f,
                0.0f, 0.0f, 1.0f, 0.0f,
                0.0f, 0.0f, 0.0f, 1.0f
            };
            dev->SetPixelShaderConstantF(static_cast<UINT>(fx.worldPsReg), kIdentity4x4, fx.worldPsCount);
            if (g_profileEnabled) ++g_statConstWrites;
            ioWorldPsUploaded = true;
        }

        uint8_t* blocks[5];
        fillEntryBlocks(blocks, e, globalConstBlk);
        uint8_t* wBlk = blocks[fx.worldBlockIdx];
        uint8_t* lBlk = blocks[fx.lightsBlockIdx];
        if (wBlk && lBlk) {
            const float* f = *reinterpret_cast<const float* const*>(lBlk + fx.lightsByteOffset + 4);
            if (f) {
                const uint32_t keyDwords = (fx.lightsPsCount >= 5u) ? 9u
                                         : (fx.lightsPsCount >= 4u) ? 8u : 4u;
                uint32_t diff = 0u;
                if (ioLightsPsUploaded) {
                    for (uint32_t i = 0; i < keyDwords; ++i) {
                        uint32_t cur;
                        std::memcpy(&cur, f + 6 + i, 4);
                        diff |= (cur ^ ioLastLightKey[i]);
                    }
                } else {
                    diff = 1u;
                }
                if (diff != 0u) {
                    const float* m = reinterpret_cast<const float*>(wBlk + fx.worldByteOffset + 4);
                    const float dx = f[3], dy = f[4], dz = f[5];
                    float wx, wy, wz;
                    if (fx.worldPsTranspose) {
                        wx = dx * m[0] + dy * m[4] + dz * m[8];
                        wy = dx * m[1] + dy * m[5] + dz * m[9];
                        wz = dx * m[2] + dy * m[6] + dz * m[10];
                    } else {
                        wx = dx * m[0] + dy * m[1] + dz * m[2];
                        wy = dx * m[4] + dy * m[5] + dz * m[6];
                        wz = dx * m[8] + dy * m[9] + dz * m[10];
                    }
                    alignas(16) float lregs[5][4] = {};
                    lregs[1][0] = wx;   lregs[1][1] = wy;   lregs[1][2] = wz;   lregs[1][3] = 0.0f;
                    lregs[2][0] = f[6]; lregs[2][1] = f[7]; lregs[2][2] = f[8]; lregs[2][3] = f[9];
                    if (fx.lightsPsCount >= 4) {
                        lregs[3][0] = f[10]; lregs[3][1] = f[11]; lregs[3][2] = f[12]; lregs[3][3] = f[13];
                    }
                    if (fx.lightsPsCount >= 5) {
                        lregs[4][0] = f[14];
                    }
                    dev->SetPixelShaderConstantF(static_cast<UINT>(fx.lightsPsReg), &lregs[0][0], fx.lightsPsCount);
                    if (g_profileEnabled) ++g_statConstWrites;
                    for (uint32_t i = 0; i < keyDwords; ++i) {
                        std::memcpy(&ioLastLightKey[i], f + 6 + i, 4);
                    }
                    ioLightsPsUploaded = true;
                    g_lastDirectLightsRegs = 0; // Synthetic world-space sun dir
                } else {
                    if (g_profileEnabled) ++g_statConstSkipped;
                }
            }
        }
    }
}

template <bool AlignedDst>
static inline void storeFloat4(float* dst, __m128 v) noexcept {
    if constexpr (AlignedDst) _mm_store_ps(dst, v);
    else                      _mm_storeu_ps(dst, v);
}

template <bool AlignedDst>
static void packInstancesToVbImpl(float* dstBase,
                                  uint32_t strideFloats,
                                  const std::vector<InstPackStep>& steps,
                                  InstFastPackKind fastPack,
                                  const InstSortEntry* entries,
                                  uint32_t count,
                                  uint8_t* globalConstBlk) noexcept {
    const InstPackStep* stepArr = steps.data();
    const size_t nSteps = steps.size();

    // Pre-validated fast paths for the dominant StaticMesh, Trunk, and Leaf layouts.
    if (fastPack == InstFastPackKind::Stm28) {
        const uint32_t off0 = stepArr[0].byteOffset + 4u;
        const uint32_t off1 = stepArr[1].byteOffset + 4u;
        for (uint32_t i = 0; i < count; ++i) {
            if (i + 2u < count) {
                RenderQueueEntryRaw* ne = entries[i + 2u].e;
                __builtin_prefetch(ne, 0, 1);
                if (ne->objectParameters) __builtin_prefetch(ne->objectParameters, 0, 1);
            }
            const auto* blk = static_cast<const uint8_t*>(entries[i].e->objectParameters);
            float* const out = dstBase + static_cast<size_t>(i) * 28u;
            if (!blk) {
                std::memset(out, 0, 28u * sizeof(float));
                continue;
            }
            if constexpr (AlignedDst) {
                transpose4x4Aligned(reinterpret_cast<const float*>(blk + off0), out);
                transpose4x3Aligned(reinterpret_cast<const float*>(blk + off1), out + 16);
            } else {
                transpose4x4(reinterpret_cast<const float*>(blk + off0), out);
                transpose4x3(reinterpret_cast<const float*>(blk + off1), out + 16);
            }
        }
        return;
    }
    if (fastPack == InstFastPackKind::Stm32) {
        const uint32_t off0 = stepArr[0].byteOffset + 4u;
        const uint32_t off1 = stepArr[1].byteOffset + 4u;
        const uint32_t off2 = stepArr[2].byteOffset + 4u;
        for (uint32_t i = 0; i < count; ++i) {
            if (i + 2u < count) {
                RenderQueueEntryRaw* ne = entries[i + 2u].e;
                __builtin_prefetch(ne, 0, 1);
                if (ne->objectParameters) __builtin_prefetch(ne->objectParameters, 0, 1);
            }
            const auto* blk = static_cast<const uint8_t*>(entries[i].e->objectParameters);
            float* const out = dstBase + static_cast<size_t>(i) * 32u;
            if (!blk) {
                std::memset(out, 0, 32u * sizeof(float));
                continue;
            }
            if constexpr (AlignedDst) {
                transpose4x4Aligned(reinterpret_cast<const float*>(blk + off0), out);
                transpose4x3Aligned(reinterpret_cast<const float*>(blk + off1), out + 16);
            } else {
                transpose4x4(reinterpret_cast<const float*>(blk + off0), out);
                transpose4x3(reinterpret_cast<const float*>(blk + off1), out + 16);
            }
            storeFloat4<AlignedDst>(out + 28, _mm_loadu_ps(reinterpret_cast<const float*>(blk + off2)));
        }
        return;
    }
    if (fastPack == InstFastPackKind::Mat4PairLight) {
        const uint32_t off0 = stepArr[0].byteOffset + 4u;
        const uint32_t off1 = stepArr[1].byteOffset + 4u;
        bool hasWind = false;
        uint32_t windOff = 0;
        uint16_t windDst = 0;
        uint8_t lightBlkIdx = 0;
        uint32_t lightOff = 0;
        int32_t posDst = -1, dirDst = -1, colDst = -1;
        for (size_t s = 2; s < nSteps; ++s) {
            const InstPackStep& st = stepArr[s];
            switch (st.kind) {
            case InstPackKind::FloatSplat:
                hasWind = true;
                windOff = st.byteOffset + 4u;
                windDst = st.dstFloats;
                break;
            case InstPackKind::LightPos:
                lightBlkIdx = st.blockIdx;
                lightOff = st.byteOffset + 4u;
                posDst = static_cast<int32_t>(st.dstFloats);
                break;
            case InstPackKind::LightDir:
                lightBlkIdx = st.blockIdx;
                lightOff = st.byteOffset + 4u;
                dirDst = static_cast<int32_t>(st.dstFloats);
                break;
            case InstPackKind::LightColor:
                lightBlkIdx = st.blockIdx;
                lightOff = st.byteOffset + 4u;
                colDst = static_cast<int32_t>(st.dstFloats);
                break;
            default:
                break;
            }
        }
        const bool lightFromLighting = (lightBlkIdx == 3u);
        for (uint32_t i = 0; i < count; ++i) {
            if (i + 2u < count) {
                RenderQueueEntryRaw* ne = entries[i + 2u].e;
                __builtin_prefetch(ne, 0, 1);
                if (ne->objectParameters) __builtin_prefetch(ne->objectParameters, 0, 1);
                if (lightFromLighting) __builtin_prefetch(ne->lighting, 0, 1);
            }
            RenderQueueEntryRaw* e = entries[i].e;
            const auto* objBlk = static_cast<const uint8_t*>(e->objectParameters);
            float* const out = dstBase + static_cast<size_t>(i) * strideFloats;
            if (objBlk) {
                if constexpr (AlignedDst) {
                    transpose4x4Aligned(reinterpret_cast<const float*>(objBlk + off0), out);
                    transpose4x3Aligned(reinterpret_cast<const float*>(objBlk + off1), out + 16);
                } else {
                    transpose4x4(reinterpret_cast<const float*>(objBlk + off0), out);
                    transpose4x3(reinterpret_cast<const float*>(objBlk + off1), out + 16);
                }
                if (hasWind) {
                    const float w = *reinterpret_cast<const float*>(objBlk + windOff);
                    storeFloat4<AlignedDst>(out + windDst, _mm_set1_ps(w));
                }
            } else {
                std::memset(out, 0, 28u * sizeof(float));
                if (hasWind) storeFloat4<AlignedDst>(out + windDst, _mm_setzero_ps());
            }
            const uint8_t* lightBlk = lightFromLighting ? e->lighting : objBlk;
            const float* f = lightBlk
                ? *reinterpret_cast<const float* const*>(lightBlk + lightOff)
                : nullptr;
            if (f) {
                if (posDst >= 0) storeFloat4<AlignedDst>(out + posDst, _mm_set_ps(0.0f, f[2], f[1], f[0]));
                if (dirDst >= 0) storeFloat4<AlignedDst>(out + dirDst, _mm_set_ps(0.0f, f[5], f[4], f[3]));
                if (colDst >= 0) storeFloat4<AlignedDst>(out + colDst, _mm_loadu_ps(f + 6));
            } else {
                const __m128 z = _mm_setzero_ps();
                if (posDst >= 0) storeFloat4<AlignedDst>(out + posDst, z);
                if (dirDst >= 0) storeFloat4<AlignedDst>(out + dirDst, z);
                if (colDst >= 0) storeFloat4<AlignedDst>(out + colDst, z);
            }
        }
        return;
    }

    for (uint32_t i = 0; i < count; ++i) {
        if (i + 2u < count) {
            RenderQueueEntryRaw* ne = entries[i + 2u].e;
            __builtin_prefetch(ne, 0, 1);
            if (ne->objectParameters) __builtin_prefetch(ne->objectParameters, 0, 1);
        }
        RenderQueueEntryRaw* e = entries[i].e;
        uint8_t* blocks[5];
        fillEntryBlocks(blocks, e, globalConstBlk);
        float* const out = dstBase + static_cast<size_t>(i) * strideFloats;

        for (size_t s = 0; s < nSteps; ++s) {
            const InstPackStep& st = stepArr[s];
            uint8_t* blk = blocks[st.blockIdx];
            float* dst = out + st.dstFloats;
            if (!blk) {
                size_t zeroBytes = 16;
                switch (st.kind) {
                case InstPackKind::Mat4T4:
                case InstPackKind::Mat4Raw4:
                    zeroBytes = 64;
                    break;
                case InstPackKind::Mat4T3:
                case InstPackKind::Mat4Raw3:
                    zeroBytes = 48;
                    break;
                default:
                    zeroBytes = 16;
                    break;
                }
                std::memset(dst, 0, zeroBytes);
                continue;
            }
            const uint8_t* payload = blk + st.byteOffset + 4;
            switch (st.kind) {
            case InstPackKind::Mat4T4: {
                if constexpr (AlignedDst) transpose4x4Aligned(reinterpret_cast<const float*>(payload), dst);
                else                      transpose4x4(reinterpret_cast<const float*>(payload), dst);
                break;
            }
            case InstPackKind::Mat4T3: {
                if constexpr (AlignedDst) transpose4x3Aligned(reinterpret_cast<const float*>(payload), dst);
                else                      transpose4x3(reinterpret_cast<const float*>(payload), dst);
                break;
            }
            case InstPackKind::Mat4Raw4: {
                const float* m = reinterpret_cast<const float*>(payload);
                storeFloat4<AlignedDst>(dst + 0,  _mm_loadu_ps(m + 0));
                storeFloat4<AlignedDst>(dst + 4,  _mm_loadu_ps(m + 4));
                storeFloat4<AlignedDst>(dst + 8,  _mm_loadu_ps(m + 8));
                storeFloat4<AlignedDst>(dst + 12, _mm_loadu_ps(m + 12));
                break;
            }
            case InstPackKind::Mat4Raw3: {
                const float* m = reinterpret_cast<const float*>(payload);
                storeFloat4<AlignedDst>(dst + 0, _mm_loadu_ps(m + 0));
                storeFloat4<AlignedDst>(dst + 4, _mm_loadu_ps(m + 4));
                storeFloat4<AlignedDst>(dst + 8, _mm_loadu_ps(m + 8));
                break;
            }
            case InstPackKind::Mat4RowT: {
                const float* m = reinterpret_cast<const float*>(payload);
                const uint8_t r = st.rowIdx;
                storeFloat4<AlignedDst>(dst, _mm_set_ps(m[r + 12], m[r + 8], m[r + 4], m[r]));
                break;
            }
            case InstPackKind::Mat4RowRaw: {
                const float* m = reinterpret_cast<const float*>(payload) + static_cast<size_t>(st.rowIdx) * 4u;
                storeFloat4<AlignedDst>(dst, _mm_loadu_ps(m));
                break;
            }
            case InstPackKind::Vec4: {
                storeFloat4<AlignedDst>(dst, _mm_loadu_ps(reinterpret_cast<const float*>(payload)));
                break;
            }
            case InstPackKind::FloatSplat: {
                const float v = *reinterpret_cast<const float*>(payload);
                storeFloat4<AlignedDst>(dst, _mm_set1_ps(v));
                break;
            }
            case InstPackKind::LightPos: {
                const float* f = *reinterpret_cast<const float* const*>(payload);
                storeFloat4<AlignedDst>(dst, f ? _mm_set_ps(0.0f, f[2], f[1], f[0]) : _mm_setzero_ps());
                break;
            }
            case InstPackKind::LightDir: {
                const float* f = *reinterpret_cast<const float* const*>(payload);
                storeFloat4<AlignedDst>(dst, f ? _mm_set_ps(0.0f, f[5], f[4], f[3]) : _mm_setzero_ps());
                break;
            }
            case InstPackKind::LightColor: {
                const float* f = *reinterpret_cast<const float* const*>(payload);
                storeFloat4<AlignedDst>(dst, f ? _mm_loadu_ps(f + 6) : _mm_setzero_ps());
                break;
            }
            }
        }
    }
}

static inline void packInstancesToVb(float* dstBase,
                                     uint32_t strideFloats,
                                     const std::vector<InstPackStep>& steps,
                                     InstFastPackKind fastPack,
                                     const InstSortEntry* entries,
                                     uint32_t count,
                                     uint8_t* globalConstBlk) noexcept {
    // strideFloats and step.dstFloats are always multiples of 4 floats (16B).
    if (__builtin_expect((reinterpret_cast<uintptr_t>(dstBase) & 15u) == 0u, 1)) {
        packInstancesToVbImpl<true>(dstBase, strideFloats, steps, fastPack, entries, count, globalConstBlk);
    } else {
        packInstancesToVbImpl<false>(dstBase, strideFloats, steps, fastPack, entries, count, globalConstBlk);
    }
}

bool tryPrepareInstancedWalkNear(RaShaderRaw* shader,
                                 RenderQueueEntryRaw** items,
                                 const uint32_t* nextArr,
                                 uint32_t count,
                                 uint32_t numBuckets,
                                 uint8_t* globalConstBlk,
                                 bool& outBucket0PreApplied,
                                 bool& outBucket0Failed,
                                 MaterialDipParams& outBucket0Dip,
                                 bool& outBucket0HasDip,
                                 const PassPlan*& outCallPlan,
                                 IDirect3DVertexShader9*& outCallOrigVs,
                                 uint32_t& outCallVbBaseOffset) {
    using namespace proffsets::renddx9;
    outBucket0PreApplied = false;
    outBucket0Failed = false;
    outBucket0Dip = MaterialDipParams{};
    outBucket0HasDip = false;
    outCallPlan = nullptr;
    outCallOrigVs = nullptr;
    outCallVbBaseOffset = 0;

    if (!(count > numBuckets && numBuckets > 0)) return false;

    const MatBucket& b0 = g_walkNearBuckets[0];
    void* mat0 = b0.material;
    void** mat0Vtbl = *reinterpret_cast<void***>(mat0);
    if (!applyMaterialStreamsCached(mat0, mat0Vtbl, shader, outBucket0Dip, outBucket0HasDip)) {
        outBucket0Failed = true;
        return false;
    }

    outBucket0PreApplied = true;
    g_materialStateDirty = true;
    g_cachedMat.material = nullptr;
    RenderQueueEntryRaw* fe0 = items[b0.head];
    void** shVtbl = *reinterpret_cast<void***>(shader);
    reinterpret_cast<FnApplyTemplate>(shVtbl[kSlot_RaShader_ApplyTemplate])(shader, fe0);

    const PassPlan* plan0 = g_activePlan;
    if (!(plan0 && plan0->canBypass && plan0->shader == shader && plan0->instEligible &&
          (plan0->instanceFallbackOps.empty() || plan0->instanceFallbackOnlyRs))) {
        return false;
    }

    auto* smBase = static_cast<uint8_t*>(*g_stateManagerPtr);
    IDirect3DVertexShader9* origVs = *reinterpret_cast<IDirect3DVertexShader9**>(smBase + kStateMgr_CurVsOff);
    IDirect3DDevice9* const dev = shader->device;
    if (!origVs || !ensureInstancedProgram(plan0, dev, origVs)) {
        return false;
    }

    g_instBucketBuf.clear();
    if (g_instBucketBuf.capacity() < count) g_instBucketBuf.reserve(count);
    g_instBucketRanges.resize(numBuckets);
    uint32_t multiInstBuckets = 0;
    const bool hasBatchKey =
        !plan0->instanceFallbackOps.empty() ||
        !plan0->instBatchSharedOps.empty() ||
        plan0->instStmPsFixup.active;

    for (uint32_t b = 0; b < numBuckets; ++b) {
        const uint32_t startOff = static_cast<uint32_t>(g_instBucketBuf.size());
        const uint32_t head = g_walkNearBuckets[b].head;
        if (head == 0xFFFFFFFFu) {
            g_instBucketRanges[b] = InstBucketRange{startOff, 0, false, true};
            continue;
        }
        if (nextArr[head] == 0xFFFFFFFFu) {
            RenderQueueEntryRaw* e = items[head];
            if (!e->clipPlanes.empty() || e->tail10C != 0 ||
                (lodfade::hasTaggedEntriesThisFrame() && lodfade::lookupEntryFade(e) != 0.0f)) {
                g_instBucketRanges[b] = InstBucketRange{startOff, 0, false, true};
            } else {
                g_instBucketBuf.push_back(InstSortEntry{0ULL, 0u, e});
                g_instBucketRanges[b] = InstBucketRange{startOff, 1u, true, true};
            }
            continue;
        }
        bool clipOrTail = false;
        uint32_t ord = 0;
        uint64_t k0 = 0;
        bool allSameKey = true;

        for (uint32_t k = head; k != 0xFFFFFFFFu; ) {
            const uint32_t nk = nextArr[k];
            if (nk != 0xFFFFFFFFu) {
                RenderQueueEntryRaw* ne = items[nk];
                __builtin_prefetch(ne, 0, 1);
                if (hasBatchKey && ne->objectParameters) __builtin_prefetch(ne->objectParameters, 0, 1);
            }
            RenderQueueEntryRaw* e = items[k];
            if (!e->clipPlanes.empty() || e->tail10C != 0 ||
                (lodfade::hasTaggedEntriesThisFrame() && lodfade::lookupEntryFade(e) != 0.0f)) {
                clipOrTail = true;
                break;
            }
            uint64_t key = 0ULL;
            if (hasBatchKey) {
                key = computeInstBatchKey(plan0, e, globalConstBlk);
                if (ord == 0) k0 = key;
                else if (key != k0) allSameKey = false;
            }
            g_instBucketBuf.push_back(InstSortEntry{key, ord++, e});
            k = nk;
        }

        if (clipOrTail || ord == 0) {
            g_instBucketBuf.resize(startOff);
            g_instBucketRanges[b] = InstBucketRange{startOff, 0, false, true};
        } else {
            if (!allSameKey && ord >= 2u) {
                std::sort(g_instBucketBuf.begin() + startOff,
                          g_instBucketBuf.begin() + startOff + ord,
                          [](const InstSortEntry& a, const InstSortEntry& c) {
                              if (a.key != c.key) return a.key < c.key;
                              return a.origIdx < c.origIdx;
                          });
            }
            if (ord >= 2u) ++multiInstBuckets;
            g_instBucketRanges[b] = InstBucketRange{startOff, ord, true, allSameKey};
        }
    }

    const uint32_t totalPacked = static_cast<uint32_t>(g_instBucketBuf.size());
    if (multiInstBuckets == 0 || totalPacked == 0) {
        return false;
    }

    const uint32_t strideBytes = plan0->instProg.strideBytes;
    const uint32_t totalBytes = totalPacked * strideBytes;
    void* mapped = g_instVbRing.map(dev, totalBytes, outCallVbBaseOffset);
    if (!mapped) {
        if (g_profileEnabled) ++g_statInstFallbacks;
        return false;
    }

    packInstancesToVb(static_cast<float*>(mapped), strideBytes / 4u,
                      plan0->instPackSteps, plan0->instFastPack,
                      g_instBucketBuf.data(), totalPacked, globalConstBlk);
    g_instVbRing.unmap();
    outCallPlan = plan0;
    outCallOrigVs = origVs;
    return true;
}

uint32_t executeInstancedWalkNear(RaShaderRaw* shader,
                                  RenderQueueEntryRaw** items,
                                  const uint32_t* nextArr,
                                  uint32_t numBuckets,
                                  const MaterialDipParams& bucket0Dip,
                                  bool bucket0HasDip,
                                  const PassPlan* callPlan,
                                  IDirect3DVertexShader9* callOrigVs,
                                  uint32_t callVbBaseOffset,
                                  uint8_t* globalConstBlk) {
    using namespace proffsets::renddx9;
    IDirect3DDevice9* const dev = shader->device;
    ID3DXEffect* const eff = shader->effect;
    auto* const smBase = static_cast<uint8_t*>(*g_stateManagerPtr);
    const uint32_t strideBytes = callPlan->instProg.strideBytes;
    void** shVtbl = *reinterpret_cast<void***>(shader);

    bool instVsBound = false;
    IDirect3DVertexDeclaration9* lastBoundInstDecl = nullptr;
    uint8_t activeInstStream = 0xFF;
    uint32_t lastFreq0 = 0;
    bool stmWorldPsUploaded = false;
    bool stmLightsPsUploaded = false;
    uint32_t lastLightKey[9] = {};

    // Unbind our transient instancing stream and invalidate StateManager's non-refcounted
    // streamVB[s] mirror so we never pass a stale/freed VB pointer back to D3D9, while ensuring
    // any subsequent StateManager::SetStreamSource(s, liveVB) always sees a mismatch and rebinds.
    auto releaseInstStream = [&](uint8_t s) {
        dev->SetStreamSourceFreq(s, 1u);
        dev->SetStreamSource(s, nullptr, 0, 0);
        if (s < 16u) {
            auto* smVBs     = reinterpret_cast<IDirect3DVertexBuffer9**>(smBase + kStateMgr_StreamVBBaseOff);
            auto* smOffsets = reinterpret_cast<uint32_t*>(smBase + kStateMgr_StreamOffsetBaseOff);
            auto* smStrides = reinterpret_cast<uint32_t*>(smBase + kStateMgr_StreamStrideBaseOff);
            auto* smDirty   = reinterpret_cast<uint32_t*>(smBase + kStateMgr_StreamDirtyBaseOff);
            if (smDirty[s] == 0u) {
                smVBs[s] = nullptr;
                smOffsets[s] = ~0u;
                smStrides[s] = ~0u;
            }
        }
    };

    auto restoreInstState = [&]() {
        if (!instVsBound && activeInstStream == 0xFF && lastFreq0 == 0) return;
        if (lastFreq0 != 0) {
            dev->SetStreamSourceFreq(0, 1u);
            lastFreq0 = 0;
        }
        if (activeInstStream != 0xFF) {
            releaseInstStream(activeInstStream);
            activeInstStream = 0xFF;
        }
        if (instVsBound) {
            auto* smDecl = *reinterpret_cast<IDirect3DVertexDeclaration9**>(smBase + kStateMgr_CurVDeclOff);
            auto& smDeclDirty = *reinterpret_cast<uint32_t*>(smBase + kStateMgr_DirtyVDeclOff);
            if (smDeclDirty == 0u && smDecl) {
                dev->SetVertexDeclaration(smDecl);
            } else {
                // Never leave instDecl bound on dev while instStream is unbound.
                dev->SetVertexDeclaration(nullptr);
                smDeclDirty = 1u;
            }
            auto* smVs = *reinterpret_cast<IDirect3DVertexShader9**>(smBase + kStateMgr_CurVsOff);
            auto& smVsDirty = *reinterpret_cast<uint32_t*>(smBase + kStateMgr_DirtyVsOff);
            if (smVsDirty == 0u && smVs) {
                dev->SetVertexShader(smVs);
            } else {
                dev->SetVertexShader(callOrigVs);
                smVsDirty = 1u;
            }
            instVsBound = false;
            lastBoundInstDecl = nullptr;
        }
    };

    uint32_t failedBucket = numBuckets;
    for (uint32_t b = 0; b < numBuckets; ++b) {
        const MatBucket& bucket = g_walkNearBuckets[b];
        void* mat = bucket.material;
        if (!mat) continue;
        void** matVtbl = *reinterpret_cast<void***>(mat);
        RenderQueueEntryRaw* firstEntry = items[bucket.head];

        MaterialDipParams dip{};
        bool hasDip = false;
        if (b > 0) {
            if (!applyMaterialStreamsCached(mat, matVtbl, shader, dip, hasDip)) {
                restoreInstState();
                failedBucket = b;
                break;
            }
            g_materialStateDirty = true;
            g_cachedMat.material = nullptr;
            shVtbl = *reinterpret_cast<void***>(shader);
            reinterpret_cast<FnApplyTemplate>(shVtbl[kSlot_RaShader_ApplyTemplate])(shader, firstEntry);
        } else {
            dip = bucket0Dip;
            hasDip = bucket0HasDip;
        }

        const InstBucketRange& range = g_instBucketRanges[b];
        if (!hasDip) continue;

        if (range.eligible && g_activePlan == callPlan) {
            IDirect3DVertexDeclaration9* origDecl =
                *reinterpret_cast<IDirect3DVertexDeclaration9**>(smBase + kStateMgr_CurVDeclOff);
            uint8_t instStream = 0;
            IDirect3DVertexDeclaration9* instDecl = origDecl
                ? g_instDeclCache.getOrCreate(dev, origDecl, callPlan->instProg, instStream)
                : nullptr;
            IDirect3DVertexBuffer9* const instVb = g_instVbRing.vb;

            if (instDecl && instVb && dip.numVertices > 0 && dip.primitiveCount > 0) {
                if (activeInstStream != 0xFF && activeInstStream != instStream) {
                    releaseInstStream(activeInstStream);
                    activeInstStream = 0xFF;
                }

                RenderQueueEntryRaw* rep0 = g_instBucketBuf[range.start].e;
                if (!callPlan->instanceFallbackOps.empty()) {
                    executeDirectOps(dev, eff, rep0,
                                     callPlan->instanceFallbackOps.data(),
                                     static_cast<uint32_t>(callPlan->instanceFallbackOps.size()),
                                     callPlan->instanceFallbackMetas.data(),
                                     globalConstBlk, false);
                }
                // Suppress redundant StateManager::SetVertexDeclaration(origDecl) and SetVertexShader(origVs).
                *reinterpret_cast<uint32_t*>(smBase + kStateMgr_DirtyVDeclOff) = 0u;
                *reinterpret_cast<uint32_t*>(smBase + kStateMgr_DirtyVsOff) = 0u;
                if (flushPreDrawApply(*g_stateManagerPtr, eff)) {
                    stmWorldPsUploaded = false;
                    stmLightsPsUploaded = false;
                    instVsBound = false;
                    lastBoundInstDecl = nullptr;
                }

                flushTemplateDirectOps(dev, eff, callPlan, rep0, globalConstBlk);

                if (!instVsBound) {
                    dev->SetVertexShader(callPlan->instProg.instVs);
                    instVsBound = true;
                }
                if (instDecl != lastBoundInstDecl) {
                    dev->SetVertexDeclaration(instDecl);
                    lastBoundInstDecl = instDecl;
                }
                if (activeInstStream != instStream) {
                    dev->SetStreamSourceFreq(instStream, D3DSTREAMSOURCE_INSTANCEDATA | 1u);
                    // Invalidate StateManager's mirror for instStream immediately so any subsequent
                    // Material::applyStreams() binding a live VB to this stream is guaranteed to miss
                    // StateManager's cache and set streamDirty[instStream] = 1 before releaseInstStream().
                    if (instStream < 16u) {
                        auto* smVBs     = reinterpret_cast<IDirect3DVertexBuffer9**>(smBase + kStateMgr_StreamVBBaseOff);
                        auto* smOffsets = reinterpret_cast<uint32_t*>(smBase + kStateMgr_StreamOffsetBaseOff);
                        auto* smStrides = reinterpret_cast<uint32_t*>(smBase + kStateMgr_StreamStrideBaseOff);
                        auto* smDirty   = reinterpret_cast<uint32_t*>(smBase + kStateMgr_StreamDirtyBaseOff);
                        smVBs[instStream] = nullptr;
                        smOffsets[instStream] = ~0u;
                        smStrides[instStream] = ~0u;
                        smDirty[instStream] = 0u;
                    }
                    activeInstStream = instStream;
                }

                const uint32_t rangeEnd = range.start + range.count;
                uint32_t runStart = range.start;
                while (runStart < rangeEnd) {
                    uint32_t runEnd;
                    if (range.uniformKey) {
                        runEnd = rangeEnd;
                    } else {
                        runEnd = runStart + 1;
                        const uint64_t rKey = g_instBucketBuf[runStart].key;
                        while (runEnd < rangeEnd && g_instBucketBuf[runEnd].key == rKey) ++runEnd;
                    }
                    const uint32_t runLen = runEnd - runStart;
                    RenderQueueEntryRaw* rep = g_instBucketBuf[runStart].e;

                    if (runStart > range.start && !callPlan->instanceFallbackOps.empty()) {
                        executeDirectOps(dev, eff, rep,
                                         callPlan->instanceFallbackOps.data(),
                                         static_cast<uint32_t>(callPlan->instanceFallbackOps.size()),
                                         callPlan->instanceFallbackMetas.data(),
                                         globalConstBlk, false);
                        if (g_materialStateDirty) {
                            *reinterpret_cast<uint32_t*>(smBase + kStateMgr_DirtyVDeclOff) = 0u;
                            *reinterpret_cast<uint32_t*>(smBase + kStateMgr_DirtyVsOff) = 0u;
                            if (flushPreDrawApply(*g_stateManagerPtr, eff)) {
                                stmWorldPsUploaded = false;
                                stmLightsPsUploaded = false;
                                flushTemplateDirectOps(dev, eff, callPlan, rep, globalConstBlk);
                                instVsBound = false;
                                lastBoundInstDecl = nullptr;
                                dev->SetVertexShader(callPlan->instProg.instVs);
                                instVsBound = true;
                                dev->SetVertexDeclaration(instDecl);
                                lastBoundInstDecl = instDecl;
                            }
                        }
                    }

                    uploadInstBatchSharedState(dev, eff, callPlan, rep, globalConstBlk,
                                               stmWorldPsUploaded, stmLightsPsUploaded, lastLightKey);

                    const uint32_t instOffsetBytes = callVbBaseOffset + runStart * strideBytes;
                    if (runLen > 0u &&
                        instOffsetBytes + runLen * strideBytes <= InstanceBufferRing::kCapacityBytes) {
                        dev->SetStreamSource(instStream, instVb, instOffsetBytes, strideBytes);
                        if (runLen != lastFreq0) {
                            dev->SetStreamSourceFreq(0, D3DSTREAMSOURCE_INDEXEDDATA | runLen);
                            lastFreq0 = runLen;
                        }
                        dev->DrawIndexedPrimitive(dip.primType, dip.baseVertex,
                                                  static_cast<UINT>(dip.minIndex),
                                                  static_cast<UINT>(dip.numVertices),
                                                  static_cast<UINT>(dip.startIndexBase),
                                                  static_cast<UINT>(dip.primitiveCount));
                    }
                    if (g_profileEnabled) {
                        ++g_statInstBatches;
                        g_statInstInstances += runLen;
                        if (runLen > 1u) g_statInstDrawsSaved += (runLen - 1u);
                    }
                    runStart = runEnd;
                }

                if (g_profileEnabled) {
                    g_statBypassInstance += range.count;
                    if (range.count > 1u) {
                        g_statPreDrawSkipped += (range.count - 1u);
                        g_statCommitSkipped  += (range.count - 1u);
                    }
                }
                continue;
            }
        }

        // Ineligible bucket (e.g. clipPlanes / tail10C / decl miss) or isolated singleton while instVsBound == false
        restoreInstState();
        stmWorldPsUploaded = false;
        stmLightsPsUploaded = false;
        const PassPlan* plan = g_activePlan;
        if (plan && plan->canBypass && plan->shader == shader &&
            (plan->instanceFallbackOps.empty() || plan->instanceFallbackOnlyRs)) {
            emitNonInstancedDirectLoop(dev, eff, plan, dip, items, nextArr, bucket.head, globalConstBlk);
        } else {
            emitVirtualFallbackLoop(shader, shVtbl, items, nextArr, bucket.head);
        }
    }

    restoreInstState();
    return failedBucket;
}

void shrinkInstancingScratch() noexcept {
    if (g_instBucketBuf.capacity() > 16384u) {
        std::vector<InstSortEntry>().swap(g_instBucketBuf);
    } else {
        g_instBucketBuf.clear();
    }
    if (g_instBucketRanges.capacity() > 4096u) {
        std::vector<InstBucketRange>().swap(g_instBucketRanges);
    } else {
        g_instBucketRanges.clear();
    }
}

} // namespace ra

} // namespace propti
