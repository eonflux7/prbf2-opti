#include "ra_shader_opt.h"

#include <d3d9.h>
#include <d3dx9effect.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "light_mgr_opt.h"
#include "pr_offsets.h"

namespace propti {

namespace {

// ---------------------------------------------------------------------------
// Retail RendDX9.dll RaShader & RenderQueueEntry ABI structs
// ---------------------------------------------------------------------------

template <typename T>
struct VC71Vector {
    uint32_t alval;
    T* first;
    T* last;
    T* end;

    size_t size() const {
        return first ? static_cast<size_t>(last - first) : 0;
    }
};

struct RaBoundParameterRaw {
    D3DXHANDLE handle;         // +0x00
    D3DXPARAMETER_DESC desc;   // +0x04 (44 bytes; desc.Name is at +0x04)
    int32_t offset;            // +0x30 registry index
    uint8_t nameStr[28];       // +0x34 VC7.1 std::string
};
static_assert(sizeof(RaBoundParameterRaw) == 0x50, "RaBoundParameter must be 80 bytes");
static_assert(offsetof(RaBoundParameterRaw, offset) == 0x30, "RaBoundParameter::offset at +0x30");

struct RaShaderRaw {
    void* vptr;                                    // +0x000
    void* queue;                                   // +0x004
    VC71Vector<RaBoundParameterRaw> instanceParams[5]; // +0x008..+0x057
    VC71Vector<RaBoundParameterRaw> globalParams[5];   // +0x058..+0x0A7
    VC71Vector<RaBoundParameterRaw> templateParams[5]; // +0x0A8..+0x0F7
    uint8_t pad0F8[0x54];                          // +0x0F8..+0x14B
    IDirect3DDevice9* device;                      // +0x14C
    uint8_t pad150[0x14];                          // +0x150..+0x163
    D3DXHANDLE activeTechnique;                    // +0x164
    D3DXHANDLE defaultTechnique;                   // +0x168
    ID3DXEffect* effect;                           // +0x16C
};
static_assert(offsetof(RaShaderRaw, instanceParams) == 0x008, "instanceParams offset");
static_assert(offsetof(RaShaderRaw, templateParams) == 0x0A8, "templateParams offset");
static_assert(offsetof(RaShaderRaw, device) == 0x14C, "device offset");
static_assert(offsetof(RaShaderRaw, activeTechnique) == 0x164, "activeTechnique offset");
static_assert(offsetof(RaShaderRaw, effect) == 0x16C, "effect offset");

struct ParamBlockHeader {
    void* vptr;
    const VC71Vector<int32_t>* registry;
};

struct RenderQueueEntryRaw {
    void* material;                // +0x000
    void* materialParameters;      // +0x004
    uint8_t lighting[0xFC];        // +0x008..+0x103 (RaLightingParameters)
    VC71Vector<uint8_t> clipPlanes;// +0x104..+0x113 (lighting.tail0FC)
    uint32_t tail10C;              // +0x114
    void* objectParameters;        // +0x118
    uint8_t lightArray[0x1C];      // +0x11C (RaLightArrayParameters)
};
static_assert(offsetof(RenderQueueEntryRaw, materialParameters) == 0x004, "materialParameters offset");
static_assert(offsetof(RenderQueueEntryRaw, clipPlanes) == 0x104, "clipPlanes offset");
static_assert(offsetof(RenderQueueEntryRaw, objectParameters) == 0x118, "objectParameters offset");
static_assert(offsetof(RenderQueueEntryRaw, lightArray) == 0x11C, "lightArray offset");

// ---------------------------------------------------------------------------
// DX9 CTAB bytecode parser
// ---------------------------------------------------------------------------

struct CtabConstant {
    uint16_t regSet;     // 0=BOOL, 1=INT4, 2=FLOAT4, 3=SAMPLER
    uint16_t regIndex;
    uint16_t regCount;
    uint16_t klass;      // 0=SCALAR, 1=VECTOR, 2=MATRIX_ROWS, 3=MATRIX_COLUMNS, 4=OBJECT, 5=STRUCT
    uint16_t rows;
    uint16_t cols;
    bool exclusive;      // true iff no other CTAB constant overlaps [regIndex, regIndex + regCount)
};

std::string lowerAscii(const char* s) {
    std::string out;
    if (!s) return out;
    out.reserve(32);
    while (*s) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(*s))));
        ++s;
    }
    return out;
}

