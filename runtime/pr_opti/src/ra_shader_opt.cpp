#include "ra_shader_opt.h"

#include <d3d9.h>
#include <d3dx9effect.h>
#include <emmintrin.h>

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

struct VC71String {
    uint32_t alval;
    union {
        char buf[16];
        const char* ptr;
    } bx;
    uint32_t len;
    uint32_t cap;

    const char* c_str() const {
        return (cap >= 16u) ? (bx.ptr ? bx.ptr : "") : bx.buf;
    }
};
static_assert(sizeof(VC71String) == 28, "VC7.1 std::string must be 28 bytes");

struct RaShaderRaw {
    void* vptr;                                        // +0x000
    void* queue;                                       // +0x004
    VC71Vector<RaBoundParameterRaw> instanceParams[5]; // +0x008..+0x057
    VC71Vector<RaBoundParameterRaw> globalParams[5];   // +0x058..+0x0A7
    VC71Vector<RaBoundParameterRaw> templateParams[5]; // +0x0A8..+0x0F7
    uint8_t pad0F8[0x20];                              // +0x0F8..+0x117
    VC71String name;                                   // +0x118..+0x133
    uint8_t pad134[0x18];                              // +0x134..+0x14B
    IDirect3DDevice9* device;                          // +0x14C
    uint8_t pad150[0x14];                              // +0x150..+0x163
    D3DXHANDLE activeTechnique;                        // +0x164
    D3DXHANDLE defaultTechnique;                       // +0x168
    ID3DXEffect* effect;                               // +0x16C
};
static_assert(offsetof(RaShaderRaw, instanceParams) == 0x008, "instanceParams offset");
static_assert(offsetof(RaShaderRaw, templateParams) == 0x0A8, "templateParams offset");
static_assert(offsetof(RaShaderRaw, name) == 0x118, "name offset");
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
    uint16_t elements;
    uint16_t structMembers;
    std::string memberDebug; // e.g. "dir(1x3),color(1x4)"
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

                            uint16_t klass = 0, rows = 0, cols = 0, elements = 0, structMembers = 0;
                            uint32_t memberInfoOff = 0;
                            std::string memberDebug;
                            if (typeOff + 16 <= ctabLen) {
                                std::memcpy(&klass, ctab + typeOff, 2);
                                std::memcpy(&rows, ctab + typeOff + 4, 2);
                                std::memcpy(&cols, ctab + typeOff + 6, 2);
                                std::memcpy(&elements, ctab + typeOff + 8, 2);
                                std::memcpy(&structMembers, ctab + typeOff + 10, 2);
                                std::memcpy(&memberInfoOff, ctab + typeOff + 12, 4);
                                if (klass == 5 && structMembers > 0 && structMembers <= 16 &&
                                    memberInfoOff + static_cast<size_t>(structMembers) * 8 <= ctabLen) {
                                    for (uint16_t mi = 0; mi < structMembers; ++mi) {
                                        uint32_t mNameOff = 0, mTypeOff = 0;
                                        std::memcpy(&mNameOff, ctab + memberInfoOff + mi * 8, 4);
                                        std::memcpy(&mTypeOff, ctab + memberInfoOff + mi * 8 + 4, 4);
                                        if (mNameOff < ctabLen) {
                                            const char* mn = reinterpret_cast<const char*>(ctab + mNameOff);
                                            uint16_t mr = 0, mc = 0;
                                            if (mTypeOff + 8 <= ctabLen) {
                                                std::memcpy(&mr, ctab + mTypeOff + 4, 2);
                                                std::memcpy(&mc, ctab + mTypeOff + 6, 2);
                                            }
                                            if (!memberDebug.empty()) memberDebug += ",";
                                            char mbuf[64];
                                            std::snprintf(mbuf, sizeof(mbuf), "%s(%ux%u)", mn, mr, mc);
                                            memberDebug += mbuf;
                                        }
                                    }
                                }
                            }
                            std::string key = lowerAscii(namePtr);
                            outMap[key] = CtabConstant{regSet, regIdx, regCnt, klass, rows, cols,
                                                       elements, structMembers, std::move(memberDebug), true};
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
    MatrixPointerArray,
    Texture,
    EngineTexture,
    LightRecordPtr,
    RenderStateBool,
    RenderStateInt,
    // Deduplicated ID3DXEffect fallback kinds (skip redundant Set* calls with identical payload)
    DedupLights68,
    DedupBool,
    DedupInt,
    DedupFloatSplat,
    DedupFloat,
    EffectFallback
};

struct DirectOp {
    uint8_t blockIdx;     // 0=material, 1=object, 2=constants, 3=lighting, 4=lightArray
    HolderKind kind;
    uint8_t vsTranspose;  // 1 if D3DXPC_MATRIX_COLUMNS in VS
    uint8_t psTranspose;  // 1 if D3DXPC_MATRIX_COLUMNS in PS
    uint8_t vsRegsPerMat; // MatrixPointerArray: float4 regs per matrix in VS (3 for 4x3 col-major, 4 for row-major)
    uint8_t psRegsPerMat; // MatrixPointerArray: float4 regs per matrix in PS
    uint8_t rsSlot;       // RenderState*: cache slot 0..3
    uint8_t rsD3dState;   // RenderState*: D3DRS_* enum value (14, 15, 24, 27)
    uint32_t byteOffset;  // offset of holder inside block (+4 is payload)
    int16_t vsReg;        // -1 if not bound in VS
    uint16_t vsCount;
    int16_t psReg;        // -1 if not bound in PS
    uint16_t psCount;
    int16_t samplerStage; // -1 if not a texture
    uint8_t dedupTag;     // 1=LightMapOffset, 2=Transparency, 3=OverGrowthAmbient, 4=PosUnpack, 5=NormalUnpack, 6=TexUnpack, 7=WindSpeed, 8=HemiMapSkyColor, 9=HeightOverTerrain, 10=InvHemiHeightScale, 11=StaticGloss
    D3DXHANDLE fallbackHandle; // used only when kind == EffectFallback / Dedup*
    const char* debugName;     // borrowed bp.desc.Name for telemetry
};

struct PassPlan {
    RaShaderRaw* shader = nullptr;
    D3DXHANDLE technique = nullptr;
    bool canBypass = false;
    bool isStm = false;
    std::vector<DirectOp> templateFallbackOps; // ID3DXEffect / Dedup ops run during applyTemplate
    std::vector<DirectOp> instanceFallbackOps; // ID3DXEffect / Dedup ops run during applyInstance
    std::vector<DirectOp> directTemplateOps;   // Direct D3D9 template const/tex ops run AFTER preDrawApply() on material switch
    std::vector<DirectOp> directConstOps;      // Direct D3D9 instance const/tex ops run AFTER preDrawApply()
};

