#pragma once

#include <d3d9.h>
#include <d3dx9effect.h>
#include <emmintrin.h>

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <unordered_map>
#include <vector>

#include "pr_offsets.h"
#include "pr_vc71.h"
#include "ra_instancing.h"
#include "ra_shader_opt.h"
#include "timing.h"

namespace propti::ra {

static_assert(sizeof(void*) == 4, "pr_opti targets 32-bit x86 (i686) retail PRBF2.exe");

// ---------------------------------------------------------------------------
// Retail RendDX9.dll RaShader & RenderQueueEntry ABI structs
// ---------------------------------------------------------------------------

struct RaBoundParameterRaw {
    D3DXHANDLE handle;         // +0x00
    D3DXPARAMETER_DESC desc;   // +0x04 (44 bytes; desc.Name is at +0x04)
    int32_t offset;            // +0x30 registry index
    uint8_t nameStr[28];       // +0x34 VC7.1 std::string
};
static_assert(sizeof(RaBoundParameterRaw) == 0x50, "RaBoundParameter must be 80 bytes");
static_assert(offsetof(RaBoundParameterRaw, offset) == 0x30, "RaBoundParameter::offset at +0x30");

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
static_assert(sizeof(RenderQueueEntryRaw) == proffsets::renddx9::kRqEntry_ShaderOff,
              "RenderQueueEntryRaw size must match kRqEntry_ShaderOff (+0x138)");

// ---------------------------------------------------------------------------
// Direct-binding ops (hot 32B DirectOp + cold parallel DirectOpMeta)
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
    FusedMat4Pair,
    MatrixPointerArray,
    Bytes,
    Texture,
    EngineTexture,
    LightRecordPtr,
    RenderStateBool,
    RenderStateInt,
    EffectFallback
};

struct DirectOp {
    uint8_t    blockIdx;     // +0x00: 0=material, 1=object, 2=constants, 3=lighting, 4=lightArray
    HolderKind kind;         // +0x01
    uint8_t    vsTranspose;  // +0x02: 1 if D3DXPC_MATRIX_COLUMNS in VS
    uint8_t    psTranspose;  // +0x03: 1 if D3DXPC_MATRIX_COLUMNS in PS
    uint32_t   byteOffset;   // +0x04: offset of holder inside block (+4 is payload)
    int16_t    vsReg;        // +0x08: -1 if not bound in VS
    uint16_t   vsCount;      // +0x0A
    int16_t    psReg;        // +0x0C: -1 if not bound in PS
    uint16_t   psCount;      // +0x0E
    union {                  // +0x10..+0x1B (12 bytes; disjoint by HolderKind)
        struct {
            uint32_t byteOffset2;
            int16_t  psReg2;
            uint16_t psCount2;
            uint8_t  blockIdx2;
            uint8_t  vsTranspose2;
            uint8_t  vsCount2;
            uint8_t  psTranspose2;
        } fused;
        struct {
            uint8_t vsRegsPerMat;
            uint8_t psRegsPerMat;
        } bone;
        struct {
            uint8_t rsSlot;      // 0..3
            uint8_t rsD3dState;  // D3DRS_* enum value (14, 15, 24, 27)
        } rs;
        int16_t  samplerStage;   // -1 if not a texture
        struct {
            uint8_t dedupTag;    // 0 or 1..31
            uint8_t vsBatchLen;  // >= 2 on head of contiguous VS-only non-dedup batch; 0 otherwise
            uint8_t vsBatchRegs; // total VS registers in batch (<= 32)
        } val;
        uint32_t raw[3];
    } u;
    uint32_t   metaIdx;      // +0x1C: index into parallel DirectOpMeta vector
};
static_assert(sizeof(DirectOp) == 32, "DirectOp must be 32 bytes");
static_assert(alignof(DirectOp) == 4, "DirectOp alignment must be 4 bytes");

inline bool isVsBatchEligibleKind(HolderKind k) noexcept {
    return k == HolderKind::Mat4 || k == HolderKind::Vec4 || k == HolderKind::Vec3 ||
           k == HolderKind::Vec2 || k == HolderKind::Float || k == HolderKind::FloatSplat;
}