void parseShaderCtab(const DWORD* bytecode,
                     std::unordered_map<std::string, CtabConstant>& outMap,
                     bool& outHasPreshader) {
    outHasPreshader = false;
    if (!bytecode) return;
    // Skip version token (bytecode[0])
    size_t i = 1;
    for (size_t guard = 0; guard < 16384; ++guard) {
        DWORD tok = bytecode[i];
        if (tok == 0x0000FFFFu) break; // D3DSIO_END
        DWORD op = tok & 0xFFFFu;
        if (op == 0xFFFEu) { // D3DSIO_COMMENT
            DWORD commentDwords = (tok >> 16) & 0x7FFFu;
            if (commentDwords >= 1 && bytecode[i + 1] == 0x53455250u) { // 'PRES' (FX2.0 preshader)
                outHasPreshader = true;
            } else if (commentDwords >= 8 && bytecode[i + 1] == 0x42415443u) { // 'CTAB'
                const uint8_t* ctab = reinterpret_cast<const uint8_t*>(&bytecode[i + 2]);
                const size_t ctabLen = static_cast<size_t>(commentDwords - 1) * 4;
                if (ctabLen >= 28) {
                    uint32_t numConsts = 0, constInfoOff = 0;
                    std::memcpy(&numConsts, ctab + 12, 4);
                    std::memcpy(&constInfoOff, ctab + 16, 4);
                    if (numConsts <= 512 && constInfoOff < ctabLen &&
                        constInfoOff + static_cast<size_t>(numConsts) * 20 <= ctabLen) {
                        for (uint32_t ci = 0; ci < numConsts; ++ci) {
                            const uint8_t* entry = ctab + constInfoOff + ci * 20;
                            uint32_t nameOff = 0, typeOff = 0;
                            uint16_t regSet = 0, regIdx = 0, regCnt = 0;
                            std::memcpy(&nameOff, entry + 0, 4);
                            std::memcpy(&regSet, entry + 4, 2);
                            std::memcpy(&regIdx, entry + 6, 2);
                            std::memcpy(&regCnt, entry + 8, 2);
                            std::memcpy(&typeOff, entry + 12, 4);
                            if (nameOff >= ctabLen) continue;
                            const char* namePtr = reinterpret_cast<const char*>(ctab + nameOff);
                            size_t maxLen = ctabLen - nameOff;
                            size_t len = 0;
                            while (len < maxLen && namePtr[len] != '\0') ++len;
                            if (len == 0 || len == maxLen) continue;

                            uint16_t klass = 0, rows = 0, cols = 0;
                            if (typeOff + 16 <= ctabLen) {
                                std::memcpy(&klass, ctab + typeOff, 2);
                                std::memcpy(&rows, ctab + typeOff + 4, 2);
                                std::memcpy(&cols, ctab + typeOff + 6, 2);
                            }
                            std::string key = lowerAscii(namePtr);
                            outMap[key] = CtabConstant{regSet, regIdx, regCnt, klass, rows, cols, true};
                        }
                        // Mark register exclusivity across FLOAT4 registers (regSet == 2)
                        uint16_t regUse[256] = {};
                        for (const auto& kv : outMap) {
                            if (kv.second.regSet != 2) continue;
                            for (uint16_t r = 0; r < kv.second.regCount; ++r) {
                                uint32_t idx = static_cast<uint32_t>(kv.second.regIndex) + r;
                                if (idx < 256) ++regUse[idx];
                            }
                        }
                        for (auto& kv : outMap) {
                            if (kv.second.regSet != 2) continue;
                            for (uint16_t r = 0; r < kv.second.regCount; ++r) {
                                uint32_t idx = static_cast<uint32_t>(kv.second.regIndex) + r;
                                if (idx >= 256 || regUse[idx] != 1) {
                                    kv.second.exclusive = false;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            i += 1 + commentDwords;
        } else {
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// Compiled direct-binding operations
// ---------------------------------------------------------------------------

enum class HolderKind : uint8_t {
    Unknown = 0,
    Vec4,
    Vec3,
    Vec2,
    Float,
    FloatSplat,
    Int,
    Bool,
    Mat4,
    Texture,
    EngineTexture,
    EffectFallback
};

struct DirectOp {
    uint8_t blockIdx;     // 0=material, 1=object, 2=constants, 3=lighting, 4=lightArray
    HolderKind kind;
    uint8_t vsTranspose;  // 1 if D3DXPC_MATRIX_COLUMNS in VS
    uint8_t psTranspose;  // 1 if D3DXPC_MATRIX_COLUMNS in PS
    uint32_t byteOffset;  // offset of holder inside block (+4 is payload)
    int16_t vsReg;        // -1 if not bound in VS
    uint16_t vsCount;
    int16_t psReg;        // -1 if not bound in PS
    uint16_t psCount;
    int16_t samplerStage; // -1 if not a texture
    D3DXHANDLE fallbackHandle; // used only when kind == EffectFallback
    const char* debugName;     // borrowed bp.desc.Name for telemetry
};

struct PassPlan {
    RaShaderRaw* shader = nullptr;
    D3DXHANDLE technique = nullptr;
    bool canBypass = false;
    std::vector<DirectOp> templateFallbackOps; // ID3DXEffect ops run during applyTemplate
    std::vector<DirectOp> instanceFallbackOps; // ID3DXEffect ops run during applyInstance
    std::vector<DirectOp> directConstOps;      // Direct D3D9 float constant ops run AFTER CommitChanges() in draw()
};

// ---------------------------------------------------------------------------
// Global state & originals
// ---------------------------------------------------------------------------

using FnBegin            = uint32_t (__attribute__((thiscall)) *)(RaShaderRaw*, RenderQueueEntryRaw*);
using FnEnd              = void (__attribute__((thiscall)) *)(RaShaderRaw*);
using FnApplyInstance    = void (__attribute__((thiscall)) *)(RaShaderRaw*, RenderQueueEntryRaw*);
using FnApplyTemplate    = void (__attribute__((thiscall)) *)(RaShaderRaw*, RenderQueueEntryRaw*);
using FnDraw             = void (__attribute__((thiscall)) *)(RaShaderRaw*, RenderQueueEntryRaw*);
using FnBeginPass        = void (__attribute__((thiscall)) *)(RaShaderRaw*, uint32_t);
using FnEndPass          = void (__attribute__((thiscall)) *)(RaShaderRaw*);
using FnStateMgrPreDraw  = void (__attribute__((thiscall)) *)(void*);
using FnDrawWalkNear     = void (__attribute__((thiscall)) *)(void*);

uint8_t* g_rendBase = nullptr;
void** g_raShaderConstantsPtr = nullptr;
void** g_stateManagerPtr = nullptr;
void** g_effectManagerPtr = nullptr;
FnStateMgrPreDraw g_stateMgrPreDraw = nullptr;
FnBeginPass g_raBeginPass = nullptr;
FnEndPass g_raEndPass = nullptr;
FnDrawWalkNear g_origDrawWalkNear = nullptr;
LogFn g_raLogFn = nullptr;

FnBegin g_origBegin = nullptr;
FnEnd g_origEnd = nullptr;
FnApplyInstance g_origApplyInstance = nullptr;
FnApplyTemplate g_origApplyTemplate = nullptr;
FnDraw g_origDraw = nullptr;

// Holder vtable pointers (resolved against g_rendBase)
void* g_vtVec4 = nullptr;
void* g_vtTexture = nullptr;
void* g_vtFloat = nullptr;
void* g_vtVec3 = nullptr;
void* g_vtVec2 = nullptr;
void* g_vtInt = nullptr;
void* g_vtEngineTexture = nullptr;
void* g_vtBool = nullptr;
void* g_vtFloatSplat = nullptr;
void* g_vtMat4 = nullptr;

std::unordered_map<uint64_t, PassPlan> g_planCache;
const PassPlan* g_activePlan = nullptr;
RaShaderRaw* g_pendingShader = nullptr;
D3DXHANDLE g_pendingTech = nullptr;

// Per-pass texture redundancy cache & effect dirty tracking (reset on begin/end)
IDirect3DBaseTexture9* g_lastTex[16] = {};
bool g_lastTexValid[16] = {};
bool g_effectDirty = true;

// Telemetry
uint64_t g_statPlansCompiled = 0;
uint64_t g_statPlansBypassed = 0;
uint64_t g_statPlansFallback = 0;
uint64_t g_statBypassTemplate = 0;
uint64_t g_statBypassInstance = 0;
uint64_t g_statFallbackTemplate = 0;
uint64_t g_statFallbackInstance = 0;
uint64_t g_statConstWrites = 0;
uint64_t g_statTexWrites = 0;
uint64_t g_statTexSkipped = 0;
uint64_t g_statEffectFallbackOps = 0;
uint64_t g_statDeadParamsSkipped = 0;
uint64_t g_statCommitSkipped = 0;
uint64_t g_statCommitRun = 0;
uint64_t g_statWalkNearCalls = 0;
uint64_t g_statWalkNearEntries = 0;
uint64_t g_statWalkNearGroups = 0;
std::unordered_map<const char*, uint64_t> g_fallbackNameCounts;

inline HolderKind classifyHolderVtbl(void* vt) {
    if (vt == g_vtVec4) return HolderKind::Vec4;
    if (vt == g_vtMat4) return HolderKind::Mat4;
    if (vt == g_vtTexture) return HolderKind::Texture;
    if (vt == g_vtEngineTexture) return HolderKind::EngineTexture;
    if (vt == g_vtFloat) return HolderKind::Float;
    if (vt == g_vtFloatSplat) return HolderKind::FloatSplat;
    if (vt == g_vtVec3) return HolderKind::Vec3;
    if (vt == g_vtVec2) return HolderKind::Vec2;
    if (vt == g_vtInt) return HolderKind::Int;
    if (vt == g_vtBool) return HolderKind::Bool;
    return HolderKind::Unknown;
}

inline void* getEntryBlock(RenderQueueEntryRaw* entry, uint8_t blockIdx) {
    switch (blockIdx) {
    case 0: return entry->materialParameters;
    case 1: return entry->objectParameters;
    case 2: return g_raShaderConstantsPtr ? *g_raShaderConstantsPtr : nullptr;
    case 3: return entry->lighting;
    case 4: return entry->lightArray;
    default: return nullptr;
    }
}

bool compileParamSet(RaShaderRaw* self,
                     RenderQueueEntryRaw* entry,
                     const VC71Vector<RaBoundParameterRaw> set[5],
                     const std::unordered_map<std::string, CtabConstant>& vsConsts,
                     const std::unordered_map<std::string, CtabConstant>& psConsts,
                     std::vector<DirectOp>& outDirectOps,
                     std::vector<DirectOp>& outFallbackOps,
                     uint32_t& directCount,
                     uint32_t& fallbackCount) {
    // Shipped application order: 0 (material), 1 (object), 2 (constants), 4 (lightArray), 3 (lighting)
    static constexpr uint8_t kOrder[5] = {0, 1, 2, 4, 3};
    ID3DXEffect* effect = self->effect;
    D3DXHANDLE tech = self->activeTechnique;

    for (int oi = 0; oi < 5; ++oi) {
        const uint8_t bIdx = kOrder[oi];
        const VC71Vector<RaBoundParameterRaw>& vec = set[bIdx];
        const size_t n = vec.size();
        if (n == 0) continue;

        void* block = getEntryBlock(entry, bIdx);
        if (!block) return false;
        auto* hdr = reinterpret_cast<const ParamBlockHeader*>(block);
        if (!hdr->registry || !hdr->registry->first) return false;
        const int32_t* offsets = hdr->registry->first;
        const size_t offCount = hdr->registry->size();
        const uint8_t* blockBytes = static_cast<const uint8_t*>(block);

        for (size_t i = 0; i < n; ++i) {
            const RaBoundParameterRaw& bp = vec.first[i];
            if (!bp.handle) continue;

            // Skip parameters unused by this technique!
            if (!effect->IsParameterUsed(bp.handle, tech)) {
                ++g_statDeadParamsSkipped;
                continue;
            }

            if (bp.offset < 0 || static_cast<size_t>(bp.offset) >= offCount) return false;
            const int32_t byteOff = offsets[bp.offset];
            if (byteOff < 0) return false;

            void* holderVtbl = *reinterpret_cast<void* const*>(blockBytes + byteOff);
            HolderKind kind = classifyHolderVtbl(holderVtbl);
            const char* rawName = bp.desc.Name;

            DirectOp op{};
            op.blockIdx = bIdx;
            op.kind = kind;
            op.byteOffset = static_cast<uint32_t>(byteOff);
            op.vsReg = -1;
            op.psReg = -1;
            op.samplerStage = -1;
            op.fallbackHandle = bp.handle;
            op.debugName = rawName;

            bool resolved = false;
            if (kind != HolderKind::Unknown && rawName && rawName[0]) {
                std::string lname = lowerAscii(rawName);

                const bool isDirectFloatKind = (kind == HolderKind::Mat4);

                if (!isDirectFloatKind) {
                    // Keep non-Mat4 uniforms on ID3DXEffect (FX2.0 effect-level preshaders live
                    // outside the D3D9 VS/PS bytecode, so Mat4-only guarantees 100% pixel parity).
                    resolved = false;
                } else {
                    bool okReg = true;
                    bool foundAny = false;
                    auto itVs = vsConsts.find(lname);
                    if (itVs != vsConsts.end()) {
                        const auto& c = itVs->second;
                        if (c.regSet != 2 || !c.exclusive) {
                            okReg = false;
                        } else if (kind == HolderKind::Vec4 && !(c.klass == 1 && c.rows == 1 && c.cols == 4 && c.regCount == 1)) {
                            okReg = false;
                        } else if (kind == HolderKind::Mat4 && !((c.klass == 2 || c.klass == 3) && c.regCount <= 4)) {
                            okReg = false;
                        } else {
                            op.vsReg = static_cast<int16_t>(c.regIndex);
                            op.vsCount = c.regCount;
                            op.vsTranspose = (c.klass == 3) ? 1u : 0u;
                            foundAny = true;
                        }
                    }
                    auto itPs = psConsts.find(lname);
                    if (okReg && itPs != psConsts.end()) {
                        const auto& c = itPs->second;
                        if (c.regSet != 2 || !c.exclusive) {
                            okReg = false;
                        } else if (kind == HolderKind::Vec4 && !(c.klass == 1 && c.rows == 1 && c.cols == 4 && c.regCount == 1)) {
                            okReg = false;
                        } else if (kind == HolderKind::Mat4 && !((c.klass == 2 || c.klass == 3) && c.regCount <= 4)) {
                            okReg = false;
                        } else {
                            op.psReg = static_cast<int16_t>(c.regIndex);
                            op.psCount = c.regCount;
                            op.psTranspose = (c.klass == 3) ? 1u : 0u;
                            foundAny = true;
                        }
                    }
                    if (okReg && foundAny) {
                        resolved = true;
                    }
                }
            }

            if (resolved) {
                ++directCount;
                outDirectOps.push_back(op);
            } else {
                op.kind = HolderKind::EffectFallback;
                ++fallbackCount;
                outFallbackOps.push_back(op);
            }
        }
    }
    return true;
}

void parseLiveShaderCtab(IDirect3DDevice9* dev,
                         std::unordered_map<std::string, CtabConstant>& vsConsts,
                         std::unordered_map<std::string, CtabConstant>& psConsts,
                         bool& vsHasPres,
                         bool& psHasPres) {
    vsHasPres = false;
    psHasPres = false;
    IDirect3DVertexShader9* vs = nullptr;
    if (SUCCEEDED(dev->GetVertexShader(&vs)) && vs) {
        UINT sz = 0;
        if (SUCCEEDED(vs->GetFunction(nullptr, &sz)) && sz >= 16 && sz <= 256 * 1024) {
            std::vector<DWORD> buf((sz + 3) / 4);
            if (SUCCEEDED(vs->GetFunction(buf.data(), &sz))) {
                parseShaderCtab(buf.data(), vsConsts, vsHasPres);
            }
        }
        vs->Release();
    }
    IDirect3DPixelShader9* ps = nullptr;
    if (SUCCEEDED(dev->GetPixelShader(&ps)) && ps) {
        UINT sz = 0;
        if (SUCCEEDED(ps->GetFunction(nullptr, &sz)) && sz >= 16 && sz <= 256 * 1024) {
            std::vector<DWORD> buf((sz + 3) / 4);
            if (SUCCEEDED(ps->GetFunction(buf.data(), &sz))) {
                parseShaderCtab(buf.data(), psConsts, psHasPres);
            }
        }
        ps->Release();
    }
}

const PassPlan* getOrCompilePlan(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    const uint64_t key = (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self)) << 32) |
                         static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self->activeTechnique));
    auto it = g_planCache.find(key);
    if (it != g_planCache.end()) {
        return &it->second;
    }

    PassPlan plan;
    plan.shader = self;
    plan.technique = self->activeTechnique;
    plan.canBypass = false;
    ++g_statPlansCompiled;

    std::unordered_map<std::string, CtabConstant> vsConsts;
    std::unordered_map<std::string, CtabConstant> psConsts;
    bool vsHasPres = false, psHasPres = false;
    parseLiveShaderCtab(self->device, vsConsts, psConsts, vsHasPres, psHasPres);

    uint32_t directCnt = 0;
    uint32_t fallbackCnt = 0;
    if ((!vsConsts.empty() || !psConsts.empty()) && !vsHasPres && !psHasPres) {
        bool okT = compileParamSet(self, entry, self->templateParams, vsConsts, psConsts,
                                   plan.directConstOps, plan.templateFallbackOps, directCnt, fallbackCnt);
        bool okI = okT && compileParamSet(self, entry, self->instanceParams, vsConsts, psConsts,
                                          plan.directConstOps, plan.instanceFallbackOps, directCnt, fallbackCnt);
        if (okI && directCnt > 0) {
            plan.canBypass = true;
        } else {
            plan.directConstOps.clear();
            plan.templateFallbackOps.clear();
            plan.instanceFallbackOps.clear();
        }
    }

    if (plan.canBypass) {
        ++g_statPlansBypassed;
    } else {
        ++g_statPlansFallback;
    }

    auto res = g_planCache.emplace(key, std::move(plan));
    return &res.first->second;
}

inline void transpose4x4(const float src[16], float dst[16]) {
    dst[0]  = src[0];  dst[1]  = src[4];  dst[2]  = src[8];   dst[3]  = src[12];
    dst[4]  = src[1];  dst[5]  = src[5];  dst[6]  = src[9];   dst[7]  = src[13];
    dst[8]  = src[2];  dst[9]  = src[6];  dst[10] = src[10];  dst[11] = src[14];
    dst[12] = src[3];  dst[13] = src[7];  dst[14] = src[11];  dst[15] = src[15];
}

void executeDirectOps(IDirect3DDevice9* dev,
                      ID3DXEffect* effect,
                      RenderQueueEntryRaw* entry,
                      const std::vector<DirectOp>& ops) {
    const size_t n = ops.size();
    const DirectOp* arr = ops.data();

    for (size_t i = 0; i < n; ++i) {
        const DirectOp& op = arr[i];
        uint8_t* block = static_cast<uint8_t*>(getEntryBlock(entry, op.blockIdx));
        uint8_t* holder = block + op.byteOffset;
        const uint8_t* payload = holder + 4;

        switch (op.kind) {
        case HolderKind::Mat4: {
            const float* m = reinterpret_cast<const float*>(payload);
            float transposed[16];
            bool hasTransposed = false;
            if (op.vsReg >= 0) {
                const float* src = m;
                if (op.vsTranspose) {
                    transpose4x4(m, transposed);
                    hasTransposed = true;
                    src = transposed;
                }
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), src, op.vsCount);
                ++g_statConstWrites;
            }
            if (op.psReg >= 0) {
                const float* src = m;
                if (op.psTranspose) {
                    if (!hasTransposed) transpose4x4(m, transposed);
                    src = transposed;
                }
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), src, op.psCount);
                ++g_statConstWrites;
            }
            break;
        }
        case HolderKind::Vec4: {
            const float* v = reinterpret_cast<const float*>(payload);
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), v, 1);
                ++g_statConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), v, 1);
                ++g_statConstWrites;
            }
            break;
        }
        case HolderKind::Vec3: {
            const float* v = reinterpret_cast<const float*>(payload);
            float tmp[4] = {v[0], v[1], v[2], 0.0f};
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), tmp, 1);
                ++g_statConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++g_statConstWrites;
            }
            break;
        }
        case HolderKind::Vec2: {
            const float* v = reinterpret_cast<const float*>(payload);
            float tmp[4] = {v[0], v[1], 0.0f, 0.0f};
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), tmp, 1);
                ++g_statConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++g_statConstWrites;
            }
            break;
        }
        case HolderKind::Float:
        case HolderKind::FloatSplat: {
            const float f = *reinterpret_cast<const float*>(payload);
            float tmp[4] = {f, f, f, f};
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), tmp, 1);
                ++g_statConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++g_statConstWrites;
            }
            break;
        }
        case HolderKind::Int: {
            const float f = static_cast<float>(*reinterpret_cast<const int32_t*>(payload));
            float tmp[4] = {f, f, f, f};
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), tmp, 1);
                ++g_statConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++g_statConstWrites;
            }
            break;
        }
        case HolderKind::Bool: {
            const float f = (*payload != 0) ? 1.0f : 0.0f;
            float tmp[4] = {f, f, f, f};
            if (op.vsReg >= 0) {
                dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), tmp, 1);
                ++g_statConstWrites;
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++g_statConstWrites;
            }
            break;
        }
        case HolderKind::Texture: {
            IDirect3DBaseTexture9* tex = *reinterpret_cast<IDirect3DBaseTexture9* const*>(payload);
            const int st = op.samplerStage;
            if (g_lastTexValid[st] && g_lastTex[st] == tex) {
                ++g_statTexSkipped;
            } else {
                dev->SetTexture(static_cast<DWORD>(st), tex);
                g_lastTex[st] = tex;
                g_lastTexValid[st] = true;
                ++g_statTexWrites;
            }
            break;
        }
        case HolderKind::EngineTexture: {
            const uint8_t* engTex = *reinterpret_cast<const uint8_t* const*>(payload);
            if (!engTex) break; // Matches retail raApplyEngineTexture: no-op on null EngineTexture*
            // EngineTexture::baseTexture verified at +0x08 (0x10014B00: mov eax, [ecx+8]; ret)
            IDirect3DBaseTexture9* tex = *reinterpret_cast<IDirect3DBaseTexture9* const*>(engTex + 0x08);
            const int st = op.samplerStage;
            if (g_lastTexValid[st] && g_lastTex[st] == tex) {
                ++g_statTexSkipped;
            } else {
                dev->SetTexture(static_cast<DWORD>(st), tex);
                g_lastTex[st] = tex;
                g_lastTexValid[st] = true;
                ++g_statTexWrites;
            }
            break;
        }
        case HolderKind::EffectFallback: {
            using ApplyFn = int (__attribute__((thiscall)) *)(void*, void*, D3DXHANDLE);
            void** vt = *reinterpret_cast<void***>(holder);
            reinterpret_cast<ApplyFn>(vt[0])(holder, effect, op.fallbackHandle);
            g_effectDirty = true;
            ++g_statEffectFallbackOps;
            if (op.debugName) ++g_fallbackNameCounts[op.debugName];
            break;
        }
        default:
            break;
        }
    }
}

