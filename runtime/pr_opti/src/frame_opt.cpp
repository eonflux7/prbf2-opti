#include "frame_opt.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "pr_offsets.h"

namespace propti {

namespace {

template <typename T>
struct VC71Vector {
    uint32_t alval;
    T* first;
    T* last;
    T* end;
};

struct Vec3 {
    float x, y, z;
};

struct Mat4 {
    float m[16];
};

inline void** vtblOf(void* obj) {
    return *reinterpret_cast<void***>(obj);
}

bool patchRel32Call(uint8_t* base, uintptr_t callSiteRva, uintptr_t expectedTargetRva,
                    void* replacement, const char* label, LogFn logFn) {
    uint8_t* site = base + callSiteRva;
    if (site[0] != 0xE8) {
        logFn("frame_opt skip %s @ +0x%X: opcode 0x%02X != 0xE8", label, static_cast<unsigned>(callSiteRva), site[0]);
        return false;
    }
    int32_t origRel = 0;
    std::memcpy(&origRel, site + 1, 4);
    uint8_t* actualTarget = site + 5 + origRel;
    uint8_t* expectedTarget = base + expectedTargetRva;
    if (actualTarget != expectedTarget) {
        logFn("frame_opt skip %s @ +0x%X: target %p != expected %p", label, static_cast<unsigned>(callSiteRva),
              actualTarget, expectedTarget);
        return false;
    }

    DWORD oldProt = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
        logFn("frame_opt skip %s @ +0x%X: VirtualProtect failed", label, static_cast<unsigned>(callSiteRva));
        return false;
    }
    int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(replacement) -
                                          reinterpret_cast<uintptr_t>(site + 5));
    std::memcpy(site + 1, &newRel, 4);
    VirtualProtect(site, 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    return true;
}

// ---------------------------------------------------------------------------
// 1. Player::handleGasClouds once-per-frame active-cloud cache
// ---------------------------------------------------------------------------
using FnPlayerFloat = void (__attribute__((thiscall)) *)(void*, float);
using FnPlayerBool = uint8_t (__attribute__((thiscall)) *)(void*);

struct GasCloudCached {
    void* tmpl;
    int gasType;
    Vec3 pos;
    float radSq;
    float radSq5;
};

FnPlayerFloat g_origHandleGasClouds = nullptr;
FnPlayerFloat g_fnHandleBlurryVision = nullptr;
FnPlayerBool g_fnHasGasCloudImmunity = nullptr;
void** g_psmGlobalPtr = nullptr;
void** g_rendererGlobalPtr = nullptr;

uint32_t g_lastGasScanFrame = 0xFFFFFFFFu;
void* g_lastGasVecFirst = nullptr;
void* g_lastGasVecLast = nullptr;
std::vector<GasCloudCached> g_gasClouds;

uint64_t g_statGasCalls = 0;
uint64_t g_statGasScans = 0;
uint64_t g_statGasEmptySkips = 0;
uint64_t g_statGasCachedRuns = 0;
uint64_t g_statGasBlursTriggered = 0;

void __attribute__((thiscall)) hookPlayerHandleGasClouds(void* player, float dt) {
    ++g_statGasCalls;
    void* psm = g_psmGlobalPtr ? *g_psmGlobalPtr : nullptr;
    void* renderer = g_rendererGlobalPtr ? *g_rendererGlobalPtr : nullptr;
    if (!psm || !renderer || !g_fnHandleBlurryVision || !g_fnHasGasCloudImmunity) {
        g_origHandleGasClouds(player, dt);
        return;
    }

    // 1. Always run handleBlurryVision(dt) verbatim (matches retail 0x00501DB0).
    g_fnHandleBlurryVision(player, dt);

    // 2. Refresh the compact list of active gas-cloud instances once per frame.
    using FnGetInstances = const VC71Vector<void*>* (__attribute__((thiscall)) *)(void*);
    const VC71Vector<void*>* systems = reinterpret_cast<FnGetInstances>(vtblOf(psm)[0x38 / 4])(psm);
    if (!systems) {
        ++g_statGasEmptySkips;
        return;
    }

    const uint32_t frame = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(renderer) + 0x104);
    void* const first = systems->first;
    void* const last = systems->last;

    if (frame != g_lastGasScanFrame || first != g_lastGasVecFirst || last != g_lastGasVecLast) {
        g_lastGasScanFrame = frame;
        g_lastGasVecFirst = first;
        g_lastGasVecLast = last;
        ++g_statGasScans;
        g_gasClouds.clear();

        if (first && last > first) {
            using FnGetTmpl = void* (__attribute__((thiscall)) *)(void*);
            using FnGetGasType = int (__attribute__((thiscall)) *)(void*);
            using FnGetPos = const Vec3& (__attribute__((thiscall)) *)(void*);
            using FnGetRadius = float (__attribute__((thiscall)) *)(void*);
            void* const* cur = static_cast<void* const*>(first);
            void* const* end = static_cast<void* const*>(last);
            for (; cur != end; ++cur) {
                void* sys = *cur;
                if (!sys) continue;
                void* tmpl = reinterpret_cast<FnGetTmpl>(vtblOf(sys)[0x8C / 4])(sys);
                if (!tmpl) continue;
                const int gasType = reinterpret_cast<FnGetGasType>(vtblOf(tmpl)[0x130 / 4])(tmpl);
                if (gasType != 0) {
                    const Vec3& pos = reinterpret_cast<FnGetPos>(vtblOf(sys)[0xA0 / 4])(sys);
                    const float r = reinterpret_cast<FnGetRadius>(vtblOf(sys)[0xAC / 4])(sys);
                    const float rSq = r * r;
                    g_gasClouds.push_back(GasCloudCached{tmpl, gasType, pos, rSq, rSq * 5.0f});
                }
            }
        }
    }

    if (g_gasClouds.empty()) {
        ++g_statGasEmptySkips;
        return;
    }

    if (g_fnHasGasCloudImmunity(player)) {
        return;
    }

    // 3. Evaluate only the cached gas-cloud instances (typically 1-3 vs ~800 total particle systems).
    ++g_statGasCachedRuns;
    auto* pb = static_cast<uint8_t*>(player);
    void* const weak = *reinterpret_cast<void**>(pb + 0xCC);
    if (!weak) return;
    void* const veh = *reinterpret_cast<void**>(static_cast<uint8_t*>(weak) + 0x04);
    if (!veh) return;