struct CachedMaterialDip {
    void* material = nullptr;
    int primitiveCount = 0;
    int startIndexBase = 0;
    int numVertices = 0;
    int minIndex = 0;
    int baseVertex = 0;
    int primType = 0;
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

using FnDrawWalkDefault  = void (__attribute__((thiscall)) *)(void*);

uint8_t* g_rendBase = nullptr;
void** g_raShaderConstantsPtr = nullptr;
void** g_stateManagerPtr = nullptr;
void** g_effectManagerPtr = nullptr;
FnStateMgrPreDraw g_stateMgrPreDraw = nullptr;
FnBeginPass g_raBeginPass = nullptr;
FnEndPass g_raEndPass = nullptr;
FnDrawWalkNear g_origDrawWalkNear = nullptr;
FnDrawWalkDefault g_origDrawWalkDefault = nullptr;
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
void* g_vtMatrixPointerArray = nullptr;
void* g_vtMat4 = nullptr;
void* g_vtLightRecordPtr = nullptr;

std::unordered_map<uint64_t, PassPlan> g_planCache;
const PassPlan* g_activePlan = nullptr;
RaShaderRaw* g_pendingShader = nullptr;
D3DXHANDLE g_pendingTech = nullptr;

// Per-pass direct & dedup caches (reset on begin/end)
IDirect3DBaseTexture9* g_lastTex[16] = {};
bool g_lastTexValid[16] = {};
uint32_t g_directTexTouchedMask = 0;

bool g_effectDirty = true;
bool g_materialStateDirty = true;
bool g_templateDirectDirty = true;
bool g_inWalkNearBucket = false;
CachedMaterialDip g_cachedMat{};

// Direct constant dedup (cleared whenever ID3DXEffect::CommitChanges runs or on begin/end)
float g_lastLmOff[4] = {};
bool g_lastLmOffValid = false;
float g_lastOgAmb[4] = {};
bool g_lastOgAmbValid = false;
float g_lastTransp = 0.0f;
bool g_lastTranspValid = false;
float g_lastPosUnpack[4] = {};
bool g_lastPosUnpackValid = false;
float g_lastNormUnpack[2] = {};
bool g_lastNormUnpackValid = false;
float g_lastTexUnpack = 0.0f;
bool g_lastTexUnpackValid = false;
float g_lastWindSpeed = 0.0f;
bool g_lastWindSpeedValid = false;
float g_lastHemiSky[4] = {};
bool g_lastHemiSkyValid = false;
float g_lastHeightOverTerrain = 0.0f;
bool g_lastHeightOverTerrainValid = false;
float g_lastInvHemiScale = 0.0f;
bool g_lastInvHemiScaleValid = false;
float g_lastStaticGloss[4] = {};
bool g_lastStaticGlossValid = false;
uint8_t g_lastDirectLights[60] = {};
bool g_lastDirectLightsValid = false;

// Direct StateManager::SetRenderState cache (slots: 0=AlphaTest, 1=AlphaRef, 2=AlphaBlend, 3=ZWrite)
DWORD g_lastRsVal[4] = {};
bool g_lastRsValid[4] = {};

// ID3DXEffect fallback dedup (valid across an entire RaShader begin..end pass)
uint8_t g_lastLights[68] = {};
D3DXHANDLE g_lastLightsHandle = nullptr;
bool g_lastLightsValid = false;

uint8_t g_lastBoolVal = 0;
D3DXHANDLE g_lastBoolHandle = nullptr;
bool g_lastBoolValid = false;

int32_t g_lastIntVal = 0;
D3DXHANDLE g_lastIntHandle = nullptr;
bool g_lastIntValid = false;

float g_lastFsplatVal = 0.0f;
D3DXHANDLE g_lastFsplatHandle = nullptr;
bool g_lastFsplatValid = false;

float g_lastFloatVal = 0.0f;
D3DXHANDLE g_lastFloatHandle = nullptr;
bool g_lastFloatValid = false;

inline int64_t qpcNowRa() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline void resetDirectCachesAfterPreDraw() {
    std::memset(g_lastTexValid, 0, sizeof(g_lastTexValid));
    g_lastLmOffValid = false;
    g_lastOgAmbValid = false;
    g_lastTranspValid = false;
    g_lastPosUnpackValid = false;
    g_lastNormUnpackValid = false;
    g_lastTexUnpackValid = false;
    g_lastWindSpeedValid = false;
    g_lastHemiSkyValid = false;
    g_lastHeightOverTerrainValid = false;
    g_lastInvHemiScaleValid = false;
    g_lastStaticGlossValid = false;
    g_lastDirectLightsValid = false;
    g_templateDirectDirty = true;
}

inline void resetAllPassCaches() {
    resetDirectCachesAfterPreDraw();
    std::memset(g_lastRsValid, 0, sizeof(g_lastRsValid));
    g_directTexTouchedMask = 0;
    g_effectDirty = false;
    g_materialStateDirty = true;
    g_templateDirectDirty = true;
    g_lastLightsValid = false;
    g_lastLightsHandle = nullptr;
    g_lastBoolValid = false;
    g_lastBoolHandle = nullptr;
    g_lastIntValid = false;
    g_lastIntHandle = nullptr;
    g_lastFsplatValid = false;
    g_lastFsplatHandle = nullptr;
    g_lastFloatValid = false;
    g_lastFloatHandle = nullptr;
}

// Telemetry
uint64_t g_statPlansCompiled = 0;
uint64_t g_statPlansBypassed = 0;
uint64_t g_statPlansFallback = 0;
uint64_t g_statPlansStm = 0;
uint64_t g_statBypassTemplate = 0;
uint64_t g_statBypassInstance = 0;
uint64_t g_statFallbackTemplate = 0;
uint64_t g_statFallbackInstance = 0;
uint64_t g_statConstWrites = 0;
uint64_t g_statConstStaged = 0;
uint64_t g_statConstSkipped = 0;
uint64_t g_statTexWrites = 0;
uint64_t g_statTexSkipped = 0;
uint64_t g_statEffectFallbackOps = 0;
uint64_t g_statDedupSkipped = 0;
uint64_t g_statDeadParamsSkipped = 0;
uint64_t g_statCommitSkipped = 0;
uint64_t g_statPreDrawSkipped = 0;
uint64_t g_statCommitRun = 0;
uint64_t g_statWalkNearCalls = 0;
uint64_t g_statWalkNearEntries = 0;
uint64_t g_statWalkNearGroups = 0;
int64_t  g_ticksWalkNear = 0;
uint64_t g_statWalkDefCalls = 0;
uint64_t g_statWalkDefEntries = 0;
uint64_t g_statWalkDefShaderSwitches = 0;
uint64_t g_statWalkDefTmplSkipped = 0;
int64_t  g_ticksWalkDef = 0;
std::unordered_map<const char*, uint64_t> g_fallbackNameCounts;
std::vector<std::string> g_compiledPlanSummary;

inline HolderKind classifyHolderVtbl(void* vt) {
    if (vt == g_vtVec4) return HolderKind::Vec4;
    if (vt == g_vtMat4) return HolderKind::Mat4;
    if (vt == g_vtMatrixPointerArray) return HolderKind::MatrixPointerArray;
    if (vt == g_vtTexture) return HolderKind::Texture;
    if (vt == g_vtEngineTexture) return HolderKind::EngineTexture;
    if (vt == g_vtLightRecordPtr) return HolderKind::LightRecordPtr;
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
                     bool isStmShader,
                     bool isOgShader,
                     bool isBmShader,
                     bool isSmShader,
                     bool isWaterShader,
                     bool isInstanceSet,
                     std::vector<DirectOp>& outDirectOps,
                     std::vector<DirectOp>& outFallbackOps,
                     uint32_t& directCount,
                     uint32_t& fallbackCount) {
    // Shipped application order: 0 (material), 1 (object), 2 (constants), 4 (lightArray), 3 (lighting)
    static constexpr uint8_t kOrder[5] = {0, 1, 2, 4, 3};
    ID3DXEffect* effect = self->effect;
    D3DXHANDLE tech = self->activeTechnique;
    const bool isMeshShader = isStmShader || isOgShader || isBmShader || isSmShader;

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
            op.dedupTag = 0;
            op.fallbackHandle = bp.handle;
            op.debugName = rawName;

            bool resolved = false;
            bool resolvedPreDrawRs = false;
            if (kind != HolderKind::Unknown && rawName && rawName[0]) {
                std::string lname = lowerAscii(rawName);

                // 0. Technique pass render-state bindings (AlphaTest, AlphaTestRef, AlphaBlendEnable, DepthWrite)
                //    Verified in retail RaShaderBM.fx, RaShaderSM.fx, RaShaderSTM.fx, RaShaderTrunkSTMDetail.fx.
                //    Must NOT exist in VS/PS CTAB (purely pass render state -> StateManager::SetRenderState).
                if (isMeshShader &&
                    vsConsts.find(lname) == vsConsts.end() &&
                    psConsts.find(lname) == psConsts.end()) {
                    if (kind == HolderKind::Bool && lname == "alphatest") {
                        op.kind = HolderKind::RenderStateBool;
                        op.rsSlot = 0;
                        op.rsD3dState = 15; // D3DRS_ALPHATESTENABLE
                        resolvedPreDrawRs = true;
                    } else if ((isBmShader || isSmShader) && kind == HolderKind::Int && lname == "alphatestref") {
                        op.kind = HolderKind::RenderStateInt;
                        op.rsSlot = 1;
                        op.rsD3dState = 24; // D3DRS_ALPHAREF
                        resolvedPreDrawRs = true;
                    } else if (isBmShader && kind == HolderKind::Bool && lname == "alphablendenable") {
                        op.kind = HolderKind::RenderStateBool;
                        op.rsSlot = 2;
                        op.rsD3dState = 27; // D3DRS_ALPHABLENDENABLE
                        resolvedPreDrawRs = true;
                    } else if (isBmShader && kind == HolderKind::Bool && lname == "depthwrite") {
                        op.kind = HolderKind::RenderStateBool;
                        op.rsSlot = 3;
                        op.rsD3dState = 14; // D3DRS_ZWRITEENABLE
                        resolvedPreDrawRs = true;
                    }
                }

                // Strictly allowlist verified preshader-free direct bindings:
                // - Mat4 on all shaders (World, WorldViewProjection, ShadowProjMat, etc.)
                // - MatrixPointerArray on RaShaderSM (MatBones) & RaShaderBM (GeomBones)
                // - LightMapOffset (Vec4), Transparency (FloatSplat/Vec4), LightMap (Texture), Lights (Light[1])
                //   on RaShaderSTM (verified preshader-free in retail RaShaderSTM.fx).
                // - OverGrowthAmbient (Vec4), Transparency (FloatSplat/Vec4), Lights (Light[1]), WindSpeed (Float)
                //   on OverGrowth shaders (leaf/leafog/trunkog/trunkstmbase/trunkstmdetail).
                // - HemiMapSkyColor (Vec4), HeightOverTerrain (Float), InvHemiHeightScale (Float), StaticGloss (Float/Vec4),
                //   Reflectivity (Float), Lights (Light[1]), Transparency (FloatSplat/Vec4), ObjectSpaceCamPos (Vec4)
                //   on RaShaderBM & RaShaderSM.
                // - Template textures (DiffuseMap/DetailMap/NormalMap/DirtMap/CrackMap/CrackNormalMap/GIMap/CubeMap)
                //   and unpack constants (PosUnpack/NormalUnpack/TexUnpack) on STM/OG/BM/SM shaders.
                if (!resolvedPreDrawRs && (isMeshShader || isWaterShader) &&
                    (kind == HolderKind::Texture || kind == HolderKind::EngineTexture)) {
                    const char* sampName = nullptr;
                    if (isWaterShader) {
                        if (lname == "lightmap") sampName = "samplelightmap";
                        else if (lname == "cubemap") sampName = "samplecubemap";
                        else if (lname == "watermap") sampName = "samplewatermap";
                        else if (lname == "watermapframe0") sampName = "samplewatermap0";
                        else if (lname == "watermapframe1") sampName = "samplewatermap1";
                    } else if (isInstanceSet && isStmShader && kind == HolderKind::Texture && lname == "lightmap") {
                        sampName = "samplelightmap";
                    } else if (!isInstanceSet) {
                        if (lname == "diffusemap") sampName = "samplediffusemap";
                        else if (lname == "detailmap") sampName = "sampledetailmap";
                        else if (lname == "normalmap") sampName = "samplenormalmap";
                        else if (lname == "dirtmap") sampName = "sampledirtmap";
                        else if (lname == "crackmap") sampName = "samplecrackmap";
                        else if (lname == "cracknormalmap") sampName = "samplecracknormalmap";
                        else if (lname == "gimap") sampName = "samplegimap";
                        else if (lname == "cubemap") sampName = "samplecubemap";
                    }
                    if (sampName) {
                        auto itSamp = psConsts.find(sampName);
                        if (itSamp != psConsts.end() && itSamp->second.regSet == 3 && itSamp->second.regIndex < 16) {
                            op.samplerStage = static_cast<int16_t>(itSamp->second.regIndex);
                            resolved = true;
                        }
                    }
                } else if (!resolvedPreDrawRs && (isMeshShader || isWaterShader) && isInstanceSet &&
                           kind == HolderKind::LightRecordPtr && lname == "lights") {
                    // Verified in retail RaShaderSTM.fx, RaShaderBM.fx, RaShaderSM.fx & OverGrowth shaders:
                    //   struct Light { float3 pos; float3 dir; float4 color; float4 specularColor; float attenuation; };
                    auto checkLightStruct = [](const CtabConstant& c) -> bool {
                        return c.regSet == 2 && c.exclusive && c.klass == 5 &&
                               c.elements <= 1 && c.regCount >= 1 && c.regCount <= 5 &&
                               c.memberDebug == "pos(1x3),dir(1x3),color(1x4),specularColor(1x4),attenuation(1x1)";
                    };
                    bool okL = true;
                    bool foundL = false;
                    auto itVs = vsConsts.find("lights");
                    if (itVs != vsConsts.end()) {
                        if (!checkLightStruct(itVs->second)) {
                            okL = false;
                        } else {
                            op.vsReg = static_cast<int16_t>(itVs->second.regIndex);
                            op.vsCount = itVs->second.regCount;
                            foundL = true;
                        }
                    }
                    auto itPs = psConsts.find("lights");
                    if (okL && itPs != psConsts.end()) {
                        if (!checkLightStruct(itPs->second)) {
                            okL = false;
                        } else {
                            op.psReg = static_cast<int16_t>(itPs->second.regIndex);
                            op.psCount = itPs->second.regCount;
                            foundL = true;
                        }
                    }
                    if (okL && foundL) {
                        resolved = true;
                    }
                } else if (!resolvedPreDrawRs && isInstanceSet && kind == HolderKind::MatrixPointerArray &&
                           ((isSmShader && lname == "matbones") || (isBmShader && lname == "geombones"))) {
                    auto checkBoneArray = [](const CtabConstant& c, uint8_t& outTranspose, uint8_t& outRegsPerMat) -> bool {
                        if (c.regSet != 2 || !c.exclusive) return false;
                        if (c.klass != 2 && c.klass != 3) return false;
                        if (c.rows != 4 || (c.cols != 3 && c.cols != 4)) return false;
                        if (c.elements > 26) return false;
                        const uint8_t rpm = static_cast<uint8_t>((c.klass == 3) ? c.cols : c.rows);
                        const uint32_t maxElems = (c.elements > 0) ? c.elements : 1u;
                        if (c.regCount == 0 || c.regCount > maxElems * rpm) return false;
                        outTranspose = (c.klass == 3) ? 1u : 0u;
                        outRegsPerMat = rpm;
                        return true;
                    };
                    bool okB = true;
                    bool foundB = false;
                    auto itVs = vsConsts.find(lname);
                    if (itVs != vsConsts.end()) {
                        if (!checkBoneArray(itVs->second, op.vsTranspose, op.vsRegsPerMat)) {
                            okB = false;
                        } else {
                            op.vsReg = static_cast<int16_t>(itVs->second.regIndex);
                            op.vsCount = itVs->second.regCount;
                            foundB = true;
                        }
                    }
                    auto itPs = psConsts.find(lname);
                    if (okB && itPs != psConsts.end()) {
                        if (!checkBoneArray(itPs->second, op.psTranspose, op.psRegsPerMat)) {
                            okB = false;
                        } else {
                            op.psReg = static_cast<int16_t>(itPs->second.regIndex);
                            op.psCount = itPs->second.regCount;
                            foundB = true;
                        }
                    }
                    if (okB && foundB) {
                        resolved = true;
                    }
                } else if (!resolvedPreDrawRs) {
                    const bool isAllowlistedFloat =
                        (kind == HolderKind::Mat4) ||
                        (isStmShader && isInstanceSet && kind == HolderKind::Vec4 && lname == "lightmapoffset") ||
                        (isOgShader  && isInstanceSet && kind == HolderKind::Vec4 && (lname == "overgrowthambient" || lname == "objectspacecampos")) ||
                        ((isBmShader || isSmShader) && isInstanceSet && kind == HolderKind::Vec4 && (lname == "hemimapskycolor" || lname == "objectspacecampos")) ||
                        ((isBmShader || isSmShader) && isInstanceSet && kind == HolderKind::Float && lname == "heightoverterrain") ||
                        (isMeshShader && isInstanceSet && (kind == HolderKind::FloatSplat || kind == HolderKind::Vec4) && lname == "transparency") ||
                        (isOgShader  && isInstanceSet && kind == HolderKind::Float && lname == "windspeed") ||
                        (isMeshShader && !isInstanceSet && kind == HolderKind::Vec4 && lname == "posunpack") ||
                        (isMeshShader && !isInstanceSet && kind == HolderKind::Vec2 && lname == "normalunpack") ||
                        (isMeshShader && !isInstanceSet && (kind == HolderKind::Float || kind == HolderKind::FloatSplat) && lname == "texunpack") ||
                        (isBmShader  && !isInstanceSet && kind == HolderKind::Float && lname == "invhemiheightscale") ||
                        ((isBmShader || isSmShader) && !isInstanceSet && (kind == HolderKind::Float || kind == HolderKind::FloatSplat || kind == HolderKind::Vec4) && lname == "staticgloss") ||
                        ((isBmShader || isSmShader) && !isInstanceSet && kind == HolderKind::Float && lname == "reflectivity") ||
                        (isWaterShader && (kind == HolderKind::Vec4 || kind == HolderKind::Vec3) &&
                         (lname == "lightmapoffset" || lname == "specularcolor" || lname == "pointcolor" ||
                          lname == "watercolor" || lname == "waterscroll" || lname == "worldspacecampos")) ||
                        (isWaterShader && (kind == HolderKind::Float || kind == HolderKind::FloatSplat) &&
                         (lname == "specularpower" || lname == "watercycletime" || lname == "waterheight"));

                    if (isAllowlistedFloat) {
                        bool okReg = true;
                        bool foundAny = false;
                        auto checkConst = [&](const CtabConstant& c) -> bool {
                            if (c.regSet != 2 || !c.exclusive) return false;
                            if (kind == HolderKind::Mat4) {
                                return (c.klass == 2 || c.klass == 3) && c.regCount <= 4;
                            }
                            if (kind == HolderKind::Vec2) {
                                return c.klass == 1 && c.rows == 1 && c.cols == 2 && c.regCount == 1;
                            }
                            if (kind == HolderKind::Float) {
                                return (c.klass == 0 || c.klass == 1) && c.rows == 1 && (c.cols == 1 || c.cols == 4) && c.regCount == 1;
                            }
                            if (kind == HolderKind::FloatSplat) {
                                return (c.klass == 0 || c.klass == 1) && c.rows == 1 && (c.cols == 1 || c.cols == 4) && c.regCount == 1;
                            }
                            return (c.klass == 1 && c.rows == 1 && (c.cols == 3 || c.cols == 4) && c.regCount == 1);
                        };
                        auto itVs = vsConsts.find(lname);
                        if (itVs != vsConsts.end()) {
                            const auto& c = itVs->second;
                            if (!checkConst(c)) {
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
                            if (!checkConst(c)) {
                                okReg = false;
                            } else {
                                op.psReg = static_cast<int16_t>(c.regIndex);
                                op.psCount = c.regCount;
                                op.psTranspose = (c.klass == 3) ? 1u : 0u;
                                foundAny = true;
                            }
                        }
                        if (okReg && foundAny) {
                            if (lname == "lightmapoffset") op.dedupTag = 1;
                            else if (lname == "transparency") op.dedupTag = 2;
                            else if (lname == "overgrowthambient") op.dedupTag = 3;
                            else if (lname == "posunpack") op.dedupTag = 4;
                            else if (lname == "normalunpack") op.dedupTag = 5;
                            else if (lname == "texunpack") op.dedupTag = 6;
                            else if (lname == "windspeed") op.dedupTag = 7;
                            else if (lname == "hemimapskycolor") op.dedupTag = 8;
                            else if (lname == "heightoverterrain") op.dedupTag = 9;
                            else if (lname == "invhemiheightscale") op.dedupTag = 10;
                            else if (lname == "staticgloss") op.dedupTag = 11;
                            resolved = true;
                        }
                    }
                }
            }

            if (resolvedPreDrawRs) {
                // Direct StateManager::SetRenderState runs before preDrawApply (and before applyTransparentPassStates)
                ++directCount;
                outFallbackOps.push_back(op);
            } else if (resolved) {
                ++directCount;
                outDirectOps.push_back(op);
            } else {
                // For params that stay on ID3DXEffect fallback, deduplicate unchanged
                // payloads (Lights 68B, Bool, Int, Transparency FloatSplat, WindSpeed Float)
                // so identical values skip ID3DXEffect::Set* AND avoid dirtying CommitChanges()!
                if (isInstanceSet && kind == HolderKind::LightRecordPtr) {
                    op.kind = HolderKind::DedupLights68;
                } else if (kind == HolderKind::Bool) {
                    op.kind = HolderKind::DedupBool;
                } else if (kind == HolderKind::Int) {
                    op.kind = HolderKind::DedupInt;
                } else if (isInstanceSet && kind == HolderKind::FloatSplat) {
                    op.kind = HolderKind::DedupFloatSplat;
                } else if (isInstanceSet && kind == HolderKind::Float) {
                    op.kind = HolderKind::DedupFloat;
                } else {
                    op.kind = HolderKind::EffectFallback;
                }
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
    // CRITICAL: ID3DXEffect::BeginPass(0) routes SetVertexShader/SetPixelShader through
    // StateManager's deferred mirror (+0x1E80 / +0x1E88), so the D3D9 device STILL holds the
    // PREVIOUS shader until StateManager::preDrawApply() runs! Read StateManager's mirror first!
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    bool releaseVs = false;
    bool releasePs = false;
    if (g_stateManagerPtr && *g_stateManagerPtr) {
        auto* smBase = static_cast<uint8_t*>(*g_stateManagerPtr);
        vs = *reinterpret_cast<IDirect3DVertexShader9**>(smBase + 0x1E80);
        ps = *reinterpret_cast<IDirect3DPixelShader9**>(smBase + 0x1E88);
    }
    if (!vs && SUCCEEDED(dev->GetVertexShader(&vs)) && vs) releaseVs = true;
    if (!ps && SUCCEEDED(dev->GetPixelShader(&ps)) && ps) releasePs = true;

    if (vs) {
        UINT sz = 0;
        if (SUCCEEDED(vs->GetFunction(nullptr, &sz)) && sz >= 16 && sz <= 256 * 1024) {
            std::vector<DWORD> buf((sz + 3) / 4);
            if (SUCCEEDED(vs->GetFunction(buf.data(), &sz))) {
                parseShaderCtab(buf.data(), vsConsts, vsHasPres);
            }
        }
        if (releaseVs) vs->Release();
    }
    if (ps) {
        UINT sz = 0;
        if (SUCCEEDED(ps->GetFunction(nullptr, &sz)) && sz >= 16 && sz <= 256 * 1024) {
            std::vector<DWORD> buf((sz + 3) / 4);
            if (SUCCEEDED(ps->GetFunction(buf.data(), &sz))) {
                parseShaderCtab(buf.data(), psConsts, psHasPres);
            }
        }
        if (releasePs) ps->Release();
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

    std::string shaderName = lowerAscii(self->name.c_str());
    const bool isStmShader = (shaderName.rfind("stm", 0) == 0);
    // Verified preshader-free in retail RaShaderLeaf*.fx & RaShaderTrunk*.fx (shadowed/pointlight variants are pure #define wrappers):
    const bool isOgShader =
        (shaderName == "leaf" || shaderName == "leafog" || shaderName == "leafshadowed" ||
         shaderName == "leafpointlight" || shaderName == "leafpointlightshadowed" ||
         shaderName == "leafogshadowed" || shaderName == "trunkog" || shaderName == "trunkogshadowed" ||
         shaderName == "trunkstmbase" || shaderName == "trunkstmbaseshadowed" ||
         shaderName == "trunkstmdetail" || shaderName == "trunkstmdetailshadowed");
    const bool isBmShader =
        (shaderName.rfind("bm", 0) == 0 && shaderName != "bmadditive" && shaderName != "bmzonly");
    const bool isSmShader = (shaderName.rfind("sm", 0) == 0);
    const bool isWaterShader = (shaderName.rfind("water", 0) == 0);
    plan.isStm = isStmShader;

    std::unordered_map<std::string, CtabConstant> vsConsts;
    std::unordered_map<std::string, CtabConstant> psConsts;
    bool vsHasPres = false, psHasPres = false;
    parseLiveShaderCtab(self->device, vsConsts, psConsts, vsHasPres, psHasPres);

    uint32_t directCnt = 0;
    uint32_t fallbackCnt = 0;
    if ((!vsConsts.empty() || !psConsts.empty()) && !vsHasPres && !psHasPres) {
        bool okT = compileParamSet(self, entry, self->templateParams, vsConsts, psConsts,
                                   isStmShader, isOgShader, isBmShader, isSmShader, isWaterShader, false,
                                   plan.directTemplateOps, plan.templateFallbackOps, directCnt, fallbackCnt);
        bool okI = okT && compileParamSet(self, entry, self->instanceParams, vsConsts, psConsts,
                                          isStmShader, isOgShader, isBmShader, isSmShader, isWaterShader, true,
                                          plan.directConstOps, plan.instanceFallbackOps, directCnt, fallbackCnt);
        if (okI && directCnt > 0) {
            // Sort direct const ops by ascending vsReg so strictly adjacent VS writes coalesce with zero gap.
            auto sortOps = [](std::vector<DirectOp>& v) {
                std::stable_sort(v.begin(), v.end(), [](const DirectOp& a, const DirectOp& b) {
                    const int ka = (a.vsReg >= 0) ? a.vsReg : 10000;
                    const int kb = (b.vsReg >= 0) ? b.vsReg : 10000;
                    return ka < kb;
                });
            };
            sortOps(plan.directTemplateOps);
            sortOps(plan.directConstOps);
            plan.canBypass = true;
        } else {
            plan.directTemplateOps.clear();
            plan.directConstOps.clear();
            plan.templateFallbackOps.clear();
            plan.instanceFallbackOps.clear();
        }
    }

    if (plan.canBypass) {
        ++g_statPlansBypassed;
        if (isStmShader) ++g_statPlansStm;
    } else {
        ++g_statPlansFallback;
    }

    if (g_compiledPlanSummary.size() < 64) {
        std::string extra;
        if (g_compiledPlanSummary.size() < 12 && !plan.directConstOps.empty()) {
            extra += ",Ivs=";
            bool firstR = true;
            for (const auto& op : plan.directConstOps) {
                if (op.vsReg >= 0) {
                    char rbuf[32];
                    std::snprintf(rbuf, sizeof(rbuf), "%sc%d[%u]", firstR ? "" : "+", op.vsReg, op.vsCount);
                    extra += rbuf;
                    firstR = false;
                }
            }
        }
        if (isBmShader || isSmShader) {
            const char* bKey = isBmShader ? "geombones" : "matbones";
            auto itBv = vsConsts.find(bKey);
            if (itBv != vsConsts.end()) {
                char bbuf[96];
                std::snprintf(bbuf, sizeof(bbuf), ",Bvs=c%u[%u](k%u,%ux%u,e%u)",
                              itBv->second.regIndex, itBv->second.regCount,
                              itBv->second.klass, itBv->second.rows, itBv->second.cols, itBv->second.elements);
                extra += bbuf;
            }
            auto itBp = psConsts.find(bKey);
            if (itBp != psConsts.end()) {
                char bbuf[96];
                std::snprintf(bbuf, sizeof(bbuf), ",Bps=c%u[%u](k%u,%ux%u,e%u)",
                              itBp->second.regIndex, itBp->second.regCount,
                              itBp->second.klass, itBp->second.rows, itBp->second.cols, itBp->second.elements);
                extra += bbuf;
            }
        }
        char buf[256];
        std::snprintf(buf, sizeof(buf), "%s(stm=%d,byp=%d,d=%u,f=%u%s)",
                      shaderName.c_str(), isStmShader ? 1 : 0, plan.canBypass ? 1 : 0,
                      directCnt, fallbackCnt, extra.c_str());
        g_compiledPlanSummary.emplace_back(buf);
    }

    auto res = g_planCache.emplace(key, std::move(plan));
    return &res.first->second;
}

inline void transpose4x4(const float src[16], float dst[16]) {
    __m128 r0 = _mm_loadu_ps(src + 0);
    __m128 r1 = _mm_loadu_ps(src + 4);
    __m128 r2 = _mm_loadu_ps(src + 8);
    __m128 r3 = _mm_loadu_ps(src + 12);
    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
    _mm_storeu_ps(dst + 0, r0);
    _mm_storeu_ps(dst + 4, r1);
    _mm_storeu_ps(dst + 8, r2);
    _mm_storeu_ps(dst + 12, r3);
}

inline void transpose4x3(const float src[16], float dst[12]) {
    __m128 r0 = _mm_loadu_ps(src + 0);
    __m128 r1 = _mm_loadu_ps(src + 4);
    __m128 r2 = _mm_loadu_ps(src + 8);
    __m128 r3 = _mm_loadu_ps(src + 12);
    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
    _mm_storeu_ps(dst + 0, r0);
    _mm_storeu_ps(dst + 4, r1);
    _mm_storeu_ps(dst + 8, r2);
}

// Stack-only zero-gap VS constant coalescer (never sends gap registers, zero shadow table / bitmask overhead)
struct VsSpanCoalescer {
    static constexpr int kMaxRegs = 24;
    alignas(16) float buf[kMaxRegs][4];
    int startReg = -1;
    int len = 0;

    inline void flush(IDirect3DDevice9* dev) {
        if (len > 0) {
            dev->SetVertexShaderConstantF(static_cast<UINT>(startReg), &buf[0][0], static_cast<UINT>(len));
            ++g_statConstWrites;
            startReg = -1;
            len = 0;
        }
    }

    inline float* reserve(IDirect3DDevice9* dev, int reg, int count) {
        if (len > 0 && reg == startReg + len && len + count <= kMaxRegs) {
            float* dst = &buf[len][0];
            len += count;
            ++g_statConstStaged;
            return dst;
        }
        flush(dev);
        startReg = reg;
        len = count;
        ++g_statConstStaged;
        return &buf[0][0];
    }
};

void executeDirectOps(IDirect3DDevice9* dev,
                      ID3DXEffect* effect,
                      RenderQueueEntryRaw* entry,
                      const std::vector<DirectOp>& ops) {
    const size_t n = ops.size();
    if (n == 0) return;
    const DirectOp* arr = ops.data();

    uint8_t* const blocks[5] = {
        static_cast<uint8_t*>(entry->materialParameters),
        static_cast<uint8_t*>(entry->objectParameters),
        g_raShaderConstantsPtr ? static_cast<uint8_t*>(*g_raShaderConstantsPtr) : nullptr,
        entry->lighting,
        entry->lightArray
    };

    VsSpanCoalescer vsSpan;

    for (size_t i = 0; i < n; ++i) {
        const DirectOp& op = arr[i];
        uint8_t* holder = blocks[op.blockIdx] + op.byteOffset;
        const uint8_t* payload = holder + 4;

        switch (op.kind) {
        case HolderKind::Mat4: {
            const float* m = reinterpret_cast<const float*>(payload);
            const float* psSrc = nullptr;
            alignas(16) float psTmp[16];
            if (op.vsReg >= 0) {
                float* dst = vsSpan.reserve(dev, op.vsReg, op.vsCount);
                if (op.vsTranspose) {
                    if (op.vsCount == 4) {
                        transpose4x4(m, dst);
                        if (op.psReg >= 0 && op.psTranspose) psSrc = dst;
                    } else if (op.vsCount == 3) {
                        transpose4x3(m, dst);
                        if (op.psReg >= 0 && op.psTranspose && op.psCount <= 3) psSrc = dst;
                    } else {
                        transpose4x4(m, psTmp);
                        std::memcpy(dst, psTmp, static_cast<size_t>(op.vsCount) * 16u);
                        if (op.psReg >= 0 && op.psTranspose) psSrc = psTmp;
                    }
                } else {
                    std::memcpy(dst, m, static_cast<size_t>(op.vsCount) * 16u);
                }
            }
            if (op.psReg >= 0) {
                const float* src = m;
                if (op.psTranspose) {
                    if (psSrc) {
                        src = psSrc;
                    } else {
                        transpose4x4(m, psTmp);
                        src = psTmp;
                    }
                }
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), src, op.psCount);
                ++g_statConstWrites;
                ++g_statConstStaged;
            }
            break;
        }
        case HolderKind::MatrixPointerArray: {
            const float* const* ptrs = *reinterpret_cast<const float* const* const*>(payload);
            const uint32_t rawCount = *reinterpret_cast<const uint32_t*>(payload + 4);
            if (!ptrs || rawCount == 0) break;
            const uint32_t nMat = (rawCount <= 26u) ? rawCount : 26u;

            auto packBones = [](float* dst, const float* const* srcPtrs, uint32_t mats,
                                uint8_t transpose, uint8_t rpm, uint32_t maxRegs) -> uint32_t {
                uint32_t totalRegs = mats * static_cast<uint32_t>(rpm);
                if (totalRegs > maxRegs) totalRegs = maxRegs;
                const uint32_t neededMats = (totalRegs + rpm - 1u) / rpm;
                float* out = dst;
                if (transpose) {
                    for (uint32_t k = 0; k < neededMats; ++k) {
                        const float* m = srcPtrs[k];
                        if (!m) {
                            std::memset(out, 0, static_cast<size_t>(rpm) * 16u);
                        } else {
                            out[0] = m[0]; out[1] = m[4]; out[2]  = m[8];  out[3]  = m[12];
                            if (rpm >= 2) { out[4] = m[1]; out[5] = m[5]; out[6]  = m[9];  out[7]  = m[13]; }
                            if (rpm >= 3) { out[8] = m[2]; out[9] = m[6]; out[10] = m[10]; out[11] = m[14]; }
                            if (rpm >= 4) { out[12] = m[3]; out[13] = m[7]; out[14] = m[11]; out[15] = m[15]; }
                        }
                        out += static_cast<size_t>(rpm) * 4u;
                    }
                } else {
                    const size_t bytesPerMat = static_cast<size_t>(rpm) * 16u;
                    for (uint32_t k = 0; k < neededMats; ++k) {
                        const float* m = srcPtrs[k];
                        if (!m) std::memset(out, 0, bytesPerMat);
                        else    std::memcpy(out, m, bytesPerMat);
                        out += static_cast<size_t>(rpm) * 4u;
                    }
                }
                return totalRegs;
            };

            alignas(16) float buf[26 * 16];
            bool packedVs = false;
            if (op.vsReg >= 0 && op.vsCount > 0 && op.vsRegsPerMat > 0) {
                vsSpan.flush(dev);
                const uint32_t regs = packBones(buf, ptrs, nMat, op.vsTranspose, op.vsRegsPerMat, op.vsCount);
                if (regs > 0) {
                    dev->SetVertexShaderConstantF(static_cast<UINT>(op.vsReg), buf, regs);
                    ++g_statConstWrites;
                    ++g_statConstStaged;
                }
                packedVs = true;
            }
            if (op.psReg >= 0 && op.psCount > 0 && op.psRegsPerMat > 0) {
                uint32_t regs = 0;
                if (packedVs && op.psTranspose == op.vsTranspose && op.psRegsPerMat == op.vsRegsPerMat &&
                    op.psCount <= op.vsCount) {
                    regs = std::min<uint32_t>(nMat * static_cast<uint32_t>(op.psRegsPerMat), op.psCount);
                } else {
                    regs = packBones(buf, ptrs, nMat, op.psTranspose, op.psRegsPerMat, op.psCount);
                }
                if (regs > 0) {
                    dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), buf, regs);
                    ++g_statConstWrites;
                    ++g_statConstStaged;
                }
            }
            break;
        }
        case HolderKind::RenderStateBool:
        case HolderKind::RenderStateInt: {
            const DWORD val = (op.kind == HolderKind::RenderStateBool)
                ? ((*payload != 0) ? 1u : 0u)
                : static_cast<DWORD>(*reinterpret_cast<const int32_t*>(payload));
            const uint8_t slot = op.rsSlot;
            if (g_lastRsValid[slot] && g_lastRsVal[slot] == val) {
                ++g_statConstSkipped;
                break;
            }
            if (g_stateManagerPtr && *g_stateManagerPtr) {
                using FnSetRS = HRESULT (__stdcall *)(void*, DWORD, DWORD);
                void* sm = *g_stateManagerPtr;
                void** vt = *reinterpret_cast<void***>(sm);
                reinterpret_cast<FnSetRS>(vt[0x1C / 4])(sm, static_cast<DWORD>(op.rsD3dState), val);
                g_lastRsVal[slot] = val;
                g_lastRsValid[slot] = true;
                g_materialStateDirty = true;
                ++g_statConstWrites;
            }
            break;
        }
        case HolderKind::Vec4: {
            const float* v = reinterpret_cast<const float*>(payload);
            if (op.dedupTag == 1) {
                if (g_lastLmOffValid && std::memcmp(g_lastLmOff, v, 16) == 0) {
                    ++g_statConstSkipped;
                    break;
                }
                std::memcpy(g_lastLmOff, v, 16);
                g_lastLmOffValid = true;
            } else if (op.dedupTag == 3) {
                if (g_lastOgAmbValid && std::memcmp(g_lastOgAmb, v, 16) == 0) {
                    ++g_statConstSkipped;
                    break;
                }
                std::memcpy(g_lastOgAmb, v, 16);
                g_lastOgAmbValid = true;
            } else if (op.dedupTag == 4) {
                if (g_lastPosUnpackValid && std::memcmp(g_lastPosUnpack, v, 16) == 0) {
                    ++g_statConstSkipped;
                    break;
                }
                std::memcpy(g_lastPosUnpack, v, 16);
                g_lastPosUnpackValid = true;
            } else if (op.dedupTag == 8) {
                if (g_lastHemiSkyValid && std::memcmp(g_lastHemiSky, v, 16) == 0) {
                    ++g_statConstSkipped;
                    break;
                }
                std::memcpy(g_lastHemiSky, v, 16);
                g_lastHemiSkyValid = true;
            } else if (op.dedupTag == 11) {
                if (g_lastStaticGlossValid && std::memcmp(g_lastStaticGloss, v, 16) == 0) {
                    ++g_statConstSkipped;
                    break;
                }
                std::memcpy(g_lastStaticGloss, v, 16);
                g_lastStaticGlossValid = true;
            }
            if (op.vsReg >= 0) {
                float* dst = vsSpan.reserve(dev, op.vsReg, 1);
                _mm_store_ps(dst, _mm_loadu_ps(v));
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), v, 1);
                ++g_statConstWrites;
                ++g_statConstStaged;
            }
            break;
        }
        case HolderKind::Vec3: {
            const float* v = reinterpret_cast<const float*>(payload);
            alignas(16) float tmp[4] = {v[0], v[1], v[2], 0.0f};
            if (op.vsReg >= 0) {
                float* dst = vsSpan.reserve(dev, op.vsReg, 1);
                _mm_store_ps(dst, _mm_load_ps(tmp));
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++g_statConstWrites;
                ++g_statConstStaged;
            }
            break;
        }
        case HolderKind::Vec2: {
            const float* v = reinterpret_cast<const float*>(payload);
            if (op.dedupTag == 5) {
                if (g_lastNormUnpackValid && std::memcmp(g_lastNormUnpack, v, 8) == 0) {
                    ++g_statConstSkipped;
                    break;
                }
                std::memcpy(g_lastNormUnpack, v, 8);
                g_lastNormUnpackValid = true;
            }
            alignas(16) float tmp[4] = {v[0], v[1], 0.0f, 0.0f};
            if (op.vsReg >= 0) {
                float* dst = vsSpan.reserve(dev, op.vsReg, 1);
                _mm_store_ps(dst, _mm_load_ps(tmp));
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++g_statConstWrites;
                ++g_statConstStaged;
            }
            break;
        }
        case HolderKind::Float:
        case HolderKind::FloatSplat: {
            const float f = *reinterpret_cast<const float*>(payload);
            if (op.dedupTag == 2) {
                if (g_lastTranspValid && g_lastTransp == f) {
                    ++g_statConstSkipped;
                    break;
                }
                g_lastTransp = f;
                g_lastTranspValid = true;
            } else if (op.dedupTag == 6) {
                if (g_lastTexUnpackValid && g_lastTexUnpack == f) {
                    ++g_statConstSkipped;
                    break;
                }
                g_lastTexUnpack = f;
                g_lastTexUnpackValid = true;
            } else if (op.dedupTag == 7) {
                if (g_lastWindSpeedValid && g_lastWindSpeed == f) {
                    ++g_statConstSkipped;
                    break;
                }
                g_lastWindSpeed = f;
                g_lastWindSpeedValid = true;
            } else if (op.dedupTag == 9) {
                if (g_lastHeightOverTerrainValid && g_lastHeightOverTerrain == f) {
                    ++g_statConstSkipped;
                    break;
                }
                g_lastHeightOverTerrain = f;
                g_lastHeightOverTerrainValid = true;
            } else if (op.dedupTag == 10) {
                if (g_lastInvHemiScaleValid && g_lastInvHemiScale == f) {
                    ++g_statConstSkipped;
                    break;
                }
                g_lastInvHemiScale = f;
                g_lastInvHemiScaleValid = true;
            } else if (op.dedupTag == 11) {
                if (g_lastStaticGlossValid && g_lastStaticGloss[0] == f) {
                    ++g_statConstSkipped;
                    break;
                }
                g_lastStaticGloss[0] = g_lastStaticGloss[1] = g_lastStaticGloss[2] = g_lastStaticGloss[3] = f;
                g_lastStaticGlossValid = true;
            }
            alignas(16) float tmp[4] = {f, f, f, f};
            if (op.vsReg >= 0) {
                float* dst = vsSpan.reserve(dev, op.vsReg, 1);
                _mm_store_ps(dst, _mm_set1_ps(f));
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++g_statConstWrites;
                ++g_statConstStaged;
            }
            break;
        }
        case HolderKind::Int: {
            const float f = static_cast<float>(*reinterpret_cast<const int32_t*>(payload));
            alignas(16) float tmp[4] = {f, f, f, f};
            if (op.vsReg >= 0) {
                float* dst = vsSpan.reserve(dev, op.vsReg, 1);
                _mm_store_ps(dst, _mm_set1_ps(f));
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++g_statConstWrites;
                ++g_statConstStaged;
            }
            break;
        }
        case HolderKind::Bool: {
            const float f = (*payload != 0) ? 1.0f : 0.0f;
            alignas(16) float tmp[4] = {f, f, f, f};
            if (op.vsReg >= 0) {
                float* dst = vsSpan.reserve(dev, op.vsReg, 1);
                _mm_store_ps(dst, _mm_set1_ps(f));
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), tmp, 1);
                ++g_statConstWrites;
                ++g_statConstStaged;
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
                g_directTexTouchedMask |= (1u << static_cast<uint32_t>(st));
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
                g_directTexTouchedMask |= (1u << static_cast<uint32_t>(st));
                ++g_statTexWrites;
            }
            break;
        }
        case HolderKind::LightRecordPtr: {
            const float* f = *reinterpret_cast<const float* const*>(payload);
            if (!f || (op.vsReg < 0 && op.psReg < 0)) break;
            if (g_lastDirectLightsValid && std::memcmp(g_lastDirectLights, f, 60) == 0) {
                ++g_statConstSkipped;
                break;
            }
            std::memcpy(g_lastDirectLights, f, 60);
            g_lastDirectLightsValid = true;
            alignas(16) float regs[5][4];
            regs[0][0] = f[0];  regs[0][1] = f[1];  regs[0][2] = f[2];  regs[0][3] = 0.0f; // pos
            regs[1][0] = f[3];  regs[1][1] = f[4];  regs[1][2] = f[5];  regs[1][3] = 0.0f; // dir
            regs[2][0] = f[6];  regs[2][1] = f[7];  regs[2][2] = f[8];  regs[2][3] = f[9]; // color
            regs[3][0] = f[10]; regs[3][1] = f[11]; regs[3][2] = f[12]; regs[3][3] = f[13];// specularColor
            regs[4][0] = f[14]; regs[4][1] = 0.0f;  regs[4][2] = 0.0f;  regs[4][3] = 0.0f; // attenuation
            if (op.vsReg >= 0) {
                float* dst = vsSpan.reserve(dev, op.vsReg, op.vsCount);
                std::memcpy(dst, &regs[0][0], static_cast<size_t>(op.vsCount) * 16u);
            }
            if (op.psReg >= 0) {
                dev->SetPixelShaderConstantF(static_cast<UINT>(op.psReg), &regs[0][0], op.psCount);
                ++g_statConstWrites;
                ++g_statConstStaged;
            }
            break;
        }
        case HolderKind::DedupLights68: {
            const void* lightPtr = *reinterpret_cast<const void* const*>(payload);
            if (lightPtr && g_lastLightsValid && g_lastLightsHandle == op.fallbackHandle &&
                std::memcmp(g_lastLights, lightPtr, 68) == 0) {
                ++g_statDedupSkipped;
                break;
            }
            using ApplyFn = int (__attribute__((thiscall)) *)(void*, void*, D3DXHANDLE);
            void** vt = *reinterpret_cast<void***>(holder);
            reinterpret_cast<ApplyFn>(vt[0])(holder, effect, op.fallbackHandle);
            if (lightPtr) {
                std::memcpy(g_lastLights, lightPtr, 68);
                g_lastLightsHandle = op.fallbackHandle;
                g_lastLightsValid = true;
            } else {
                g_lastLightsValid = false;
            }
            g_effectDirty = true;
            ++g_statEffectFallbackOps;
            if (op.debugName) ++g_fallbackNameCounts[op.debugName];
            break;
        }
        case HolderKind::DedupBool: {
            const uint8_t bval = *payload;
            if (g_lastBoolValid && g_lastBoolHandle == op.fallbackHandle && g_lastBoolVal == bval) {
                ++g_statDedupSkipped;
                break;
            }
            using ApplyFn = int (__attribute__((thiscall)) *)(void*, void*, D3DXHANDLE);
            void** vt = *reinterpret_cast<void***>(holder);
            reinterpret_cast<ApplyFn>(vt[0])(holder, effect, op.fallbackHandle);
            g_lastBoolVal = bval;
            g_lastBoolHandle = op.fallbackHandle;
            g_lastBoolValid = true;
            g_effectDirty = true;
            ++g_statEffectFallbackOps;
            if (op.debugName) ++g_fallbackNameCounts[op.debugName];
            break;
        }
        case HolderKind::DedupInt: {
            const int32_t ival = *reinterpret_cast<const int32_t*>(payload);
            if (g_lastIntValid && g_lastIntHandle == op.fallbackHandle && g_lastIntVal == ival) {
                ++g_statDedupSkipped;
                break;
            }
            using ApplyFn = int (__attribute__((thiscall)) *)(void*, void*, D3DXHANDLE);
            void** vt = *reinterpret_cast<void***>(holder);
            reinterpret_cast<ApplyFn>(vt[0])(holder, effect, op.fallbackHandle);
            g_lastIntVal = ival;
            g_lastIntHandle = op.fallbackHandle;
            g_lastIntValid = true;
            g_effectDirty = true;
            ++g_statEffectFallbackOps;
            if (op.debugName) ++g_fallbackNameCounts[op.debugName];
            break;
        }
        case HolderKind::DedupFloatSplat: {
            const float fval = *reinterpret_cast<const float*>(payload);
            if (g_lastFsplatValid && g_lastFsplatHandle == op.fallbackHandle && g_lastFsplatVal == fval) {
                ++g_statDedupSkipped;
                break;
            }
            using ApplyFn = int (__attribute__((thiscall)) *)(void*, void*, D3DXHANDLE);
            void** vt = *reinterpret_cast<void***>(holder);
            reinterpret_cast<ApplyFn>(vt[0])(holder, effect, op.fallbackHandle);
            g_lastFsplatVal = fval;
            g_lastFsplatHandle = op.fallbackHandle;
            g_lastFsplatValid = true;
            g_effectDirty = true;
            ++g_statEffectFallbackOps;
            if (op.debugName) ++g_fallbackNameCounts[op.debugName];
            break;
        }
        case HolderKind::DedupFloat: {
            const float fval = *reinterpret_cast<const float*>(payload);
            if (g_lastFloatValid && g_lastFloatHandle == op.fallbackHandle && g_lastFloatVal == fval) {
                ++g_statDedupSkipped;
                break;
            }
            using ApplyFn = int (__attribute__((thiscall)) *)(void*, void*, D3DXHANDLE);
            void** vt = *reinterpret_cast<void***>(holder);
            reinterpret_cast<ApplyFn>(vt[0])(holder, effect, op.fallbackHandle);
            g_lastFloatVal = fval;
            g_lastFloatHandle = op.fallbackHandle;
            g_lastFloatValid = true;
            g_effectDirty = true;
            ++g_statEffectFallbackOps;
            if (op.debugName) ++g_fallbackNameCounts[op.debugName];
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
    vsSpan.flush(dev);
}