// ---------------------------------------------------------------------------
// RaShader vtable hooks
// ---------------------------------------------------------------------------

uint32_t __attribute__((thiscall)) hookRaShaderBegin(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    tryAttachLightManagerHook();
    g_activePlan = nullptr;
    g_pendingShader = nullptr;
    g_pendingTech = nullptr;
    g_effectDirty = true;
    std::memset(g_lastTexValid, 0, sizeof(g_lastTexValid));

    uint32_t passes = g_origBegin(self, entry);
    if (passes == 1 && self && self->effect && self->activeTechnique && self->device) {
        const uint64_t key = (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self)) << 32) |
                             static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self->activeTechnique));
        auto it = g_planCache.find(key);
        if (it != g_planCache.end()) {
            g_activePlan = &it->second;
        } else {
            // Compile on first applyTemplate/applyInstance (after BeginPass(0) binds VS/PS!)
            g_pendingShader = self;
            g_pendingTech = self->activeTechnique;
        }
    }
    return passes;
}

void __attribute__((thiscall)) hookRaShaderEnd(RaShaderRaw* self) {
    g_activePlan = nullptr;
    g_pendingShader = nullptr;
    g_pendingTech = nullptr;
    g_effectDirty = true;
    std::memset(g_lastTexValid, 0, sizeof(g_lastTexValid));
    g_origEnd(self);
}