    using FnGetAbsPos = const Vec3& (__attribute__((thiscall)) *)(void*);
    const Vec3& here = reinterpret_cast<FnGetAbsPos>(vtblOf(veh)[0x68 / 4])(veh);

    for (const GasCloudCached& gc : g_gasClouds) {
        const float dx = gc.pos.x - here.x;
        const float dy = gc.pos.y - here.y;
        const float dz = gc.pos.z - here.z;
        const float distSq = dx * dx + dy * dy + dz * dz;
        if (distSq < gc.radSq5) {
            pb[0x34D] = 1u; // m_isNearGasCloud
        }
        if (distSq >= gc.radSq) continue;
        if (gc.gasType != 1) continue;

        // Exact retail parameter fetch & call: setBlurryVision(blurTime, holdTime, damage) (+0x2B0)
        using FnGetFloat = float (__attribute__((thiscall)) *)(void*);
        using FnSetBlurry = void (__attribute__((thiscall)) *)(void*, float, float, float);
        void** tv = vtblOf(gc.tmpl);
        const float damage = reinterpret_cast<FnGetFloat>(tv[0x160 / 4])(gc.tmpl);
        const float holdTime = reinterpret_cast<FnGetFloat>(tv[0x140 / 4])(gc.tmpl);
        const float blurTime = reinterpret_cast<FnGetFloat>(tv[0x138 / 4])(gc.tmpl);
        reinterpret_cast<FnSetBlurry>(vtblOf(player)[0x2B0 / 4])(player, blurTime, holdTime, damage);
        ++g_statGasBlursTriggered;
    }
}

// ---------------------------------------------------------------------------
// 2. Renderer::geometryStreamTick cadence gate
// ---------------------------------------------------------------------------
using FnGeomStreamTick = void (__attribute__((thiscall)) *)(void*);
FnGeomStreamTick g_origGeomStreamTick = nullptr;

bool g_streamHasLast = false;
uint32_t g_lastStreamFrame = 0;
float g_lastCamPos[3] = {0.0f, 0.0f, 0.0f};
float g_lastCamFwd[3] = {0.0f, 0.0f, 1.0f};

uint64_t g_statStreamRun = 0;
uint64_t g_statStreamSkip = 0;

void __attribute__((thiscall)) hookGeomStreamTick(void* renderer) {
    if (!renderer) return;

    const uint32_t frame = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(renderer) + 0x104);

    // Fetch camera transform via Renderer::getRenderViewDup (+0x50) -> getViewMatrixPtr (+0x64)
    using FnGetView = void* (__attribute__((thiscall)) *)(void*);
    using FnGetMat = const Mat4* (__attribute__((thiscall)) *)(void*);
    void* view = reinterpret_cast<FnGetView>(vtblOf(renderer)[0x50 / 4])(renderer);
    const Mat4* vm = view ? reinterpret_cast<FnGetMat>(vtblOf(view)[0x64 / 4])(view) : nullptr;

    bool shouldRun = !g_streamHasLast || frame < g_lastStreamFrame || (frame - g_lastStreamFrame) >= 4u || !vm;
    if (!shouldRun && vm) {
        const float dx = vm->m[12] - g_lastCamPos[0];
        const float dy = vm->m[13] - g_lastCamPos[1];
        const float dz = vm->m[14] - g_lastCamPos[2];
        const float moveSq = dx * dx + dy * dy + dz * dz;
        const float fwdDot = vm->m[8] * g_lastCamFwd[0] + vm->m[9] * g_lastCamFwd[1] + vm->m[10] * g_lastCamFwd[2];
        if (moveSq > 16.0f || fwdDot < 0.985f) {
            shouldRun = true;
        }
    }

    if (!shouldRun) {
        ++g_statStreamSkip;
        return;
    }

    g_streamHasLast = true;
    g_lastStreamFrame = frame;
    if (vm) {
        g_lastCamPos[0] = vm->m[12];
        g_lastCamPos[1] = vm->m[13];
        g_lastCamPos[2] = vm->m[14];
        g_lastCamFwd[0] = vm->m[8];
        g_lastCamFwd[1] = vm->m[9];
        g_lastCamFwd[2] = vm->m[10];
    }
    ++g_statStreamRun;
    g_origGeomStreamTick(renderer);
}

// ---------------------------------------------------------------------------
// 3. BF2FrameInterpolator::interpolateObject stationary & translation-only fast-path
// ---------------------------------------------------------------------------
struct InterpEntryRaw {
    void* object;
    Mat4 transform;
};
static_assert(sizeof(InterpEntryRaw) == 68, "BF2FrameInterpolator::Entry is 68 bytes");

struct FrameInterpRaw {
    uint8_t enabled;                         // +0x00
    uint8_t pad01[3];
    int32_t ticks;                           // +0x04
    float fraction;                          // +0x08
    VC71Vector<void*> objects;               // +0x0C
    VC71Vector<InterpEntryRaw> entries;      // +0x1C
};
static_assert(offsetof(FrameInterpRaw, entries) == 0x1C, "FrameInterpRaw::entries offset");

struct Quat {
    float x, y, z, w;
};

using FnPushInterpEntry = void (__attribute__((thiscall)) *)(VC71Vector<InterpEntryRaw>*, const InterpEntryRaw*);
using FnQuatFromMat     = void (__attribute__((thiscall)) *)(Quat*, const Mat4*);
using FnQuatToMat       = void (__attribute__((thiscall)) *)(const Quat*, Mat4*);
using FnQuatSlerp       = void (__attribute__((thiscall)) *)(Quat*, const Quat*, const Quat*, float);

FnPushInterpEntry g_fnPushInterpEntry = nullptr;
FnQuatFromMat     g_fnQuatFromMat     = nullptr;
FnQuatToMat       g_fnQuatToMat       = nullptr;
FnQuatSlerp       g_fnQuatSlerp       = nullptr;
uint32_t g_cidCameraTemplate     = 0;
uint32_t g_cidFreeCameraTemplate = 0;
uint32_t g_cidSoldierTemplate    = 0;
uint32_t g_cidRotBundleTemplate  = 0;

uint64_t g_statInterpVisited = 0;
uint64_t g_statInterpSkipSame = 0;
uint64_t g_statInterpTransOnly = 0;
uint64_t g_statInterpFullSlerp = 0;