// ---------------------------------------------------------------------------
// RaShader vtable hooks
// ---------------------------------------------------------------------------

uint32_t __attribute__((thiscall)) hookRaShaderBegin(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    tryAttachLightManagerHook();
    g_activePlan = nullptr;
    g_pendingShader = nullptr;
    g_pendingTech = nullptr;
    g_cachedMat.material = nullptr;
    resetAllPassCaches();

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
    // Restore any texture stages bypassed directly onto D3D9 so StateManager's mirror stays 100% in sync.
    if (g_directTexTouchedMask != 0 && self && self->device && g_stateManagerPtr && *g_stateManagerPtr) {
        auto* smBase = static_cast<uint8_t*>(*g_stateManagerPtr);
        for (uint32_t st = 0; st < 16; ++st) {
            if (g_directTexTouchedMask & (1u << st)) {
                auto* smTex = *reinterpret_cast<IDirect3DBaseTexture9**>(smBase + 0x1204 + 4 + st * 16);
                if (!g_lastTexValid[st] || g_lastTex[st] != smTex) {
                    self->device->SetTexture(static_cast<DWORD>(st), smTex);
                }
            }
        }
    }
    g_activePlan = nullptr;
    g_pendingShader = nullptr;
    g_pendingTech = nullptr;
    g_cachedMat.material = nullptr;
    resetAllPassCaches();
    g_origEnd(self);
}