inline bool isVsBatchHead(const DirectOp& op) noexcept {
    return isVsBatchEligibleKind(op.kind) &&
           op.psReg < 0 &&
           op.u.val.dedupTag == 0 &&
           op.u.val.vsBatchLen >= 2u;
}

struct DirectOpMeta {
    D3DXHANDLE fallbackHandle = nullptr; // used only when kind == EffectFallback
    char debugName[48]{};                // bounded copy of bp.desc.Name for telemetry / InstProbe
    mutable uint64_t hitCount = 0;       // per-op fallback execution count (aggregated in logRaShaderStats)
};

// ---------------------------------------------------------------------------
// Instancing plan & batching types
// ---------------------------------------------------------------------------

enum class InstPackKind : uint8_t {
    Mat4T4,       // SSE transpose4x4 -> 4 float4s
    Mat4T3,       // SSE transpose4x3 -> 3 float4s
    Mat4Raw4,     // 4 float4s copy
    Mat4Raw3,     // 3 float4s copy
    Mat4RowT,     // single transposed column rowIdx -> 1 float4
    Mat4RowRaw,   // single raw row rowIdx -> 1 float4
    Vec4,         // 16B copy -> 1 float4
    FloatSplat,   // {f, f, f, f} -> 1 float4
    LightPos,     // {f[0], f[1], f[2], 0} -> 1 float4
    LightDir,     // {f[3], f[4], f[5], 0} -> 1 float4
    LightColor    // {f[6], f[7], f[8], f[9]} -> 1 float4
};

enum class InstFastPackKind : uint8_t {
    Generic = 0,
    Stm28,          // Mat4T4(b1,dst0) + Mat4T3(b1,dst16), stride 28
    Stm32,          // Mat4T4(b1,dst0) + Mat4T3(b1,dst16) + Vec4(b1,dst28), stride 32
    Mat4PairLight,  // Mat4T4(b1,dst0) + Mat4T3(b1,dst16) + Light{Pos,Dir,Color}(same b/off) [+ optional FloatSplat(b1)]
};

struct InstPackStep {
    InstPackKind kind;
    uint8_t blockIdx;
    uint8_t rowIdx;       // for Mat4Row*
    uint16_t dstFloats;   // float offset into per-instance record
    uint32_t byteOffset;  // holder offset inside block (+4 is payload)
};

struct InstVsRegSource {
    uint16_t vsReg = 0;
    InstPackKind kind = InstPackKind::Vec4;
    uint8_t blockIdx = 0;
    uint8_t rowIdx = 0;
    uint8_t transpose = 0;
    uint8_t matCount = 0; // total rows (3 or 4) for Mat4 coalescing
    uint32_t byteOffset = 0;
};

struct InstStmWorldPsFixup {
    bool active = false;
    uint8_t worldBlockIdx = 0;
    uint8_t worldPsTranspose = 1;
    int16_t worldPsReg = -1;
    uint16_t worldPsCount = 0;
    uint32_t worldByteOffset = 0;
    uint8_t lightsBlockIdx = 0;
    int16_t lightsPsReg = -1;
    uint16_t lightsPsCount = 0;
    uint32_t lightsByteOffset = 0;
};

struct InstSortEntry {
    uint64_t key;
    uint32_t origIdx;
    RenderQueueEntryRaw* e;
};

struct InstBucketRange {
    uint32_t start = 0;
    uint32_t count = 0;
    bool eligible = false;
    bool uniformKey = false;
};

inline constexpr uintptr_t kRaShader_BuildSerialOff = 0x174; // uint32_t m_buildSerial (verified at 0x0E9EF1/0x10FBD1/0x11944E/0x04C569)

inline uint32_t readShaderBuildSerial(const RaShaderRaw* shader) noexcept {
    return *reinterpret_cast<const uint32_t*>(
        reinterpret_cast<const uint8_t*>(shader) + kRaShader_BuildSerialOff);
}