inline void pushInterpEntry(FrameInterpRaw* self, void* obj, const Mat4& mat) {
    auto& vec = self->entries;
    if (vec.last && vec.last < vec.end) {
        vec.last->object = obj;
        vec.last->transform = mat;
        ++vec.last;
    } else {
        InterpEntryRaw entry;
        entry.object = obj;
        entry.transform = mat;
        g_fnPushInterpEntry(&vec, &entry);
    }
}

void __attribute__((thiscall)) hookFrameInterpObject(FrameInterpRaw* self, void* obj, float fraction) {
    using FnGetUint  = uint32_t (__attribute__((thiscall)) *)(void*);
    using FnGetPtr   = void* (__attribute__((thiscall)) *)(void*);
    using FnQueryImp = void* (__attribute__((thiscall)) *)(void*, uint32_t);
    using FnGetMat   = const Mat4& (__attribute__((thiscall)) *)(void*);
    using FnSetMat   = void (__attribute__((thiscall)) *)(void*, const Mat4&);

    for (void* cur = obj; cur != nullptr; cur = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(cur) + 0x2C)) {
        const auto* cb = static_cast<const uint8_t*>(cur);
        void* const tmpl = *reinterpret_cast<void* const*>(cb + 0x14);
        const uint32_t classId = reinterpret_cast<FnGetUint>(vtblOf(tmpl)[0x10 / 4])(tmpl);
        void* const child = reinterpret_cast<FnGetPtr>(vtblOf(cur)[0xEC / 4])(cur);

        if (!child &&
            *reinterpret_cast<void* const*>(cb + 0x2C) == nullptr &&
            *reinterpret_cast<void* const*>(cb + 0x38) == nullptr &&
            classId != g_cidCameraTemplate &&
            classId != g_cidFreeCameraTemplate) {
            return;
        }

        void* const parent = *reinterpret_cast<void* const*>(cb + 0x28);
        const Mat4* currentTransform = nullptr;
        bool eligible = true;
        if (parent) {
            currentTransform = &reinterpret_cast<FnGetMat>(vtblOf(cur)[0xE4 / 4])(cur);
            if (classId != g_cidSoldierTemplate) {
                eligible = reinterpret_cast<FnQueryImp>(vtblOf(tmpl)[0x4C / 4])(tmpl, g_cidRotBundleTemplate) != nullptr;
            }
        } else {
            currentTransform = &reinterpret_cast<FnGetMat>(vtblOf(cur)[0x80 / 4])(cur);
        }

        if (eligible) {
            const Mat4* previous = *reinterpret_cast<const Mat4* const*>(cb + 0x08);
            if (previous && std::fabs(currentTransform->m[13] - previous->m[13]) < 4.0f) {
                ++g_statInterpVisited;
                if (std::memcmp(previous, currentTransform, sizeof(Mat4)) == 0) {
                    // Stationary between sim ticks: A -> A interpolation is an exact identity no-op,
                    // avoiding Quat conversions, setTransformation dirtying, and postRender restore.
                    ++g_statInterpSkipSame;
                } else {
                    pushInterpEntry(self, cur, *currentTransform);

                    const float* pm = previous->m;
                    const float* cm = currentTransform->m;
                    Mat4 out;
                    const bool rotSame =
                        (pm[0] == cm[0] && pm[1] == cm[1] && pm[2]  == cm[2] &&
                         pm[4] == cm[4] && pm[5] == cm[5] && pm[6]  == cm[6] &&
                         pm[8] == cm[8] && pm[9] == cm[9] && pm[10] == cm[10]);

                    if (rotSame) {
                        ++g_statInterpTransOnly;
                        out = *currentTransform;
                        out.m[12] = pm[12] + (cm[12] - pm[12]) * fraction;
                        out.m[13] = pm[13] + (cm[13] - pm[13]) * fraction;
                        out.m[14] = pm[14] + (cm[14] - pm[14]) * fraction;
                    } else {
                        ++g_statInterpFullSlerp;
                        std::memset(out.m, 0, sizeof(out.m));
                        out.m[0] = out.m[5] = out.m[10] = out.m[15] = 1.0f;
                        Quat from{0.0f, 0.0f, 0.0f, 1.0f};
                        Quat to{0.0f, 0.0f, 0.0f, 1.0f};
                        Quat blended{0.0f, 0.0f, 0.0f, 1.0f};
                        g_fnQuatFromMat(&from, previous);
                        g_fnQuatFromMat(&to, currentTransform);
                        g_fnQuatSlerp(&blended, &from, &to, fraction);
                        g_fnQuatToMat(&blended, &out);
                        out.m[12] = pm[12] + (cm[12] - pm[12]) * fraction;
                        out.m[13] = pm[13] + (cm[13] - pm[13]) * fraction;
                        out.m[14] = pm[14] + (cm[14] - pm[14]) * fraction;
                    }

                    if (parent) {
                        reinterpret_cast<FnSetMat>(vtblOf(cur)[0xE8 / 4])(cur, out);
                    } else {
                        reinterpret_cast<FnSetMat>(vtblOf(cur)[0x88 / 4])(cur, out);
                    }
                }
            }
        }

        if (child) {
            hookFrameInterpObject(self, child, fraction);
        }
    }
}

// ---------------------------------------------------------------------------
// 4. Thread-safe fused-RLE Skeleton::executeAnimations (PRBF2.exe 0x007F5370)
// ---------------------------------------------------------------------------
// Replaces retail's global g_boneStaging[256] (0x00A2AB24), per-bone shared
// BoneAnimation::updateFrameCache writes, 14x/bone redundant RLE walks + float
// divisions, and per-frame m_pendingStages free/realloc churn.

struct BoneDataRaw {
    uint16_t channelEnd[6];  // +0x00..+0x0B
    uint16_t* samples;       // +0x0C
};
static_assert(sizeof(BoneDataRaw) == 16, "BoneDataRaw is 16 bytes");