void __attribute__((thiscall)) hookRaShaderApplyTemplate(RaShaderRaw* self, RenderQueueEntryRaw* entry) {
    if (g_pendingShader == self && entry) {
        g_pendingShader = nullptr;
        g_activePlan = getOrCompilePlan(self, entry);
    }
    g_materialStateDirty = true;
    g_templateDirectDirty = true;
    if (g_activePlan && g_activePlan->canBypass && g_activePlan->shader == self && entry) {
        ++g_statBypassTemplate;
        if (!g_activePlan->templateFallbackOps.empty()) {
            executeDirectOps(self->device, self->effect, entry, g_activePlan->templateFallbackOps);
        }
        return;
    }
    ++g_statFallbackTemplate;
    g_effectDirty = true;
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
    int primitiveCount = 0;
    int startIndexBase = 0;
    int numVertices = 0;
    int minIndex = 0;
    int baseVertex = 0;
    int primType = 0;

    if (g_inWalkNearBucket && g_cachedMat.material == material) {
        primitiveCount = g_cachedMat.primitiveCount;
        if (!primitiveCount) return;
        startIndexBase = g_cachedMat.startIndexBase;
        numVertices    = g_cachedMat.numVertices;
        minIndex       = g_cachedMat.minIndex;
        baseVertex     = g_cachedMat.baseVertex;
        primType       = g_cachedMat.primType;
    } else {
        void** slots = *static_cast<void***>(material);
        primitiveCount = reinterpret_cast<IntSlotFn>(slots[0x10 / 4])(material);
        if (!primitiveCount) {
            if (g_inWalkNearBucket) {
                g_cachedMat.material = material;
                g_cachedMat.primitiveCount = 0;
            }
            return;
        }
        startIndexBase = reinterpret_cast<IntSlotFn>(slots[0x20 / 4])(material);
        numVertices    = reinterpret_cast<IntSlotFn>(slots[0x08 / 4])(material);
        minIndex       = reinterpret_cast<IntSlotFn>(slots[0x1C / 4])(material);
        baseVertex     = reinterpret_cast<IntSlotFn>(slots[0x18 / 4])(material);
        primType       = reinterpret_cast<IntSlotFn>(slots[0x14 / 4])(material);
        if (g_inWalkNearBucket) {
            g_cachedMat.material       = material;
            g_cachedMat.primitiveCount = primitiveCount;
            g_cachedMat.startIndexBase = startIndexBase;
            g_cachedMat.numVertices    = numVertices;
            g_cachedMat.minIndex       = minIndex;
            g_cachedMat.baseVertex     = baseVertex;
            g_cachedMat.primType       = primType;
        }
    }

    // 1. Flush StateManager (+ ID3DXEffect::CommitChanges()) ONLY when needed!
    //    Inside a same-material run, after draw #1 flushes streams/template/effect,
    //    draws #2..#N with !g_effectDirty && !g_materialStateDirty need NEITHER CommitChanges NOR preDrawApply!
    if (g_inWalkNearBucket && !g_effectDirty && !g_materialStateDirty) {
        ++g_statPreDrawSkipped;
        ++g_statCommitSkipped;
    } else if (!g_effectDirty && g_effectManagerPtr && *g_effectManagerPtr) {
        auto* effMgr = static_cast<uint8_t*>(*g_effectManagerPtr);
        void*& activeEff = *reinterpret_cast<void**>(effMgr + 0xA0);
        if (activeEff == self->effect) {
            activeEff = nullptr;
            g_stateMgrPreDraw(*g_stateManagerPtr);
            activeEff = self->effect;
            ++g_statCommitSkipped;
        } else {
            g_stateMgrPreDraw(*g_stateManagerPtr);
            resetDirectCachesAfterPreDraw();
            ++g_statCommitRun;
        }
        g_materialStateDirty = false;
    } else {
        g_stateMgrPreDraw(*g_stateManagerPtr);
        g_effectDirty = false;
        g_materialStateDirty = false;
        resetDirectCachesAfterPreDraw();
        ++g_statCommitRun;
    }

    // 2. Upload direct template constants/textures on material switch (or after CommitChanges)
    if (g_templateDirectDirty) {
        if (!g_activePlan->directTemplateOps.empty()) {
            executeDirectOps(self->device, self->effect, entry, g_activePlan->directTemplateOps);
        }
        g_templateDirectDirty = false;
    }

    // 3. Upload direct VS/PS instance float constants + LightMap texture AFTER preDrawApply()
    executeDirectOps(self->device, self->effect, entry, g_activePlan->directConstOps);

    // 4. Issue DrawIndexedPrimitive directly.
    const int startIndex = startIndexBase + static_cast<int>(entry->tail10C);
    self->device->DrawIndexedPrimitive(static_cast<D3DPRIMITIVETYPE>(primType), baseVertex,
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
    const int64_t t0 = qpcNowRa();
    auto* q = static_cast<uint8_t*>(rawSelf);
    if (!q || q[0x288] == 0) return; // !enabled

    auto& vec = *reinterpret_cast<VC71Vector<RenderQueueEntryRaw*>*>(q + 0x278);
    const uint32_t count = static_cast<uint32_t>(vec.size());
    if (count == 0) return;

    // Small queues (<= 8 entries): retail scan is <= 36 comparisons; skip hash setup.
    if (count <= 8 || !g_raBeginPass || !g_raEndPass) {
        g_origDrawWalkNear(rawSelf);
        g_ticksWalkNear += (qpcNowRa() - t0);
        return;
    }

    ++g_statWalkNearCalls;
    g_statWalkNearEntries += count;

    RenderQueueEntryRaw** items = vec.first;
    auto* shader = *reinterpret_cast<RaShaderRaw**>(reinterpret_cast<uint8_t*>(items[0]) + 0x138);
    if (!shader) {
        g_origDrawWalkNear(rawSelf);
        g_ticksWalkNear += (qpcNowRa() - t0);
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
        g_ticksWalkNear += (qpcNowRa() - t0);
        return;
    }

    // Store queue profiler at shader + 0x154 and begin pass 0 (exact match to 0x1003BD56..0x1003BD7F)
    *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(shader) + 0x154) = q + 0x10;
    void** shVtbl = *reinterpret_cast<void***>(shader);
    if (!reinterpret_cast<FnBegin>(shVtbl[0x08 / 4])(shader, items[0])) {
        g_ticksWalkNear += (qpcNowRa() - t0);
        return;
    }
    g_raBeginPass(shader, 0);

    using FnApplyStreams = uint8_t (__attribute__((thiscall)) *)(void*, void*);
    using IntSlotFn = int (__attribute__((thiscall)) *)(void*);
    const uint32_t numBuckets = static_cast<uint32_t>(g_walkNearBuckets.size());
    g_statWalkNearGroups += numBuckets;

    const uint32_t* const nextArr = g_walkNearNext.data();
    uint32_t failedBucket = numBuckets;
    for (uint32_t b = 0; b < numBuckets; ++b) {
        const MatBucket& bucket = g_walkNearBuckets[b];
        void* mat = bucket.material;
        void** matVtbl = *reinterpret_cast<void***>(mat);
        const bool applied = reinterpret_cast<FnApplyStreams>(matVtbl[0x04 / 4])(mat, shader) != 0;
        if (!applied) {
            // Ultra-rare stream-bind failure: end pass and let retail drawWalkNear handle remaining buckets.
            failedBucket = b;
            break;
        }
        g_materialStateDirty = true;
        g_cachedMat.material = nullptr;
        RenderQueueEntryRaw* firstEntry = items[bucket.head];
        shVtbl = *reinterpret_cast<void***>(shader);
        reinterpret_cast<FnApplyTemplate>(shVtbl[0x14 / 4])(shader, firstEntry);

        const PassPlan* plan = g_activePlan;
        const bool canFastLoop =
            (plan && plan->canBypass && plan->shader == shader &&
             g_stateManagerPtr && *g_stateManagerPtr && g_stateMgrPreDraw &&
             shVtbl[0x10 / 4] == reinterpret_cast<void*>(&hookRaShaderApplyInstance) &&
             shVtbl[0x18 / 4] == reinterpret_cast<void*>(&hookRaShaderDraw));

        if (canFastLoop) {
            // Fetch material DIP parameters ONCE for the entire bucket
            const int primitiveCount = reinterpret_cast<IntSlotFn>(matVtbl[0x10 / 4])(mat);
            if (!primitiveCount) continue;
            const int startIndexBase = reinterpret_cast<IntSlotFn>(matVtbl[0x20 / 4])(mat);
            const int numVertices    = reinterpret_cast<IntSlotFn>(matVtbl[0x08 / 4])(mat);
            const int minIndex       = reinterpret_cast<IntSlotFn>(matVtbl[0x1C / 4])(mat);
            const int baseVertex     = reinterpret_cast<IntSlotFn>(matVtbl[0x18 / 4])(mat);
            const D3DPRIMITIVETYPE primType =
                static_cast<D3DPRIMITIVETYPE>(reinterpret_cast<IntSlotFn>(matVtbl[0x14 / 4])(mat));

            IDirect3DDevice9* const dev = shader->device;
            ID3DXEffect* const eff = shader->effect;
            const bool hasInstFallback = !plan->instanceFallbackOps.empty();

            uint32_t idx = bucket.head;
            uint64_t bucketCount = 0;

            // Entry 0: flush StateManager::preDrawApply (skipping CommitChanges if !g_effectDirty) + template ops
            {
                RenderQueueEntryRaw* e = firstEntry;
                const uint32_t nextIdx = nextArr[idx];
                if (nextIdx != 0xFFFFFFFFu) {
                    RenderQueueEntryRaw* ne = items[nextIdx];
                    _mm_prefetch(reinterpret_cast<const char*>(ne), _MM_HINT_T0);
                    _mm_prefetch(reinterpret_cast<const char*>(ne->objectParameters), _MM_HINT_T0);
                }

                if (hasInstFallback) {
                    executeDirectOps(dev, eff, e, plan->instanceFallbackOps);
                }
                if (__builtin_expect(e->clipPlanes.first != e->clipPlanes.last, 0)) {
                    const size_t planeCount = e->clipPlanes.size() / 16;
                    const uint8_t* ptr = e->clipPlanes.first;
                    for (size_t ci = 0; ci < planeCount; ++ci) {
                        dev->SetClipPlane(static_cast<DWORD>(ci),
                                          reinterpret_cast<const float*>(ptr + ci * 16));
                    }
                }

                if (!g_effectDirty && g_effectManagerPtr && *g_effectManagerPtr) {
                    auto* effMgr = static_cast<uint8_t*>(*g_effectManagerPtr);
                    void*& activeEff = *reinterpret_cast<void**>(effMgr + 0xA0);
                    if (activeEff == eff) {
                        activeEff = nullptr;
                        g_stateMgrPreDraw(*g_stateManagerPtr);
                        activeEff = eff;
                        ++g_statCommitSkipped;
                    } else {
                        g_stateMgrPreDraw(*g_stateManagerPtr);
                        resetDirectCachesAfterPreDraw();
                        ++g_statCommitRun;
                    }
                } else {
                    g_stateMgrPreDraw(*g_stateManagerPtr);
                    g_effectDirty = false;
                    resetDirectCachesAfterPreDraw();
                    ++g_statCommitRun;
                }
                g_materialStateDirty = false;

                if (g_templateDirectDirty) {
                    if (!plan->directTemplateOps.empty()) {
                        executeDirectOps(dev, eff, e, plan->directTemplateOps);
                    }
                    g_templateDirectDirty = false;
                }
                executeDirectOps(dev, eff, e, plan->directConstOps);

                const int startIndex = startIndexBase + static_cast<int>(e->tail10C);
                dev->DrawIndexedPrimitive(primType, baseVertex,
                                          static_cast<UINT>(minIndex), static_cast<UINT>(numVertices),
                                          static_cast<UINT>(startIndex), static_cast<UINT>(primitiveCount));
                ++bucketCount;
                idx = nextIdx;
            }

            // Entries 1..N: ultra-tight loop — zero virtual ApplyInstance/Draw calls, zero StateManager checks
            if (!hasInstFallback) {
                while (idx != 0xFFFFFFFFu) {
                    RenderQueueEntryRaw* e = items[idx];
                    const uint32_t nextIdx = nextArr[idx];
                    if (nextIdx != 0xFFFFFFFFu) {
                        RenderQueueEntryRaw* ne = items[nextIdx];
                        _mm_prefetch(reinterpret_cast<const char*>(ne), _MM_HINT_T0);
                        _mm_prefetch(reinterpret_cast<const char*>(ne->objectParameters), _MM_HINT_T0);
                    }
                    if (__builtin_expect(e->clipPlanes.first != e->clipPlanes.last, 0)) {
                        const size_t planeCount = e->clipPlanes.size() / 16;
                        const uint8_t* ptr = e->clipPlanes.first;
                        for (size_t ci = 0; ci < planeCount; ++ci) {
                            dev->SetClipPlane(static_cast<DWORD>(ci),
                                              reinterpret_cast<const float*>(ptr + ci * 16));
                        }
                    }
                    executeDirectOps(dev, eff, e, plan->directConstOps);

                    const int startIndex = startIndexBase + static_cast<int>(e->tail10C);
                    dev->DrawIndexedPrimitive(primType, baseVertex,
                                              static_cast<UINT>(minIndex), static_cast<UINT>(numVertices),
                                              static_cast<UINT>(startIndex), static_cast<UINT>(primitiveCount));
                    ++bucketCount;
                    idx = nextIdx;
                }
                g_statBypassInstance += bucketCount;
                if (bucketCount > 1) {
                    g_statPreDrawSkipped += (bucketCount - 1);
                    g_statCommitSkipped  += (bucketCount - 1);
                }
            } else {
                while (idx != 0xFFFFFFFFu) {
                    RenderQueueEntryRaw* e = items[idx];
                    const uint32_t nextIdx = nextArr[idx];
                    executeDirectOps(dev, eff, e, plan->instanceFallbackOps);
                    if (__builtin_expect(e->clipPlanes.first != e->clipPlanes.last, 0)) {
                        const size_t planeCount = e->clipPlanes.size() / 16;
                        const uint8_t* ptr = e->clipPlanes.first;
                        for (size_t ci = 0; ci < planeCount; ++ci) {
                            dev->SetClipPlane(static_cast<DWORD>(ci),
                                              reinterpret_cast<const float*>(ptr + ci * 16));
                        }
                    }
                    if (g_effectDirty || g_materialStateDirty) {
                        if (!g_effectDirty && g_effectManagerPtr && *g_effectManagerPtr) {
                            auto* effMgr = static_cast<uint8_t*>(*g_effectManagerPtr);
                            void*& activeEff = *reinterpret_cast<void**>(effMgr + 0xA0);
                            if (activeEff == eff) {
                                activeEff = nullptr;
                                g_stateMgrPreDraw(*g_stateManagerPtr);
                                activeEff = eff;
                                ++g_statCommitSkipped;
                            } else {
                                g_stateMgrPreDraw(*g_stateManagerPtr);
                                resetDirectCachesAfterPreDraw();
                                ++g_statCommitRun;
                            }
                        } else {
                            g_stateMgrPreDraw(*g_stateManagerPtr);
                            g_effectDirty = false;
                            resetDirectCachesAfterPreDraw();
                            ++g_statCommitRun;
                        }
                        g_materialStateDirty = false;
                        if (g_templateDirectDirty) {
                            if (!plan->directTemplateOps.empty()) {
                                executeDirectOps(dev, eff, e, plan->directTemplateOps);
                            }
                            g_templateDirectDirty = false;
                        }
                    } else {
                        ++g_statPreDrawSkipped;
                        ++g_statCommitSkipped;
                    }
                    executeDirectOps(dev, eff, e, plan->directConstOps);

                    const int startIndex = startIndexBase + static_cast<int>(e->tail10C);
                    dev->DrawIndexedPrimitive(primType, baseVertex,
                                              static_cast<UINT>(minIndex), static_cast<UINT>(numVertices),
                                              static_cast<UINT>(startIndex), static_cast<UINT>(primitiveCount));
                    ++bucketCount;
                    idx = nextIdx;
                }
                g_statBypassInstance += bucketCount;
            }
        } else {
            g_inWalkNearBucket = true;
            uint32_t idx = bucket.head;
            while (idx != 0xFFFFFFFFu) {
                RenderQueueEntryRaw* e = items[idx];
                reinterpret_cast<FnApplyInstance>(shVtbl[0x10 / 4])(shader, e);
                reinterpret_cast<FnDraw>(shVtbl[0x18 / 4])(shader, e);
                idx = nextArr[idx];
            }
            g_inWalkNearBucket = false;
            g_cachedMat.material = nullptr;
        }
    }

    g_raEndPass(shader);
    shVtbl = *reinterpret_cast<void***>(shader);
    reinterpret_cast<FnEnd>(shVtbl[0x0C / 4])(shader);

    if (failedBucket < numBuckets) {
        // Reconstruct remaining un-drawn entries from buckets [failedBucket .. numBuckets-1]
        std::vector<RenderQueueEntryRaw*> rem;
        rem.reserve(count);
        for (uint32_t b = failedBucket; b < numBuckets; ++b) {
            uint32_t idx = g_walkNearBuckets[b].head;
            while (idx != 0xFFFFFFFFu) {
                rem.push_back(items[idx]);
                idx = nextArr[idx];
            }
        }
        const uint32_t w = static_cast<uint32_t>(rem.size());
        if (w > 0) {
            std::memcpy(items, rem.data(), w * sizeof(RenderQueueEntryRaw*));
            vec.last = vec.first + w;
            g_origDrawWalkNear(rawSelf);
        }
    }
    g_ticksWalkNear += (qpcNowRa() - t0);
}