struct PassPlan {
    RaShaderRaw* shader = nullptr;
    ID3DXEffect* effect = nullptr;
    uint32_t buildSerial = 0u;
    bool canBypass = false;
    std::vector<DirectOp> templateFallbackOps;
    std::vector<DirectOpMeta> templateFallbackMetas;
    std::vector<DirectOp> instanceFallbackOps;
    std::vector<DirectOpMeta> instanceFallbackMetas;
    std::vector<DirectOp> directTemplateOps;
    std::vector<DirectOp> directConstOps;
    std::vector<DirectOpMeta> directConstMetas;
    bool hasConstBytesOp = false;
    bool instanceFallbackOnlyRs = false;
    // Hardware instancing plan (Phase 1F)
    bool instEligible = false;
    std::vector<InstVsRegSource> instVsSources;
    std::vector<DirectOp> instBatchSharedOps;
    InstStmWorldPsFixup instStmPsFixup;
    InstStmWorldPsFixup smWorldPsFixup;
    mutable InstancedVsProgram instProg;
    mutable std::vector<InstPackStep> instPackSteps;
    mutable InstFastPackKind instFastPack = InstFastPackKind::Generic;
#ifdef PR_OPTI_WITH_INST_PROBE
    std::string shaderName;
    uint32_t vsVersion = 0;
    uint32_t psVersion = 0;
    std::string instOpSummary;
#endif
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

struct MaterialDipParams {
    int primitiveCount;
    int startIndexBase;
    int numVertices;
    int minIndex;
    int baseVertex;
    D3DPRIMITIVETYPE primType;
};

struct MatBucket {
    void* material;
    uint32_t head;
    uint32_t tail;
    float minDist;
};

// ---------------------------------------------------------------------------
// Function pointer typedefs
// ---------------------------------------------------------------------------

using FnBegin           = uint32_t (__attribute__((thiscall)) *)(RaShaderRaw*, RenderQueueEntryRaw*);
using FnEnd             = void (__attribute__((thiscall)) *)(RaShaderRaw*);
using FnApplyInstance   = void (__attribute__((thiscall)) *)(RaShaderRaw*, RenderQueueEntryRaw*);
using FnApplyTemplate   = void (__attribute__((thiscall)) *)(RaShaderRaw*, RenderQueueEntryRaw*);
using FnDraw            = void (__attribute__((thiscall)) *)(RaShaderRaw*, RenderQueueEntryRaw*);
using FnBeginPass       = void (__attribute__((thiscall)) *)(RaShaderRaw*, uint32_t);
using FnEndPass         = void (__attribute__((thiscall)) *)(RaShaderRaw*);
using FnStateMgrPreDraw = void (__attribute__((thiscall)) *)(void*);
using FnDrawWalkNear    = void (__attribute__((thiscall)) *)(void*);
using FnDrawWalkDefault = void (__attribute__((thiscall)) *)(void*);
using FnApplyStreams    = uint8_t (__attribute__((thiscall)) *)(void*, void*);

// ---------------------------------------------------------------------------
// Shared constants & helpers
// ---------------------------------------------------------------------------

inline constexpr uint8_t kLightFloats[6] = {0, 3, 6, 10, 14, 15};

inline uint64_t makePlanKey(const RaShaderRaw* self, D3DXHANDLE tech) noexcept {
    return (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(self)) << 32) |
           static_cast<uint64_t>(reinterpret_cast<uintptr_t>(tech));
}

inline uint8_t* getGlobalConstBlock(void** constPtr) noexcept {
    return constPtr ? static_cast<uint8_t*>(*constPtr) : nullptr;
}