struct BoneAnimationRaw {
    uint8_t loaded;          // +0x00
    uint8_t looping;         // +0x01
    uint8_t pad02[2];
    float originalLength;    // +0x04
    float length;            // +0x08
    float invLength;         // +0x0C
    float blendInTime;       // +0x10
    float lastTime;          // +0x14 (not written by our thread-safe sampler)
    int32_t frameA;          // +0x18
    float frameFraction;     // +0x1C
    int32_t frameB;          // +0x20
    int32_t baseBone;        // +0x24
    int32_t boneCount;       // +0x28
    uint16_t* boneIds;       // +0x2C
    uint16_t* boneIdToIndex; // +0x30
    uint16_t maxBoneId;      // +0x34
    uint16_t pad36;
    uint16_t minBoneId;      // +0x38
    uint16_t pad3A;
    uint16_t frameCount;     // +0x3C (CompressedAnim)
    uint8_t compBoneCount;   // +0x3E
    uint8_t precisionBits;   // +0x3F
    BoneDataRaw* boneData;   // +0x40
    int32_t jitterChance;    // +0x44
    float jitterAmplitude;   // +0x48
};
static_assert(offsetof(BoneAnimationRaw, baseBone) == 0x24, "BoneAnimation::baseBone offset");
static_assert(offsetof(BoneAnimationRaw, frameCount) == 0x3C, "BoneAnimation::frameCount offset");
static_assert(offsetof(BoneAnimationRaw, jitterChance) == 0x44, "BoneAnimation::jitterChance offset");

struct ApplyStageRaw {
    float weight;              // +0x00
    BoneAnimationRaw* animA;   // +0x04
    float timeA;               // +0x08
    float blend;               // +0x0C
    float weightFactor;        // +0x10
    BoneAnimationRaw* animB;   // +0x14
    float timeB;               // +0x18
};
static_assert(sizeof(ApplyStageRaw) == 0x1C, "ApplyStage is 28 bytes");

struct SkeletonBoneRaw {
    Mat4 transform;            // +0x00
    Mat4* overrideMat;         // +0x40
    int8_t ikHandleIndex;      // +0x44
    uint8_t transformEnabled;  // +0x45
    uint8_t pad46[2];
};
static_assert(sizeof(SkeletonBoneRaw) == 0x48, "Skeleton::Bone is 72 bytes");

struct SkeletonBoneTmplRaw {
    int32_t index;             // +0x00
    int16_t nameId;            // +0x04
    int16_t parentIndex;       // +0x06
    int32_t depth;             // +0x08
    Vec3 collisionOffset;      // +0x0C
    float float18;             // +0x18
    float float1C;             // +0x1C
    int32_t dword20;           // +0x20
};
static_assert(sizeof(SkeletonBoneTmplRaw) == 0x24, "Skeleton::BoneTemplate is 36 bytes");

struct SkeletonRaw {
    float baseWeight;                     // +0x00
    SkeletonBoneRaw* bones;               // +0x04
    SkeletonBoneTmplRaw* boneTemplates;   // +0x08
    uint8_t hasLoadedArrays;              // +0x0C
    uint8_t pad0D[3];
    Mat4* transforms;                     // +0x10
    int32_t boneCount;                    // +0x14
    VC71Vector<uint8_t> ikHandles;        // +0x18 (16B)
    VC71Vector<int32_t> collBones;        // +0x28 (16B)
    VC71Vector<ApplyStageRaw> pending;    // +0x38 (16B: first=+0x3C, last=+0x40, end=+0x44)
};
static_assert(offsetof(SkeletonRaw, pending) == 0x38, "Skeleton::pendingStages PE offset");

struct DecodedAnimFrame {
    const BoneAnimationRaw* anim;
    int frameA;
    int frameB;
    float frac;
    float posScale;
};

struct PreppedStage {
    ApplyStageRaw raw;
    DecodedAnimFrame frameA;
    DecodedAnimFrame frameB;
};

constexpr int kSkelMaxBones = 256;
constexpr int kSkelMaxStagesPerBone = 5;

struct BoneStagingSlot {
    int stageIdx[kSkelMaxStagesPerBone];
    int count;
};

thread_local BoneStagingSlot tl_boneStaging[kSkelMaxBones];
thread_local PreppedStage tl_preppedStages[128];

using FnCrtRand = int (__cdecl *)();
FnCrtRand* g_iatRandPtr = nullptr;

int64_t g_skelQpcFreq = 1;
int64_t g_ticksSkelExec = 0;
uint64_t g_statSkelExecCalls = 0;
uint64_t g_statSkelBones = 0;
uint64_t g_statSkelConstSkip = 0;
uint64_t g_statSkelNlerp = 0;
uint64_t g_statSkelFullSlerp = 0;

inline int64_t frameQpcNow() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline void computeAnimFrame(const BoneAnimationRaw* anim, float time, DecodedAnimFrame& out) {
    out.anim = anim;
    if (!anim || !anim->loaded) {
        out.frameA = 0;
        out.frameB = 0;
        out.frac = 0.0f;
        out.posScale = 1.0f;
        return;
    }
    const int frameCount = static_cast<int>(anim->frameCount);
    const float norm = time * anim->invLength;
    int span = frameCount;
    int fa = -1;
    int fb = 0;
    float frac = 0.0f;

    if (!anim->looping) {
        span = frameCount - 1;
        if (norm >= 1.0f) {
            frac = 1.0f;
            fa = frameCount - 2;
            fb = frameCount - 1;
        } else if (norm <= 0.0f) {
            frac = 0.0f;
            fa = 0;
            fb = 1;
        }
    }
    if (fa == -1) {
        float integral = 0.0f;
        float f = std::modf(norm, &integral);
        if (f < 0.0f) f += 1.0f;
        const float scaled = f * static_cast<float>(span);
        frac = std::modf(scaled, &integral);
        fa = static_cast<int>(integral);
        if (fa >= frameCount) fa = 0;
        fb = fa + 1;
        if (fb >= frameCount) fb = 0;
    }
    out.frameA = fa;
    out.frameB = fb;
    out.frac = frac;
    const uint32_t denom = (1u << (anim->precisionBits & 31u)) - 1u;
    out.posScale = (denom != 0u) ? (1.0f / static_cast<float>(denom)) : 1.0f;
}

inline int16_t decodeChannelSingle(const uint16_t* stream, int frame) {
    int f = frame;
    int blockStart = 0;
    const uint8_t* header = reinterpret_cast<const uint8_t*>(stream);
    int run = header[0] & 0x7F;
    uint8_t flags = header[0];
    while (f > run - 1) {
        f -= run;
        blockStart += header[1];
        header = reinterpret_cast<const uint8_t*>(stream + blockStart);
        flags = header[0];
        run = flags & 0x7F;
    }
    return (flags & 0x80) ? static_cast<int16_t>(stream[blockStart + 1])
                          : static_cast<int16_t>(stream[blockStart + 1 + f]);
}