void __attribute__((thiscall)) hookRaShaderApplyTemplate(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    if (g_pendingShader == self && entry) {
        g_pendingShader = nullptr;
        g_activePlan = getOrCompilePlan(self, entry);
    }
    if (g_activePlan && g_activePlan->canBypass && g_activePlan->shader == self && entry) {
        ++g_statBypassTemplate;
        if (!g_activePlan->templateFallbackOps.empty()) {
            executeDirectOps(self->device, self->effect, entry, g_activePlan->templateFallbackOps);
        }
        return;
    }
    ++g_statFallbackTemplate;
    g_origApplyTemplate(self, entry);
}

void __attribute__((thiscall)) hookRaShaderApplyInstance(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    if (g_pendingShader == self && entry) {
        g_pendingShader = nullptr;
        g_activePlan = getOrCompilePlan(self, entry);
    }
    if (g_activePlan && g_activePlan->canBypass && g_activePlan->shader == self && entry) {
        ++g_statBypassInstance;
        if (!g_activePlan->instanceFallbackOps.empty()) {
            executeDirectOps(self->device, self->effect, entry, g_activePlan->instanceFallbackOps);
        }

        // Preserve clip-plane upload from entry->lighting.tail0FC
        const size_t planeCount = entry->clipPlanes.size() / 16;
        if (planeCount > 0) {
            const uint8_t* ptr = entry->clipPlanes.first;
            for (size_t i = 0; i < planeCount; ++i) {
                self->device->SetClipPlane(static_cast<DWORD>(i),
                                           reinterpret_cast<const float*>(ptr + i * 16));
            }
        }
        return;
    }
    ++g_statFallbackInstance;
    g_origApplyInstance(self, entry);
}