inline void transpose4x4(const float src[16], float dst[16]) noexcept {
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

inline void transpose4x3(const float src[16], float dst[12]) noexcept {
    __m128 r0 = _mm_loadu_ps(src + 0);
    __m128 r1 = _mm_loadu_ps(src + 4);
    __m128 r2 = _mm_loadu_ps(src + 8);
    __m128 r3 = _mm_loadu_ps(src + 12);
    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
    _mm_storeu_ps(dst + 0, r0);
    _mm_storeu_ps(dst + 4, r1);
    _mm_storeu_ps(dst + 8, r2);
}

inline void transpose4x4Aligned(const float src[16], float dst[16]) noexcept {
    __m128 r0 = _mm_loadu_ps(src + 0);
    __m128 r1 = _mm_loadu_ps(src + 4);
    __m128 r2 = _mm_loadu_ps(src + 8);
    __m128 r3 = _mm_loadu_ps(src + 12);
    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
    _mm_store_ps(dst + 0, r0);
    _mm_store_ps(dst + 4, r1);
    _mm_store_ps(dst + 8, r2);
    _mm_store_ps(dst + 12, r3);
}

inline void transpose4x3Aligned(const float src[16], float dst[12]) noexcept {
    __m128 r0 = _mm_loadu_ps(src + 0);
    __m128 r1 = _mm_loadu_ps(src + 4);
    __m128 r2 = _mm_loadu_ps(src + 8);
    __m128 r3 = _mm_loadu_ps(src + 12);
    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
    _mm_store_ps(dst + 0, r0);
    _mm_store_ps(dst + 4, r1);
    _mm_store_ps(dst + 8, r2);
}

inline void copyMat4Regs(float* dst, const float* src, uint32_t cnt) noexcept {
    _mm_store_ps(dst + 0, _mm_loadu_ps(src + 0));
    if (cnt >= 2u) _mm_store_ps(dst + 4, _mm_loadu_ps(src + 4));
    if (cnt >= 3u) _mm_store_ps(dst + 8, _mm_loadu_ps(src + 8));
    if (cnt >= 4u) _mm_store_ps(dst + 12, _mm_loadu_ps(src + 12));
}

inline bool fetchMaterialDip(void* material, void** matVtbl, MaterialDipParams& out) {
    using IntSlotFn = int (__attribute__((thiscall)) *)(void*);
    using namespace proffsets::renddx9;
    out.primitiveCount = reinterpret_cast<IntSlotFn>(matVtbl[kSlot_Mat_PrimitiveCount])(material);
    if (out.primitiveCount <= 0) {
        out.primitiveCount = 0;
        return false;
    }
    out.startIndexBase = reinterpret_cast<IntSlotFn>(matVtbl[kSlot_Mat_StartIndexBase])(material);
    out.numVertices    = reinterpret_cast<IntSlotFn>(matVtbl[kSlot_Mat_NumVertices])(material);
    out.minIndex       = reinterpret_cast<IntSlotFn>(matVtbl[kSlot_Mat_MinIndex])(material);
    out.baseVertex     = reinterpret_cast<IntSlotFn>(matVtbl[kSlot_Mat_BaseVertex])(material);
    out.primType       = static_cast<D3DPRIMITIVETYPE>(
        reinterpret_cast<IntSlotFn>(matVtbl[kSlot_Mat_PrimType])(material));
    return true;
}

// ---------------------------------------------------------------------------
// Shared mutable state (defined in ra_shader_opt.cpp)
// ---------------------------------------------------------------------------

extern void** g_raShaderConstantsPtr;
extern void** g_stateManagerPtr;
extern void** g_effectManagerPtr;
extern FnStateMgrPreDraw g_stateMgrPreDraw;
extern FnBeginPass g_raBeginPass;
extern FnEndPass g_raEndPass;
extern FnDrawWalkNear g_origDrawWalkNear;
extern FnDrawWalkDefault g_origDrawWalkDefault;
extern bool g_profileEnabled;

extern FnBegin g_origBegin;
extern FnEnd g_origEnd;
extern FnApplyInstance g_origApplyInstance;
extern FnApplyTemplate g_origApplyTemplate;
extern FnDraw g_origDraw;

// Holder vtable pointers (resolved against RendDX9 base)
extern void* g_vtVec4;
extern void* g_vtTexture;
extern void* g_vtFloat;
extern void* g_vtVec3;
extern void* g_vtVec2;
extern void* g_vtInt;
extern void* g_vtEngineTexture;
extern void* g_vtBool;
extern void* g_vtFloatSplat;
extern void* g_vtMatrixPointerArray;
extern void* g_vtMat4;
extern void* g_vtBytes;
extern void* g_vtLightRecordPtr;

// ---------------------------------------------------------------------------
// Open-addressed PassPlan cache with 1-slot MRU & pointer stability
// ---------------------------------------------------------------------------

struct PassPlanCache {
    static constexpr size_t kInvalidSlot = ~static_cast<size_t>(0);

    struct Slot {
        uint64_t key = 0;
        PassPlan* plan = nullptr; // nullptr == empty; points into storage (std::deque)
    };

    std::deque<PassPlan> storage;
    std::vector<Slot> slots;
    size_t count = 0;
    uint64_t mruKey = 0;
    PassPlan* mruPlan = nullptr;
    size_t mruSlotIdx = kInvalidSlot;

    static inline uint32_t hashKey(uint64_t k) noexcept {
        k ^= k >> 33;
        k *= 0xFF51AFD7ED558CCDULL;
        k ^= k >> 33;
        return static_cast<uint32_t>(k);
    }

    PassPlan* find(uint64_t key, ID3DXEffect* effect, uint32_t buildSerial,
                   size_t* outSlotIdx = nullptr) noexcept {
        if (__builtin_expect(mruPlan != nullptr && mruKey == key &&
                             mruPlan->effect == effect && mruPlan->buildSerial == buildSerial, 1)) {
            if (outSlotIdx) *outSlotIdx = mruSlotIdx;
            return mruPlan;
        }
        if (slots.empty()) {
            if (outSlotIdx) *outSlotIdx = kInvalidSlot;
            return nullptr;
        }
        const size_t mask = slots.size() - 1u;
        size_t idx = static_cast<size_t>(hashKey(key)) & mask;
        for (;;) {
            Slot& s = slots[idx];
            if (!s.plan) {
                if (outSlotIdx) *outSlotIdx = idx;
                return nullptr;
            }
            if (s.key == key) {
                if (outSlotIdx) *outSlotIdx = idx;
                if (s.plan->effect == effect && s.plan->buildSerial == buildSerial) {
                    mruKey = key;
                    mruPlan = s.plan;
                    mruSlotIdx = idx;
                    return s.plan;
                }
                return nullptr;
            }
            idx = (idx + 1u) & mask;
        }
    }

    template <typename ReleaseFn>
    [[gnu::noinline]] bool evictStaleForShader(const RaShaderRaw* shader,
                                                ID3DXEffect* curEffect,
                                                uint32_t curBuildSerial,
                                                ReleaseFn&& onReleaseVs) {
        if (!shader || slots.empty()) return false;
        bool evictedAny = false;
        for (Slot& s : slots) {
            if (!s.plan) continue;
            if (s.plan->shader == shader &&
                (s.plan->effect != curEffect || s.plan->buildSerial != curBuildSerial)) {
                if (s.plan->instProg.instVs) {
                    onReleaseVs(s.plan->instProg.instVs);
                }
                s.plan->instProg.release();
                *s.plan = PassPlan{};
                s.plan = nullptr;
                s.key = 0;
                --count;
                evictedAny = true;
            }
        }
        if (evictedAny) {
            grow(slots.size());
        }
        return evictedAny;
    }

    void grow(size_t newCap) {
        std::vector<Slot> newSlots(newCap);
        const size_t mask = newCap - 1u;
        for (const Slot& old : slots) {
            if (!old.plan) continue;
            size_t idx = static_cast<size_t>(hashKey(old.key)) & mask;
            while (newSlots[idx].plan) {
                idx = (idx + 1u) & mask;
            }
            newSlots[idx] = old;
        }
        slots.swap(newSlots);
        mruKey = 0;
        mruPlan = nullptr;
        mruSlotIdx = kInvalidSlot;
    }

    PassPlan* upsert(uint64_t key, PassPlan&& plan, IDirect3DVertexShader9** outReleasedVs = nullptr) {
        if (outReleasedVs) *outReleasedVs = nullptr;
        if (slots.empty()) {
            grow(64u);
        }
        size_t mask = slots.size() - 1u;
        size_t idx = static_cast<size_t>(hashKey(key)) & mask;
        for (;;) {
            Slot& s = slots[idx];
            if (!s.plan) break;
            if (s.key == key) {
                if (outReleasedVs) *outReleasedVs = s.plan->instProg.instVs;
                s.plan->instProg.release();
                *s.plan = std::move(plan);
                mruKey = key;
                mruPlan = s.plan;
                mruSlotIdx = idx;
                return s.plan;
            }
            idx = (idx + 1u) & mask;
        }
        storage.push_back(std::move(plan));
        PassPlan* ptr = &storage.back();
        if ((count + 1u) * 10u >= slots.size() * 7u) {
            grow(slots.size() * 2u);
            mask = slots.size() - 1u;
            idx = static_cast<size_t>(hashKey(key)) & mask;
            while (slots[idx].plan) {
                idx = (idx + 1u) & mask;
            }
        }
        slots[idx].key = key;
        slots[idx].plan = ptr;
        ++count;
        mruKey = key;
        mruPlan = ptr;
        mruSlotIdx = idx;
        return ptr;
    }

    PassPlan* insertAtHint(size_t slotIdx, uint64_t key, PassPlan&& plan, IDirect3DVertexShader9** outReleasedVs = nullptr) {
        if (outReleasedVs) *outReleasedVs = nullptr;
        if (!slots.empty() && slotIdx < slots.size()) {
            Slot& s = slots[slotIdx];
            if (s.plan && s.key == key) {
                if (outReleasedVs) *outReleasedVs = s.plan->instProg.instVs;
                s.plan->instProg.release();
                *s.plan = std::move(plan);
                mruKey = key;
                mruPlan = s.plan;
                mruSlotIdx = slotIdx;
                return s.plan;
            }
            if (!s.plan && (count + 1u) * 10u < slots.size() * 7u) {
                storage.push_back(std::move(plan));
                PassPlan* ptr = &storage.back();
                s.key = key;
                s.plan = ptr;
                ++count;
                mruKey = key;
                mruPlan = ptr;
                mruSlotIdx = slotIdx;
                return ptr;
            }
        }
        return upsert(key, std::move(plan), outReleasedVs);
    }

    void clear() noexcept {
        for (auto& p : storage) {
            p.instProg.release();
        }
        storage.clear();
        slots.clear();
        count = 0;
        mruKey = 0;
        mruPlan = nullptr;
        mruSlotIdx = kInvalidSlot;
    }
};

extern PassPlanCache g_planCache;
extern const PassPlan* g_activePlan;
extern RaShaderRaw* g_pendingShader;

// Per-pass direct & dedup caches (reset on begin/end)
extern IDirect3DBaseTexture9* g_lastTex[16];
extern uint32_t g_lastTexValidMask;
extern uint32_t g_directTexTouchedMask;

extern bool g_effectDirty;
extern bool g_materialStateDirty;
extern bool g_templateDirectDirty;
extern bool g_inWalkNearBucket;
extern CachedMaterialDip g_cachedMat;

extern uint32_t g_dedupVal[32][4];
extern uint32_t g_dedupValidMask;
extern float g_lastDirectLights[15];
extern uint8_t g_lastDirectLightsRegs;
extern bool g_smWorldPsUploaded;
extern bool g_smLightsPsUploaded;
extern float g_smLastWorldDir[3];
extern uint32_t g_smLastLightKey[9];

extern DWORD g_lastRsVal[4];
extern bool g_lastRsValid[4];

// Telemetry
extern uint64_t g_statPlansCompiled;
extern uint64_t g_statPlansBypassed;
extern uint64_t g_statPlansFallback;
extern uint64_t g_statPlansStm;
extern uint64_t g_statBypassTemplate;
extern uint64_t g_statBypassInstance;
extern uint64_t g_statConstWrites;
extern uint64_t g_statConstSkipped;
extern uint64_t g_statTexWrites;
extern uint64_t g_statTexSkipped;
extern uint64_t g_statEffectFallbackOps;
extern uint64_t g_statDeadParamsSkipped;
extern uint64_t g_statCommitSkipped;
extern uint64_t g_statPreDrawSkipped;
extern uint64_t g_statCommitRun;
extern uint64_t g_statWalkNearCalls;
extern uint64_t g_statWalkNearEntries;
extern uint64_t g_statWalkNearGroups;
extern int64_t  g_ticksWalkNear;
extern uint64_t g_statWalkDefCalls;
extern uint64_t g_statWalkDefEntries;
extern uint64_t g_statWalkDefShaderSwitches;
extern uint64_t g_statWalkDefTmplSkipped;
extern int64_t  g_ticksWalkDef;
extern std::vector<std::string> g_compiledPlanSummary;

// Instancing state (defined in ra_instancing.cpp)
extern bool g_optInstancing;
extern bool g_instCapsChecked;
extern bool g_instCapsOk;
extern uint32_t g_instMaxStreams;
extern InstDeclCache g_instDeclCache;
extern InstanceBufferRing g_instVbRing;
extern uint64_t g_statInstShadersBuilt;
extern uint64_t g_statInstShadersFailed;
extern uint64_t g_statInstBatches;
extern uint64_t g_statInstInstances;
extern uint64_t g_statInstDrawsSaved;
extern uint64_t g_statInstFallbacks;

// Walk-near bucket vector (defined in ra_shader_opt.cpp)
extern std::vector<MatBucket> g_walkNearBuckets;

inline int64_t qpcNowRa() noexcept {
    return g_profileEnabled ? qpcNow() : 0;
}

inline void resetDirectCachesAfterPreDraw() noexcept {
    g_lastTexValidMask = 0;
    g_dedupValidMask = 0;
    g_lastDirectLightsRegs = 0;
    g_smWorldPsUploaded = false;
    g_smLightsPsUploaded = false;
    g_lastRsValid[0] = g_lastRsValid[1] = g_lastRsValid[2] = g_lastRsValid[3] = false;
    g_templateDirectDirty = true;
}

inline void resetAllPassCaches() noexcept {
    resetDirectCachesAfterPreDraw();
    g_directTexTouchedMask = 0;
    g_effectDirty = false;
    g_materialStateDirty = true;
}

// ---------------------------------------------------------------------------
// Cross-TU internal functions
// ---------------------------------------------------------------------------

// ra_direct_ops.cpp
[[gnu::noinline]] void applyClipPlanesSlow(IDirect3DDevice9* dev, const RenderQueueEntryRaw* e);

inline void applyClipPlanes(IDirect3DDevice9* dev, const RenderQueueEntryRaw* e) {
    if (__builtin_expect(e->clipPlanes.first != e->clipPlanes.last, 0)) {
        applyClipPlanesSlow(dev, e);
    }
}

void executeDirectOps(IDirect3DDevice9* dev,
                      ID3DXEffect* effect,
                      RenderQueueEntryRaw* entry,
                      const DirectOp* ops,
                      uint32_t opCount,
                      const DirectOpMeta* metas,
                      uint8_t* globalConstBlk,
                      bool hasBytesOp = false);

void executeSmWorldPsFixup(IDirect3DDevice9* dev,
                           RenderQueueEntryRaw* entry,
                           const InstStmWorldPsFixup& fx,
                           uint8_t* globalConstBlk);

inline void fillEntryBlocks(uint8_t* (&blocks)[5],
                            RenderQueueEntryRaw* entry,
                            uint8_t* globalConstBlk) noexcept {
    blocks[0] = static_cast<uint8_t*>(entry->materialParameters);
    blocks[1] = static_cast<uint8_t*>(entry->objectParameters);
    blocks[2] = globalConstBlk;
    blocks[3] = entry->lighting;
    blocks[4] = entry->lightArray;
}

inline void flushTemplateDirectOps(IDirect3DDevice9* dev,
                                   ID3DXEffect* eff,
                                   const PassPlan* plan,
                                   RenderQueueEntryRaw* entry,
                                   uint8_t* globalConstBlk) {
    if (g_templateDirectDirty) {
        if (!plan->directTemplateOps.empty()) {
            executeDirectOps(dev, eff, entry,
                             plan->directTemplateOps.data(),
                             static_cast<uint32_t>(plan->directTemplateOps.size()),
                             nullptr,
                             globalConstBlk, /*hasBytesOp=*/false);
        }
        g_templateDirectDirty = false;
    }
}

bool flushPreDrawApply(void* sm, ID3DXEffect* eff);

// ra_ctab_plan.cpp
const PassPlan* getOrCompilePlan(RaShaderRaw* self, RenderQueueEntryRaw* entry);
[[gnu::noinline]] bool ensureInstancedProgram(const PassPlan* plan,
                                              IDirect3DDevice9* dev,
                                              IDirect3DVertexShader9* origVs);

// ra_shader_opt.cpp helpers (used by ra_instancing.cpp on rare ineligible buckets)
bool applyMaterialStreamsCached(void* mat,
                                void** matVtbl,
                                RaShaderRaw* shader,
                                MaterialDipParams& outDip,
                                bool& outHasDip);

void emitNonInstancedDirectLoop(IDirect3DDevice9* dev,
                                ID3DXEffect* eff,
                                const PassPlan* plan,
                                const MaterialDipParams& dip,
                                RenderQueueEntryRaw** items,
                                const uint32_t* nextArr,
                                uint32_t headIdx,
                                uint8_t* globalConstBlk);

void emitVirtualFallbackLoop(RaShaderRaw* shader,
                             void** shVtbl,
                             RenderQueueEntryRaw** items,
                             const uint32_t* nextArr,
                             uint32_t headIdx);

// ra_instancing.cpp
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
                                 uint32_t& outCallVbBaseOffset);