// Single-pass dual-frame RLE decode; returns true if raw samples A and B are identical.
inline bool decodeChannelPair(const BoneDataRaw& bd, int ch, int frameA, int frameB,
                              float scale, float& outA, float& outB) {
    const uint16_t* stream = ch ? (bd.samples + bd.channelEnd[ch - 1]) : bd.samples;
    if (frameB == frameA + 1) {
        int f = frameA;
        int blockStart = 0;
        const uint8_t* header = reinterpret_cast<const uint8_t*>(stream);
        int run = header[0] & 0x7F;
        uint8_t flags = header[0];
        while (f > run - 1) {
            f -= run;
            blockStart += header[1];
            header = reinterpret_cast<const uint8_t*>(stream + blockStart);
            flags = header[0];
            run = flags & 0x7F;
        }
        int16_t sA, sB;
        if (flags & 0x80) {
            sA = static_cast<int16_t>(stream[blockStart + 1]);
            if (f + 1 < run) {
                outA = outB = scale * static_cast<float>(sA);
                return true;
            }
            const int nextStart = blockStart + header[1];
            sB = static_cast<int16_t>(stream[nextStart + 1]);
        } else {
            sA = static_cast<int16_t>(stream[blockStart + 1 + f]);
            if (f + 1 < run) {
                sB = static_cast<int16_t>(stream[blockStart + 2 + f]);
            } else {
                const int nextStart = blockStart + header[1];
                sB = static_cast<int16_t>(stream[nextStart + 1]);
            }
        }
        outA = scale * static_cast<float>(sA);
        outB = scale * static_cast<float>(sB);
        return sA == sB;
    }
    const int16_t sA = decodeChannelSingle(stream, frameA);
    const int16_t sB = (frameB == frameA) ? sA : decodeChannelSingle(stream, frameB);
    outA = scale * static_cast<float>(sA);
    outB = scale * static_cast<float>(sB);
    return sA == sB;
}

inline void quatSlerpFast(Quat& out, const Quat& a, const Quat& b, float t) {
    float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    float sign = 1.0f;
    if (dot < 0.0f) {
        dot = -dot;
        sign = -1.0f;
    }
    if (dot >= 0.9995f) {
        const float s0 = 1.0f - t;
        const float s1 = sign * t;
        const float rx = a.x * s0 + b.x * s1;
        const float ry = a.y * s0 + b.y * s1;
        const float rz = a.z * s0 + b.z * s1;
        const float rw = a.w * s0 + b.w * s1;
        if (dot >= 0.999999f) {
            out = {rx, ry, rz, rw};
        } else {
            const float invLen = 1.0f / std::sqrt(rx * rx + ry * ry + rz * rz + rw * rw);
            out = {rx * invLen, ry * invLen, rz * invLen, rw * invLen};
        }
        ++g_statSkelNlerp;
        return;
    }
    if (dot > 1.0f) dot = 1.0f;
    const float theta = std::acos(dot);
    const float invSin = 1.0f / std::sin(theta);
    const float s0 = std::sin((1.0f - t) * theta) * invSin;
    const float s1 = sign * std::sin(t * theta) * invSin;
    out.x = a.x * s0 + b.x * s1;
    out.y = a.y * s0 + b.y * s1;
    out.z = a.z * s0 + b.z * s1;
    out.w = a.w * s0 + b.w * s1;
    ++g_statSkelFullSlerp;
}

inline void quatToMatFast(const Quat& q, Mat4& out) {
    const float s = 2.0f / (q.y * q.y + q.x * q.x + q.z * q.z + q.w * q.w);
    const float xs = q.x * s, ys = q.y * s, zs = q.z * s;
    const float xx = q.x * xs, yy = q.y * ys, zz = q.z * zs;
    const float xy = q.x * ys, xz = q.x * zs, yz = q.z * ys;
    const float xw = q.w * xs, yw = q.w * ys, zw = q.w * zs;
    out.m[0]  = 1.0f - (yy + zz);
    out.m[1]  = xy - zw;
    out.m[2]  = xz + yw;
    out.m[3]  = 0.0f;
    out.m[4]  = xy + zw;
    out.m[5]  = 1.0f - (zz + xx);
    out.m[6]  = yz - xw;
    out.m[7]  = 0.0f;
    out.m[8]  = xz - yw;
    out.m[9]  = xw + yz;
    out.m[10] = 1.0f - (xx + yy);
    out.m[11] = 0.0f;
    out.m[12] = 0.0f;
    out.m[13] = 0.0f;
    out.m[14] = 0.0f;
    out.m[15] = 1.0f;
}

inline void quatFromMatFast(Quat& out, const Mat4& m) {
    static constexpr int nxt[3] = {1, 2, 0};
    const float trace = m.m[0] + m.m[5] + m.m[10];
    if (trace > 0.0f) {
        const float s = std::sqrt(trace + 1.0f);
        const float t = 0.5f / s;
        out.w = 0.5f * s;
        out.x = (m.m[9] - m.m[6]) * t;
        out.y = (m.m[2] - m.m[8]) * t;
        out.z = (m.m[4] - m.m[1]) * t;
    } else {
        int i = (m.m[5] > m.m[0]) ? 1 : 0;
        if (m.m[10] > m.m[5 * i]) i = 2;
        const int j = nxt[i], k = nxt[j];
        float s = std::sqrt(m.m[5 * i] - (m.m[5 * k] + m.m[5 * j]) + 1.0f);
        float q[3];
        q[i] = s * 0.5f;
        if (std::fabs(s) > 0.00000023841858f) s = 0.5f / s;
        out.w = (m.m[4 * k + j] - m.m[4 * j + k]) * s;
        q[j] = (m.m[4 * i + j] + m.m[4 * j + i]) * s;
        q[k] = (m.m[4 * i + k] + m.m[4 * k + i]) * s;
        out.x = q[0];
        out.y = q[1];
        out.z = q[2];
    }
    const float len = std::sqrt(out.w * out.w + out.x * out.x + out.y * out.y + out.z * out.z);
    if (len >= FLT_EPSILON) {
        const float inv = 1.0f / len;
        out.w *= inv;
        out.x *= inv;
        out.y *= inv;
        out.z *= inv;
    } else {
        out = {0.0f, 0.0f, 0.0f, 1.0f};
    }
}