void __attribute__((thiscall)) hookRaShaderDraw(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    if (!(g_activePlan && g_activePlan->canBypass && g_activePlan->shader == self && entry &&
          g_stateManagerPtr && *g_stateManagerPtr && g_stateMgrPreDraw)) {
        g_origDraw(self, entry);
        return;
    }

    using IntSlotFn = int (__attribute__((thiscall)) *)(void*);
    void* material = entry->material;
    void** slots = *static_cast<void***>(material);
    const int primitiveCount = reinterpret_cast<IntSlotFn>(slots[0x10 / 4])(material);
    if (!primitiveCount) return;

    // 1. Flush StateManager (+ ID3DXEffect::CommitChanges() ONLY when fallback effect state is dirty).
    if (!g_effectDirty && g_effectManagerPtr && *g_effectManagerPtr) {
        auto* effMgr = static_cast<uint8_t*>(*g_effectManagerPtr);
        void*& activeEff = *reinterpret_cast<void**>(effMgr + 0xA0);
        if (activeEff == self->effect) {
            activeEff = nullptr;
            g_stateMgrPreDraw(*g_stateManagerPtr);
            activeEff = self->effect;
            ++g_statCommitSkipped;
        } else {
            g_stateMgrPreDraw(*g_stateManagerPtr);
            ++g_statCommitRun;
        }
    } else {
        g_stateMgrPreDraw(*g_stateManagerPtr);
        g_effectDirty = false;
        ++g_statCommitRun;
    }

    // 2. Upload direct VS/PS float constants AFTER CommitChanges() so ID3DXEffect cannot overwrite them.
    executeDirectOps(self->device, self->effect, entry, g_activePlan->directConstOps);

    // 3. Issue DrawIndexedPrimitive directly.
    const int startIndex  = reinterpret_cast<IntSlotFn>(slots[0x20 / 4])(material)
                          + static_cast<int>(entry->tail10C);
    const int numVertices = reinterpret_cast<IntSlotFn>(slots[0x08 / 4])(material);
    const int minIndex    = reinterpret_cast<IntSlotFn>(slots[0x1C / 4])(material);
    const int baseVertex  = reinterpret_cast<IntSlotFn>(slots[0x18 / 4])(material);
    const int type        = reinterpret_cast<IntSlotFn>(slots[0x14 / 4])(material);
    self->device->DrawIndexedPrimitive(static_cast<D3DPRIMITIVETYPE>(type), baseVertex,
                                       static_cast<UINT>(minIndex), static_cast<UINT>(numVertices),
                                       static_cast<UINT>(startIndex), static_cast<UINT>(primitiveCount));
}