uint32_t executeInstancedWalkNear(RaShaderRaw* shader,
                                  RenderQueueEntryRaw** items,
                                  const uint32_t* nextArr,
                                  uint32_t numBuckets,
                                  const MaterialDipParams& bucket0Dip,
                                  bool bucket0HasDip,
                                  const PassPlan* callPlan,
                                  IDirect3DVertexShader9* callOrigVs,
                                  uint32_t callVbBaseOffset,
                                  uint8_t* globalConstBlk);

void shrinkInstancingScratch() noexcept;

// ---------------------------------------------------------------------------
// Opt-in InstProbe (compiled out completely unless PR_OPTI_WITH_INST_PROBE)
// ---------------------------------------------------------------------------

#ifdef PR_OPTI_WITH_INST_PROBE
void initInstProbe();
bool isInstProbeEnabled() noexcept;
void populatePlanProbeSummary(PassPlan& plan,
                              const std::string& shaderName,
                              uint32_t vsVer,
                              uint32_t psVer);
void probeAnalyzeWalkNearBucket(const PassPlan* plan,
                                IDirect3DDevice9* dev,
                                RenderQueueEntryRaw** items,
                                const uint32_t* nextArr,
                                uint32_t headIdx,
                                int primCount);
void probeAnalyzeWalkDefaultRun(const PassPlan* plan,
                                IDirect3DDevice9* dev,
                                RenderQueueEntryRaw* const* runPtr,
                                uint32_t runLen);
void logInstProbeStats(LogFn logFn);
#else
inline void initInstProbe() {}
inline bool isInstProbeEnabled() noexcept { return false; }
inline void populatePlanProbeSummary(PassPlan&, const std::string&, uint32_t, uint32_t) {}
inline void probeAnalyzeWalkNearBucket(const PassPlan*, IDirect3DDevice9*,
                                       RenderQueueEntryRaw**, const uint32_t*,
                                       uint32_t, int) {}
inline void probeAnalyzeWalkDefaultRun(const PassPlan*, IDirect3DDevice9*,
                                       RenderQueueEntryRaw* const*, uint32_t) {}
inline void logInstProbeStats(LogFn) {}
#endif

} // namespace propti::ra