inline void applyTransparentPassStates(void* sm) {
    // StateManager implements ID3DXEffectStateManager (COM __stdcall, slot +0x1C = SetRenderState)
    using FnSetRS = HRESULT (__stdcall *)(void*, DWORD, DWORD);
    void** vt = *reinterpret_cast<void***>(sm);
    auto setRS = reinterpret_cast<FnSetRS>(vt[0x1C / 4]);
    setRS(sm, 15, 1); // D3DRS_ALPHATESTENABLE = TRUE
    setRS(sm, 24, 0); // D3DRS_ALPHAREF = 0
    setRS(sm, 25, 5); // D3DRS_ALPHAFUNC = D3DCMP_GREATEREQUAL
    setRS(sm, 27, 1); // D3DRS_ALPHABLENDENABLE = TRUE
    setRS(sm, 19, 5); // D3DRS_SRCBLEND = D3DBLEND_SRCALPHA
    setRS(sm, 20, 6); // D3DRS_DESTBLEND = D3DBLEND_INVSRCALPHA
    std::memset(g_lastRsValid, 0, sizeof(g_lastRsValid));
}

void __attribute__((thiscall)) hookRenderQueueDrawWalkDefault(void* rawSelf) {
    auto* q = static_cast<uint8_t*>(rawSelf);
    if (!q || !g_raBeginPass || !g_raEndPass || !g_stateManagerPtr || !*g_stateManagerPtr) {
        g_origDrawWalkDefault(rawSelf);
        return;
    }

    auto& vec = *reinterpret_cast<VC71Vector<RenderQueueEntryRaw*>*>(q + 0x278);
    const uint32_t initialCount = static_cast<uint32_t>(vec.size());
    if (initialCount == 0) return;

    const int64_t t0 = qpcNowRa();
    ++g_statWalkDefCalls;
    g_statWalkDefEntries += initialCount;

    const uint32_t sharedKey = *reinterpret_cast<const uint32_t*>(q + 0x2AC);
    const bool transparentPass = (q[0x2A8] != 0);
    void* const sm = *g_stateManagerPtr;

    // For RSMTTransparency (transparentPass != 0, already sorted farther-first by retail flushWithArg),
    // coalesce distant (>= 48m) cross-fading entries into 24m depth slabs grouped by (shader, material).
    // Close objects (< 48m: glass/smoke/near foliage) stay in exact float-sorted back-to-front order!
    if (transparentPass && initialCount >= 16) {
        RenderQueueEntryRaw** items = vec.first;
        auto entryDist = [](const RenderQueueEntryRaw* e) -> float {
            const auto* op = static_cast<const uint8_t*>(e->objectParameters);
            return op ? *reinterpret_cast<const float*>(op + 0x220) : 0.0f;
        };
        auto shaderRank = [](const RenderQueueEntryRaw* e) -> uint8_t {
            const auto* sh = *reinterpret_cast<const RaShaderRaw* const*>(
                reinterpret_cast<const uint8_t*>(e) + 0x138);
            if (!sh) return 3;
            const char* nm = sh->name.c_str();
            if (!nm) return 3;
            // Draw trunks (0) before leaves (1) before everything else (2) within each distant slab
            if ((nm[0] == 't' || nm[0] == 'T') && (nm[1] == 'r' || nm[1] == 'R')) return 0;
            if ((nm[0] == 'l' || nm[0] == 'L') && (nm[1] == 'e' || nm[1] == 'E')) return 1;
            return 2;
        };

        uint32_t idx = 0;
        while (idx < initialCount) {
            const float d0 = entryDist(items[idx]);
            if (d0 < 48.0f) break; // Reached close transparent objects; keep exact order for remainder
            const int slab = static_cast<int>(d0 * (1.0f / 24.0f));
            uint32_t end = idx + 1;
            while (end < initialCount) {
                const float de = entryDist(items[end]);
                if (de < 48.0f || static_cast<int>(de * (1.0f / 24.0f)) != slab) break;
                ++end;
            }
            if (end - idx >= 2) {
                std::stable_sort(items + idx, items + end, [&](const RenderQueueEntryRaw* a, const RenderQueueEntryRaw* b) {
                    const uint8_t ra = shaderRank(a);
                    const uint8_t rb = shaderRank(b);
                    if (ra != rb) return ra < rb;
                    const auto sa = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<const uint8_t*>(a) + 0x138);
                    const auto sb = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<const uint8_t*>(b) + 0x138);
                    if (sa != sb) return sa < sb;
                    return reinterpret_cast<uintptr_t>(a->material) < reinterpret_cast<uintptr_t>(b->material);
                });
            }
            idx = end;
        }
    }

    using FnApplyStreams = uint8_t (__attribute__((thiscall)) *)(void*, void*);

    RaShaderRaw* shader = nullptr;
    int begunPass = -1;
    int activePass = -1;
    uint32_t passCount = 0;
    void* lastMaterial = nullptr;
    void* lastMatParams = nullptr;
    uint32_t lastKey = 0;
    bool transparentStatesReady = false;

    for (uint32_t i = 0; ; ++i) {
        // Re-read size & pointer every iteration: a draw may append to this queue.
        if (i >= static_cast<uint32_t>(vec.size())) break;
        RenderQueueEntryRaw* e = vec.first[i];
        bool shaderChanged = false;

        auto* entryShader = *reinterpret_cast<RaShaderRaw**>(reinterpret_cast<uint8_t*>(e) + 0x138);
        uint32_t& entryKey = *reinterpret_cast<uint32_t*>(reinterpret_cast<uint8_t*>(e) + 0x13C);
        if (sharedKey) entryKey = sharedKey;

        if (!(shader == entryShader && lastKey == entryKey)) {
            g_inWalkNearBucket = false;
            g_cachedMat.material = nullptr;
            if (shader) {
                if (activePass != -1) {
                    g_raEndPass(shader);
                    activePass = -1;
                }
                if (begunPass != -1) {
                    void** shVtbl = *reinterpret_cast<void***>(shader);
                    reinterpret_cast<FnEnd>(shVtbl[0x0C / 4])(shader);
                    begunPass = -1;
                }
            }
            shader = entryShader;
            lastKey = entryKey;
            lastMaterial = nullptr;
            lastMatParams = nullptr;
            transparentStatesReady = false;
            ++g_statWalkDefShaderSwitches;

            *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(shader) + 0x154) = q + 0x10;
            shaderChanged = true;
            void** shVtbl = *reinterpret_cast<void***>(shader);
            passCount = reinterpret_cast<FnBegin>(shVtbl[0x08 / 4])(shader, e);
            if (passCount) begunPass = 0;
        }

        if (passCount) {
            for (int pass = begunPass; pass < static_cast<int>(passCount); ++pass) {
                if (activePass != pass) {
                    if (activePass != -1) g_raEndPass(shader);
                    g_raBeginPass(shader, static_cast<uint32_t>(pass));
                    resetDirectCachesAfterPreDraw();
                    activePass = pass;
                    transparentStatesReady = false;
                    lastMaterial = nullptr;
                    lastMatParams = nullptr;
                }

                bool draw = false;
                bool sameMaterial = (!shaderChanged && lastMaterial == e->material);
                if (sameMaterial) {
                    draw = true;
                } else {
                    shaderChanged = false;
                    lastMaterial = e->material;
                    lastMatParams = nullptr;
                    g_cachedMat.material = nullptr;
                    void** matVtbl = *reinterpret_cast<void***>(e->material);
                    draw = (reinterpret_cast<FnApplyStreams>(matVtbl[0x04 / 4])(e->material, shader) != 0);
                    if (draw) {
                        g_materialStateDirty = true;
                    }
                }

                if (draw) {
                    void** shVtbl = *reinterpret_cast<void***>(shader);
                    if (sameMaterial && lastMatParams == e->materialParameters) {
                        ++g_statWalkDefTmplSkipped;
                    } else {
                        lastMatParams = e->materialParameters;
                        reinterpret_cast<FnApplyTemplate>(shVtbl[0x14 / 4])(shader, e);
                    }
                    reinterpret_cast<FnApplyInstance>(shVtbl[0x10 / 4])(shader, e);

                    if (transparentPass) {
                        if (!transparentStatesReady || g_effectDirty) {
                            applyTransparentPassStates(sm);
                            g_materialStateDirty = true;
                            transparentStatesReady = true;
                        }
                    }

                    g_inWalkNearBucket = (passCount == 1);
                    reinterpret_cast<FnDraw>(shVtbl[0x18 / 4])(shader, e);
                }
            }
            begunPass = 0;
        }
    }

    g_inWalkNearBucket = false;
    g_cachedMat.material = nullptr;

    if (shader) {
        if (activePass != -1) g_raEndPass(shader);
        if (begunPass != -1) {
            void** shVtbl = *reinterpret_cast<void***>(shader);
            reinterpret_cast<FnEnd>(shVtbl[0x0C / 4])(shader);
        }
    }

    g_ticksWalkDef += (qpcNowRa() - t0);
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
    g_vtBool               = base + kVtable_RaParam_Bool;
    g_vtFloatSplat         = base + kVtable_RaParam_FloatSplat;
    g_vtMatrixPointerArray = base + kVtable_RaParam_MatrixPointerArray;
    g_vtMat4               = base + kVtable_RaParam_Mat4;
    g_vtLightRecordPtr     = base + kVtable_RaParam_LightRecordPtr;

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

    void* origWalkDef = nullptr;
    bool okDef = patchVtableSlot(base, kVtable_RenderQueue, kSlot_RenderQueue_DrawWalkDefault,
                                 kFn_RenderQueue_DrawWalkDefault,
                                 reinterpret_cast<void*>(&hookRenderQueueDrawWalkDefault),
                                 &origWalkDef, "RenderQueue::drawWalkDefault", logFn);
    if (okDef) {
        g_origDrawWalkDefault = reinterpret_cast<FnDrawWalkDefault>(origWalkDef);
    }

    logFn("RaShader Phase 1C/1D/1E hooks installed: %d/5 vtable slots, walkNear=%d walkDef=%d",
          ok, okWalk ? 1 : 0, okDef ? 1 : 0);
    return ok == 5;
}