// ---------------------------------------------------------------------------
// O(N) RenderQueue::drawWalkNear replacement (replaces retail O(N^2) material scan)
// ---------------------------------------------------------------------------

struct MatBucket {
    void* material;
    uint32_t head;
    uint32_t tail;
};

struct MatHashSlot {
    void* material;
    uint32_t bucketIdx;
    uint32_t gen;
};

constexpr uint32_t kWalkNearHashMask = 4095u;
MatHashSlot g_walkNearHash[kWalkNearHashMask + 1u];
uint32_t g_walkNearGen = 0;
std::vector<MatBucket> g_walkNearBuckets;
std::vector<uint32_t> g_walkNearNext;

void __attribute__((thiscall)) hookRenderQueueDrawWalkNear(void* rawSelf) {
    auto* q = static_cast<uint8_t*>(rawSelf);
    if (!q || q[0x288] == 0) return; // !enabled

    auto& vec = *reinterpret_cast<VC71Vector<RenderQueueEntryRaw*>*>(q + 0x278);
    const uint32_t count = static_cast<uint32_t>(vec.size());
    if (count == 0) return;

    // Small queues (<= 8 entries): retail scan is <= 36 comparisons; skip hash setup.
    if (count <= 8 || !g_raBeginPass || !g_raEndPass) {
        g_origDrawWalkNear(rawSelf);
        return;
    }

    ++g_statWalkNearCalls;
    g_statWalkNearEntries += count;

    RenderQueueEntryRaw** items = vec.first;
    auto* shader = *reinterpret_cast<RaShaderRaw**>(reinterpret_cast<uint8_t*>(items[0]) + 0x138);
    if (!shader) {
        g_origDrawWalkNear(rawSelf);
        return;
    }

    // Build O(N) material buckets preserving exact first-seen material order & per-material entry order.
    if (++g_walkNearGen == 0) {
        std::memset(g_walkNearHash, 0, sizeof(g_walkNearHash));
        g_walkNearGen = 1;
    }
    const uint32_t gen = g_walkNearGen;
    g_walkNearBuckets.clear();
    g_walkNearNext.assign(count, 0xFFFFFFFFu);

    bool overflow = false;
    for (uint32_t i = 0; i < count; ++i) {
        RenderQueueEntryRaw* e = items[i];
        if (!e) continue;
        void* mat = e->material;
        uint32_t slot = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(mat) * 2654435761u) >> 20) & kWalkNearHashMask;
        uint32_t probed = 0;
        for (;;) {
            MatHashSlot& hs = g_walkNearHash[slot];
            if (hs.gen != gen) {
                const uint32_t bIdx = static_cast<uint32_t>(g_walkNearBuckets.size());
                hs.gen = gen;
                hs.material = mat;
                hs.bucketIdx = bIdx;
                g_walkNearBuckets.push_back(MatBucket{mat, i, i});
                break;
            }
            if (hs.material == mat) {
                MatBucket& b = g_walkNearBuckets[hs.bucketIdx];
                g_walkNearNext[b.tail] = i;
                b.tail = i;
                break;
            }
            slot = (slot + 1u) & kWalkNearHashMask;
            if (++probed > 256u) {
                overflow = true;
                break;
            }
        }
        if (overflow) break;
    }

    if (overflow) {
        g_origDrawWalkNear(rawSelf);
        return;
    }

    // Store queue profiler at shader + 0x154 and begin pass 0 (exact match to 0x1003BD56..0x1003BD7F)
    *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(shader) + 0x154) = q + 0x10;
    void** shVtbl = *reinterpret_cast<void***>(shader);
    if (!reinterpret_cast<FnBegin>(shVtbl[0x08 / 4])(shader, items[0])) {
        return;
    }
    g_raBeginPass(shader, 0);

    using FnApplyStreams = uint8_t (__attribute__((thiscall)) *)(void*, void*);
    const uint32_t numBuckets = static_cast<uint32_t>(g_walkNearBuckets.size());
    g_statWalkNearGroups += numBuckets;

    bool needRetailFallback = false;
    for (uint32_t b = 0; b < numBuckets; ++b) {
        const MatBucket& bucket = g_walkNearBuckets[b];
        void* mat = bucket.material;
        void** matVtbl = *reinterpret_cast<void***>(mat);
        const bool applied = reinterpret_cast<FnApplyStreams>(matVtbl[0x04 / 4])(mat, shader) != 0;
        if (!applied) {
            // Ultra-rare stream-bind failure: end pass and let retail drawWalkNear handle remaining un-zeroed entries.
            needRetailFallback = true;
            break;
        }
        RenderQueueEntryRaw* firstEntry = items[bucket.head];
        shVtbl = *reinterpret_cast<void***>(shader);
        reinterpret_cast<FnApplyTemplate>(shVtbl[0x14 / 4])(shader, firstEntry);

        uint32_t idx = bucket.head;
        while (idx != 0xFFFFFFFFu) {
            RenderQueueEntryRaw* e = items[idx];
            items[idx] = nullptr;
            reinterpret_cast<FnApplyInstance>(shVtbl[0x10 / 4])(shader, e);
            reinterpret_cast<FnDraw>(shVtbl[0x18 / 4])(shader, e);
            idx = g_walkNearNext[idx];
        }
    }

    g_raEndPass(shader);
    shVtbl = *reinterpret_cast<void***>(shader);
    reinterpret_cast<FnEnd>(shVtbl[0x0C / 4])(shader);

    if (needRetailFallback) {
        // Compact non-null remaining entries to front and invoke retail drawWalkNear
        uint32_t w = 0;
        for (uint32_t i = 0; i < count; ++i) {
            if (items[i]) items[w++] = items[i];
        }
        vec.last = vec.first + w;
        if (w > 0) g_origDrawWalkNear(rawSelf);
    }
}