inline void sampleBoneAnimFast(const DecodedAnimFrame& df, int boneIndex,
                               Quat& outRot, Vec3& outPos, float jitter) {
    const BoneAnimationRaw* anim = df.anim;
    if (!anim || !anim->loaded) return;

    if (boneIndex < 0 || boneIndex > static_cast<int>(anim->maxBoneId) ||
        anim->boneIdToIndex[boneIndex] == 0xFFFFu) {
        outRot = {0.0f, 0.0f, 0.0f, 1.0f};
        outPos = {0.0f, 0.0f, 0.0f};
        return;
    }

    const BoneDataRaw& bd = anim->boneData[anim->boneIdToIndex[boneIndex]];
    constexpr float kRotScale = 1.0f / 32767.0f;

    Quat qa, qb;
    const bool rxSame = decodeChannelPair(bd, 0, df.frameA, df.frameB, kRotScale, qa.x, qb.x);
    const bool rySame = decodeChannelPair(bd, 1, df.frameA, df.frameB, kRotScale, qa.y, qb.y);
    const bool rzSame = decodeChannelPair(bd, 2, df.frameA, df.frameB, kRotScale, qa.z, qb.z);
    const bool rwSame = decodeChannelPair(bd, 3, df.frameA, df.frameB, kRotScale, qa.w, qb.w);

    if (rxSame && rySame && rzSame && rwSame) {
        outRot = qa;
        ++g_statSkelConstSkip;
    } else {
        quatSlerpFast(outRot, qa, qb, df.frac);
    }

    Vec3 ta, tb;
    const bool txSame = decodeChannelPair(bd, 4, df.frameA, df.frameB, df.posScale, ta.x, tb.x);
    const bool tySame = decodeChannelPair(bd, 5, df.frameA, df.frameB, df.posScale, ta.y, tb.y);
    const bool tzSame = decodeChannelPair(bd, 6, df.frameA, df.frameB, df.posScale, ta.z, tb.z);

    if ((txSame && tySame && tzSame) ||
        (std::fabs(ta.x - tb.x) <= FLT_EPSILON &&
         std::fabs(ta.y - tb.y) <= FLT_EPSILON &&
         std::fabs(ta.z - tb.z) <= FLT_EPSILON)) {
        outPos = ta;
    } else {
        const float f = df.frac;
        outPos.x = ta.x + (tb.x - ta.x) * f;
        outPos.y = ta.y + (tb.y - ta.y) * f;
        outPos.z = ta.z + (tb.z - ta.z) * f;
    }

    if (boneIndex == 0 && anim->jitterChance != 0 && g_iatRandPtr && *g_iatRandPtr) {
        FnCrtRand fnRand = *g_iatRandPtr;
        if ((fnRand() % 10) < anim->jitterChance) {
            const float amp = jitter * anim->jitterAmplitude;
            outPos.x += amp * static_cast<float>((fnRand() % 256) - 128) * 0.00390625f;
            outPos.y += amp * static_cast<float>((fnRand() % 256) - 128) * 0.00390625f;
        }
    }
}

inline void mat3RotMult(Mat4& out, const Mat4& a, const Mat4& b) {
    for (int r = 0; r < 3; ++r) {
        const float a0 = a.m[r * 4 + 0];
        const float a1 = a.m[r * 4 + 1];
        const float a2 = a.m[r * 4 + 2];
        out.m[r * 4 + 0] = a0 * b.m[0] + a1 * b.m[4] + a2 * b.m[8];
        out.m[r * 4 + 1] = a0 * b.m[1] + a1 * b.m[5] + a2 * b.m[9];
        out.m[r * 4 + 2] = a0 * b.m[2] + a1 * b.m[6] + a2 * b.m[10];
        out.m[r * 4 + 3] = 0.0f;
    }
    out.m[12] = out.m[13] = out.m[14] = 0.0f;
    out.m[15] = 1.0f;
}

void calculateTransformedFast(SkeletonRaw* skel, int boneIndex, const DecodedAnimFrame& df,
                              Quat& outRot, Vec3& outPos) {
    Quat accum{0.0f, 0.0f, 0.0f, 1.0f};
    Mat4 hierarchy{};
    hierarchy.m[0] = hierarchy.m[5] = hierarchy.m[10] = hierarchy.m[15] = 1.0f;

    if (boneIndex != -1) {
        int bone = boneIndex;
        do {
            Quat sample{0.0f, 0.0f, 0.0f, 1.0f};
            Vec3 pos{0.0f, 0.0f, 0.0f};
            sampleBoneAnimFast(df, bone, sample, pos, 1.0f);

            const float ax = accum.x, ay = accum.y, az = accum.z, aw = accum.w;
            accum.w = sample.w * aw - (az * sample.z + ay * sample.y + ax * sample.x);
            accum.x = sample.w * ax + (ay * sample.z - az * sample.y) + sample.x * aw;
            accum.y = sample.y * aw + sample.x * az - ax * sample.z + ay * sample.w;
            accum.z = ax * sample.y - sample.x * ay + sample.z * aw + az * sample.w;

            if (bone == boneIndex) {
                outPos = pos;
            } else {
                Mat4 prod;
                mat3RotMult(prod, hierarchy, skel->bones[bone].transform);
                hierarchy = prod;
            }
            bone = skel->boneTemplates[bone].parentIndex;
        } while (bone != -1);
    }

    Quat inv{0.0f, 0.0f, 0.0f, 1.0f};
    quatFromMatFast(inv, hierarchy);
    const float lenSq = inv.x * inv.x + inv.y * inv.y + inv.z * inv.z + inv.w * inv.w;
    inv.x = -inv.x;
    inv.y = -inv.y;
    inv.z = -inv.z;
    if (std::fabs(lenSq) <= FLT_EPSILON) {
        inv = {0.0f, 0.0f, 0.0f, 0.0f};
    } else {
        const float s = 1.0f / lenSq;
        inv.w *= s; inv.x *= s; inv.y *= s; inv.z *= s;
    }

    const float ax = accum.x, ay = accum.y, az = accum.z, aw = accum.w;
    outRot.w = inv.w * aw - (ay * inv.y + ax * inv.x + az * inv.z);
    outRot.x = (inv.x * aw + (ay * inv.z - az * inv.y)) + inv.w * ax;
    outRot.y = inv.y * aw + (az * inv.x - ax * inv.z) + inv.w * ay;
    outRot.z = inv.z * aw + (ax * inv.y - ay * inv.x) + inv.w * az;
}