void logRaShaderStats(LogFn logFn) {
    if (!logFn || g_statPlansCompiled == 0) return;
    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    const double tickToMs = (freq.QuadPart > 0) ? (1000.0 / static_cast<double>(freq.QuadPart)) : 0.0;

    logFn("RaShader stats: plans=%llu (bypass=%llu stm=%llu fallback=%llu) "
          "tmplBypass=%llu instBypass=%llu constCalls=%llu constStaged=%llu constSkip=%llu texWrites=%llu texSkip=%llu "
          "effectFallbackOps=%llu dedupSkip=%llu deadSkip=%llu preDrawSkip=%llu commitSkip=%llu commitRun=%llu",
          static_cast<unsigned long long>(g_statPlansCompiled),
          static_cast<unsigned long long>(g_statPlansBypassed),
          static_cast<unsigned long long>(g_statPlansStm),
          static_cast<unsigned long long>(g_statPlansFallback),
          static_cast<unsigned long long>(g_statBypassTemplate),
          static_cast<unsigned long long>(g_statBypassInstance),
          static_cast<unsigned long long>(g_statConstWrites),
          static_cast<unsigned long long>(g_statConstStaged),
          static_cast<unsigned long long>(g_statConstSkipped),
          static_cast<unsigned long long>(g_statTexWrites),
          static_cast<unsigned long long>(g_statTexSkipped),
          static_cast<unsigned long long>(g_statEffectFallbackOps),
          static_cast<unsigned long long>(g_statDedupSkipped),
          static_cast<unsigned long long>(g_statDeadParamsSkipped),
          static_cast<unsigned long long>(g_statPreDrawSkipped),
          static_cast<unsigned long long>(g_statCommitSkipped),
          static_cast<unsigned long long>(g_statCommitRun));
    if (g_statWalkNearCalls > 0) {
        logFn("RenderQueue::drawWalkNear stats: calls=%llu entries=%llu groups=%llu (avgEntries=%.1f avgGroups=%.1f totalMs=%.2f)",
              static_cast<unsigned long long>(g_statWalkNearCalls),
              static_cast<unsigned long long>(g_statWalkNearEntries),
              static_cast<unsigned long long>(g_statWalkNearGroups),
              static_cast<double>(g_statWalkNearEntries) / static_cast<double>(g_statWalkNearCalls),
              static_cast<double>(g_statWalkNearGroups) / static_cast<double>(g_statWalkNearCalls),
              static_cast<double>(g_ticksWalkNear) * tickToMs);
    }
    if (g_statWalkDefCalls > 0) {
        logFn("RenderQueue::drawWalkDefault stats: calls=%llu entries=%llu switches=%llu tmplSkip=%llu (avgEntries=%.1f avgSw=%.1f totalMs=%.2f)",
              static_cast<unsigned long long>(g_statWalkDefCalls),
              static_cast<unsigned long long>(g_statWalkDefEntries),
              static_cast<unsigned long long>(g_statWalkDefShaderSwitches),
              static_cast<unsigned long long>(g_statWalkDefTmplSkipped),
              static_cast<double>(g_statWalkDefEntries) / static_cast<double>(g_statWalkDefCalls),
              static_cast<double>(g_statWalkDefShaderSwitches) / static_cast<double>(g_statWalkDefCalls),
              static_cast<double>(g_ticksWalkDef) * tickToMs);
    }
    if (!g_compiledPlanSummary.empty()) {
        std::string line = "RaShader plans:";
        for (const auto& s : g_compiledPlanSummary) {
            line += " ";
            line += s;
        }
        logFn("%s", line.c_str());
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