bool patchVtableSlot(uint8_t* base, uintptr_t vtableRva, int slotIdx, uintptr_t expectedFnRva,
                     void* replacement, void** outOrig, const char* label, LogFn logFn) {
    void** vtbl = reinterpret_cast<void**>(base + vtableRva);
    void* expectedFn = base + expectedFnRva;
    if (vtbl[slotIdx] != expectedFn) {
        logFn("skip RaShader vslot %s[%d]: actual %p != expected %p", label, slotIdx, vtbl[slotIdx], expectedFn);
        return false;
    }
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtbl[slotIdx], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        logFn("skip RaShader vslot %s[%d]: VirtualProtect failed", label, slotIdx);
        return false;
    }
    *outOrig = vtbl[slotIdx];
    vtbl[slotIdx] = replacement;
    VirtualProtect(&vtbl[slotIdx], sizeof(void*), oldProt, &oldProt);
    return true;
}

} // namespace

bool installRaShaderHooks(HMODULE rendMod, const Config& cfg, LogFn logFn) {
    if (!rendMod || !cfg.optRaShader) return false;

    uint8_t* base = reinterpret_cast<uint8_t*>(rendMod);
    g_rendBase = base;
    g_raLogFn = logFn;
    g_raShaderConstantsPtr = reinterpret_cast<void**>(base + proffsets::renddx9::kGlobal_RaShaderConstants);
    g_stateManagerPtr = reinterpret_cast<void**>(base + proffsets::renddx9::kGlobal_StateManager);
    g_effectManagerPtr = reinterpret_cast<void**>(base + proffsets::renddx9::kGlobal_EffectManager);
    g_stateMgrPreDraw = reinterpret_cast<FnStateMgrPreDraw>(base + proffsets::renddx9::kFn_StateManagerPreDraw);
    g_raBeginPass = reinterpret_cast<FnBeginPass>(base + proffsets::renddx9::kFn_RaShader_BeginPass);
    g_raEndPass = reinterpret_cast<FnEndPass>(base + proffsets::renddx9::kFn_RaShader_EndPass);
    g_walkNearBuckets.reserve(512);
    g_walkNearNext.reserve(4096);

    using namespace proffsets::renddx9;
    g_vtVec4          = base + kVtable_RaParam_Vec4;
    g_vtTexture       = base + kVtable_RaParam_Texture;
    g_vtFloat         = base + kVtable_RaParam_Float;
    g_vtVec3          = base + kVtable_RaParam_Vec3;
    g_vtVec2          = base + kVtable_RaParam_Vec2;
    g_vtInt           = base + kVtable_RaParam_Int;
    g_vtEngineTexture = base + kVtable_RaParam_EngineTexture;
    g_vtBool          = base + kVtable_RaParam_Bool;
    g_vtFloatSplat    = base + kVtable_RaParam_FloatSplat;
    g_vtMat4          = base + kVtable_RaParam_Mat4;

    int ok = 0;
    void* origBegin = nullptr;
    void* origEnd = nullptr;
    void* origInst = nullptr;
    void* origTmpl = nullptr;
    void* origDraw = nullptr;

    ok += patchVtableSlot(base, kVtable_RaShader, kSlot_RaShader_Begin, kFn_RaShader_Begin,
                          reinterpret_cast<void*>(&hookRaShaderBegin), &origBegin, "begin", logFn);
    ok += patchVtableSlot(base, kVtable_RaShader, kSlot_RaShader_End, kFn_RaShader_End,
                          reinterpret_cast<void*>(&hookRaShaderEnd), &origEnd, "end", logFn);
    ok += patchVtableSlot(base, kVtable_RaShader, kSlot_RaShader_ApplyInstance, kFn_RaShader_ApplyInstance,
                          reinterpret_cast<void*>(&hookRaShaderApplyInstance), &origInst, "applyInstance", logFn);
    ok += patchVtableSlot(base, kVtable_RaShader, kSlot_RaShader_ApplyTemplate, kFn_RaShader_ApplyTemplate,
                          reinterpret_cast<void*>(&hookRaShaderApplyTemplate), &origTmpl, "applyTemplate", logFn);
    ok += patchVtableSlot(base, kVtable_RaShader, kSlot_RaShader_Draw, kFn_RaShader_Draw,
                          reinterpret_cast<void*>(&hookRaShaderDraw), &origDraw, "draw", logFn);

    g_origBegin = reinterpret_cast<FnBegin>(origBegin);
    g_origEnd = reinterpret_cast<FnEnd>(origEnd);
    g_origApplyInstance = reinterpret_cast<FnApplyInstance>(origInst);
    g_origApplyTemplate = reinterpret_cast<FnApplyTemplate>(origTmpl);
    g_origDraw = reinterpret_cast<FnDraw>(origDraw);

    void* origWalkNear = nullptr;
    bool okWalk = patchVtableSlot(base, kVtable_RenderQueue, kSlot_RenderQueue_DrawWalkNear,
                                  kFn_RenderQueue_DrawWalkNear,
                                  reinterpret_cast<void*>(&hookRenderQueueDrawWalkNear),
                                  &origWalkNear, "RenderQueue::drawWalkNear", logFn);
    if (okWalk) {
        g_origDrawWalkNear = reinterpret_cast<FnDrawWalkNear>(origWalkNear);
    }

    logFn("RaShader Phase 1C/1D hooks installed: %d/5 vtable slots, walkNear=%d", ok, okWalk ? 1 : 0);
    return ok == 5;
}