inline void pushBoneStageIdx(BoneStagingSlot& slot, float weight, int stageIdx) {
    int count = slot.count;
    if (weight >= 1.0f && count > 0) {
        count = 0;
    }
    if (count >= kSkelMaxStagesPerBone) {
        for (int i = 1; i < count; ++i) {
            slot.stageIdx[i - 1] = slot.stageIdx[i];
        }
        count = kSkelMaxStagesPerBone - 1;
    }
    slot.stageIdx[count] = stageIdx;
    slot.count = count + 1;
}

void __attribute__((thiscall)) hookSkeletonExecuteAnimations(SkeletonRaw* skel) {
    if (!skel) return;
    const int64_t t0 = frameQpcNow();
    ++g_statSkelExecCalls;

    const int boneCount = skel->boneCount;
    const size_t pendingCount = (skel->pending.first && skel->pending.last > skel->pending.first)
        ? static_cast<size_t>(skel->pending.last - skel->pending.first)
        : 0u;

    if (boneCount <= 0 || pendingCount == 0u) {
        if (skel->pending.first) skel->pending.last = skel->pending.first;
        g_ticksSkelExec += (frameQpcNow() - t0);
        return;
    }

    const int clampedBones = (boneCount < kSkelMaxBones) ? boneCount : kSkelMaxBones;
    for (int i = 0; i < clampedBones; ++i) {
        tl_boneStaging[i].count = 0;
    }

    // Precompute decoded frame indices once per ApplyStage (instead of 75x per bone).
    const size_t stageLimit = (pendingCount < 128u) ? pendingCount : 128u;
    const ApplyStageRaw* pending = skel->pending.first;
    for (size_t s = 0; s < stageLimit; ++s) {
        PreppedStage& ps = tl_preppedStages[s];
        ps.raw = pending[s];
        computeAnimFrame(ps.raw.animA, ps.raw.timeA, ps.frameA);
        if (ps.raw.animB) {
            computeAnimFrame(ps.raw.animB, ps.raw.timeB, ps.frameB);
        }

        const BoneAnimationRaw* animA = ps.raw.animA;
        if (!animA) continue;
        const int aBones = animA->boneCount;
        const uint16_t* ids = animA->boneIds;
        const int baseBone = animA->baseBone;
        const bool isBlended = (ps.raw.animB != nullptr);
        const float w = ps.raw.weight;
        const int sIdx = static_cast<int>(s);

        for (int bi = 0; bi < aBones; ++bi) {
            const uint16_t boneIdx = ids[bi];
            if (isBlended && boneIdx == 0xFFFFu) continue;
            if (boneIdx >= static_cast<uint16_t>(clampedBones)) continue;
            if (baseBone > 0 && static_cast<int>(boneIdx) < baseBone) continue;
            pushBoneStageIdx(tl_boneStaging[boneIdx], w, sIdx);
        }
    }

    // Keep m_pendingStages capacity warm (like ELF) instead of freeing/reallocating every frame!
    skel->pending.last = skel->pending.first;

    SkeletonBoneRaw* bones = skel->bones;
    const float baseWeight = skel->baseWeight;

    for (int boneIndex = 0; boneIndex < clampedBones; ++boneIndex) {
        SkeletonBoneRaw& bone = bones[boneIndex];
        BoneStagingSlot& staging = tl_boneStaging[boneIndex];

        if (!bone.transformEnabled) {
            staging.count = 0;
            continue;
        }
        const int stageCount = staging.count;
        if (stageCount == 0) continue;
        ++g_statSkelBones;

        Quat accRot{0.0f, 0.0f, 0.0f, 1.0f};
        Vec3 accPos{0.0f, 0.0f, 0.0f};
        float runningWeight = baseWeight;

        for (int si = 0; si < stageCount; ++si) {
            const PreppedStage& ps = tl_preppedStages[staging.stageIdx[si]];
            const float stageWeight = ps.raw.weight;
            runningWeight *= ps.raw.weightFactor;

            Quat stageRot{0.0f, 0.0f, 0.0f, 1.0f};
            Vec3 stagePos{0.0f, 0.0f, 0.0f};

            if (ps.raw.animB) {
                Quat rotA{0.0f, 0.0f, 0.0f, 1.0f}, rotB{0.0f, 0.0f, 0.0f, 1.0f};
                Vec3 posA{0.0f, 0.0f, 0.0f}, posB{0.0f, 0.0f, 0.0f};
                sampleBoneAnimFast(ps.frameA, boneIndex, rotA, posA, stageWeight);
                sampleBoneAnimFast(ps.frameB, boneIndex, rotB, posB, stageWeight);
                const float blend = ps.raw.blend;
                quatSlerpFast(stageRot, rotA, rotB, blend);
                stagePos.x = posA.x + (posB.x - posA.x) * blend;
                stagePos.y = posA.y + (posB.y - posA.y) * blend;
                stagePos.z = posA.z + (posB.z - posA.z) * blend;
            } else {
                if (ps.raw.animA->baseBone == boneIndex) {
                    calculateTransformedFast(skel, boneIndex, ps.frameA, stageRot, stagePos);
                } else {
                    sampleBoneAnimFast(ps.frameA, boneIndex, stageRot, stagePos, stageWeight);
                }
            }

            if (si > 0 && stageWeight < 1.0f) {
                const Quat prev = accRot;
                quatSlerpFast(accRot, prev, stageRot, stageWeight);
                accPos.x += (stagePos.x - accPos.x) * stageWeight;
                accPos.y += (stagePos.y - accPos.y) * stageWeight;
                accPos.z += (stagePos.z - accPos.z) * stageWeight;
            } else {
                accRot = stageRot;
                accPos = stagePos;
            }
        }

        if (runningWeight < 1.0f) {
            Quat current{0.0f, 0.0f, 0.0f, 0.0f};
            quatFromMatFast(current, bone.transform);
            if (std::fabs(current.x) < 0.001f) current.x = 0.0f;
            if (std::fabs(current.y) < 0.001f) current.y = 0.0f;
            if (std::fabs(current.z) < 0.001f) current.z = 0.0f;
            const Quat animated = accRot;
            quatSlerpFast(accRot, current, animated, runningWeight);
            const float bx = bone.transform.m[12];
            const float by = bone.transform.m[13];
            const float bz = bone.transform.m[14];
            accPos.x = bx + (accPos.x - bx) * runningWeight;
            accPos.y = by + (accPos.y - by) * runningWeight;
            accPos.z = bz + (accPos.z - bz) * runningWeight;
        }

        quatToMatFast(accRot, bone.transform);
        bone.transform.m[12] = accPos.x;
        bone.transform.m[13] = accPos.y;
        bone.transform.m[14] = accPos.z;
        staging.count = 0;
    }

    g_ticksSkelExec += (frameQpcNow() - t0);
}

} // namespace

bool installFrameOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LogFn logFn) {
    if (!cfg.optCullPrep || !exeMod || !rendMod) return false;

    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    g_skelQpcFreq = (freq.QuadPart > 0) ? freq.QuadPart : 1;

    uint8_t* exeBase = reinterpret_cast<uint8_t*>(exeMod);
    uint8_t* rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_iatRandPtr = reinterpret_cast<FnCrtRand*>(exeBase + proffsets::exe::kIat_Msvcr71_Rand);

    g_psmGlobalPtr = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_ParticleManager);
    g_rendererGlobalPtr = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_Renderer);
    g_origHandleGasClouds = reinterpret_cast<FnPlayerFloat>(exeBase + proffsets::exe::kFn_Player_HandleGasClouds);
    g_fnHandleBlurryVision = reinterpret_cast<FnPlayerFloat>(exeBase + proffsets::exe::kFn_Player_HandleBlurryVis);
    g_fnHasGasCloudImmunity = reinterpret_cast<FnPlayerBool>(exeBase + proffsets::exe::kFn_Player_HasGasImmunity);
    g_origGeomStreamTick = reinterpret_cast<FnGeomStreamTick>(rendBase + proffsets::renddx9::kFn_GeomStreamTick);
    g_gasClouds.reserve(16);

    g_fnPushInterpEntry     = reinterpret_cast<FnPushInterpEntry>(exeBase + proffsets::exe::kFn_FrameInterp_PushEntry);
    g_fnQuatFromMat         = reinterpret_cast<FnQuatFromMat>(exeBase + proffsets::exe::kFn_Quat_FromMat);
    g_fnQuatToMat           = reinterpret_cast<FnQuatToMat>(exeBase + proffsets::exe::kFn_Quat_ToMat);
    g_fnQuatSlerp           = reinterpret_cast<FnQuatSlerp>(exeBase + proffsets::exe::kFn_Quat_Slerp);
    g_cidCameraTemplate     = *reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_CameraTemplate);
    g_cidFreeCameraTemplate = *reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_FreeCamTemplate);
    g_cidSoldierTemplate    = *reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_SoldierTemplate);
    g_cidRotBundleTemplate  = *reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_RotBundleTmpl);

    int ok = 0;
    ok += patchRel32Call(exeBase,
                         proffsets::exe::kCallSite_PlayerGasClouds,
                         proffsets::exe::kFn_Player_HandleGasClouds,
                         reinterpret_cast<void*>(&hookPlayerHandleGasClouds),
                         "Player::handleGasClouds",
                         logFn);
    ok += patchRel32Call(rendBase,
                         proffsets::renddx9::kCallSite_GeomStreamTick,
                         proffsets::renddx9::kFn_GeomStreamTick,
                         reinterpret_cast<void*>(&hookGeomStreamTick),
                         "Renderer::geomStreamTick",
                         logFn);

    int okInterp = 0;
    const uintptr_t interpSites[4] = {
        proffsets::exe::kCallSite_FrameInterp_Obj1,
        proffsets::exe::kCallSite_FrameInterp_Obj2,
        proffsets::exe::kCallSite_FrameInterp_Obj3,
        proffsets::exe::kCallSite_FrameInterp_Obj4,
    };
    for (int i = 0; i < 4; ++i) {
        okInterp += patchRel32Call(exeBase,
                                   interpSites[i],
                                   proffsets::exe::kFn_FrameInterp_InterpObj,
                                   reinterpret_cast<void*>(&hookFrameInterpObject),
                                   "FrameInterp::interpObj",
                                   logFn);
    }

    int okSkel = patchRel32Call(exeBase,
                                proffsets::exe::kCallSite_Skel_ExecAnims,
                                proffsets::exe::kFn_Skel_ExecuteAnimations,
                                reinterpret_cast<void*>(&hookSkeletonExecuteAnimations),
                                "Skeleton::executeAnimations",
                                logFn);

    logFn("frame_opt hooks installed: %d/2 (gasClouds + geomStreamTick), interpObj=%d/4, skelExec=%d/1",
          ok, okInterp, okSkel);
    return (ok + okInterp + okSkel) > 0;
}

void logFrameOptStats(LogFn logFn) {
    if (!logFn || (g_statGasCalls == 0 && g_statStreamRun == 0 && g_statInterpVisited == 0)) return;
    const double skelTotalMs = static_cast<double>(g_ticksSkelExec) * 1000.0 / static_cast<double>(g_skelQpcFreq);
    logFn("frame_opt stats: gasClouds(calls=%llu scans=%llu empty=%llu cached=%llu blurs=%llu) "
          "geomStream(run=%llu skip=%llu) interpObj(vis=%llu skipSame=%llu transOnly=%llu slerp=%llu) "
          "skelExec(calls=%llu totalMs=%.1f bones=%llu cSkip=%llu nlerp=%llu slerp=%llu)",
          static_cast<unsigned long long>(g_statGasCalls),
          static_cast<unsigned long long>(g_statGasScans),
          static_cast<unsigned long long>(g_statGasEmptySkips),
          static_cast<unsigned long long>(g_statGasCachedRuns),
          static_cast<unsigned long long>(g_statGasBlursTriggered),
          static_cast<unsigned long long>(g_statStreamRun),
          static_cast<unsigned long long>(g_statStreamSkip),
          static_cast<unsigned long long>(g_statInterpVisited),
          static_cast<unsigned long long>(g_statInterpSkipSame),
          static_cast<unsigned long long>(g_statInterpTransOnly),
          static_cast<unsigned long long>(g_statInterpFullSlerp),
          static_cast<unsigned long long>(g_statSkelExecCalls),
          skelTotalMs,
          static_cast<unsigned long long>(g_statSkelBones),
          static_cast<unsigned long long>(g_statSkelConstSkip),
          static_cast<unsigned long long>(g_statSkelNlerp),
          static_cast<unsigned long long>(g_statSkelFullSlerp));
}

} // namespace propti