void logRaShaderStats(LogFn logFn) {
    if (!logFn || g_statPlansCompiled == 0) return;
    logFn("RaShader stats: plans=%llu (bypass=%llu fallback=%llu) "
          "tmplBypass=%llu instBypass=%llu constWrites=%llu texWrites=%llu texSkipped=%llu "
          "effectFallbackOps=%llu deadSkipped=%llu commitSkip=%llu commitRun=%llu",
          static_cast<unsigned long long>(g_statPlansCompiled),
          static_cast<unsigned long long>(g_statPlansBypassed),
          static_cast<unsigned long long>(g_statPlansFallback),
          static_cast<unsigned long long>(g_statBypassTemplate),
          static_cast<unsigned long long>(g_statBypassInstance),
          static_cast<unsigned long long>(g_statConstWrites),
          static_cast<unsigned long long>(g_statTexWrites),
          static_cast<unsigned long long>(g_statTexSkipped),
          static_cast<unsigned long long>(g_statEffectFallbackOps),
          static_cast<unsigned long long>(g_statDeadParamsSkipped),
          static_cast<unsigned long long>(g_statCommitSkipped),
          static_cast<unsigned long long>(g_statCommitRun));
    if (g_statWalkNearCalls > 0) {
        logFn("RenderQueue::drawWalkNear stats: calls=%llu entries=%llu groups=%llu (avgEntries=%.1f avgGroups=%.1f)",
              static_cast<unsigned long long>(g_statWalkNearCalls),
              static_cast<unsigned long long>(g_statWalkNearEntries),
              static_cast<unsigned long long>(g_statWalkNearGroups),
              static_cast<double>(g_statWalkNearEntries) / static_cast<double>(g_statWalkNearCalls),
              static_cast<double>(g_statWalkNearGroups) / static_cast<double>(g_statWalkNearCalls));
    }
    if (!g_fallbackNameCounts.empty()) {
        std::vector<std::pair<uint64_t, const char*>> top;
        top.reserve(g_fallbackNameCounts.size());
        for (const auto& kv : g_fallbackNameCounts) top.push_back({kv.second, kv.first});
        std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
        std::string line = "RaShader top fallback params:";
        const size_t lim = std::min<size_t>(top.size(), 10);
        for (size_t i = 0; i < lim; ++i) {
            char buf[96];
            std::snprintf(buf, sizeof(buf), " %s=%llu", top[i].second, static_cast<unsigned long long>(top[i].first));
            line += buf;
        }
        logFn("%s", line.c_str());
    }
}

} // namespace propti
