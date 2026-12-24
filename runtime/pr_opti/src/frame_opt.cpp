#include "frame_opt.h"
#include "overlap_opt.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <emmintrin.h>
#include <iterator>
#include <vector>

#include "object_drawer_opt.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "timing.h"

namespace propti {

namespace {

bool g_logEnabled = false;

bool patchRel32CallRva(uint8_t* base, uintptr_t callSiteRva, uintptr_t expectedTargetRva,
                       void* replacement, const char* label, LogFn logFn) {
    return patchRel32Call(base + callSiteRva,
                          reinterpret_cast<uintptr_t>(base + expectedTargetRva),
                          replacement, nullptr, logFn, label);
}

inline int32_t fastFloorInt(float x) {
    const int32_t i = _mm_cvttss_si32(_mm_set_ss(x));
    return i - (x < static_cast<float>(i) ? 1 : 0);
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
void* g_fnObjGetAbsPos = nullptr;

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

    const auto* vb = static_cast<const uint8_t*>(veh);
    Vec3 here;
    if ((*reinterpret_cast<const uint32_t*>(vb + 0x04) & 0x00080000u) == 0u &&
        g_fnObjGetAbsPos && vtblOf(veh)[0x68 / 4] == g_fnObjGetAbsPos) {
        here = *reinterpret_cast<const Vec3*>(vb + 0xB8);
    } else {
        using FnGetAbsPos = const Vec3& (__attribute__((thiscall)) *)(void*);
        here = reinterpret_cast<FnGetAbsPos>(vtblOf(veh)[0x68 / 4])(veh);
    }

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
int64_t g_lastStreamQpc = 0;
float g_lastCamPos[3] = {0.0f, 0.0f, 0.0f};
float g_lastCamFwd[3] = {0.0f, 0.0f, 1.0f};

uint64_t g_statStreamRun = 0;
uint64_t g_statStreamSkip = 0;
int64_t g_ticksOrigGeomStream = 0;
int64_t g_maxTicksOrigGeomStream = 0;

void __attribute__((thiscall)) hookGeomStreamTick(void* renderer) {
    // Join deferred Stage 2 audio lane strictly at the end of Renderer::renderFrame()
    // (after ParticleMgr::draw + PostProduction + HudMgr::render + EndScene + Present).
    onRenderFrameEndOverlapHook();
    if (!renderer) return;

    const int64_t nowQpc = qpcNow();
    const int64_t minIntervalTicks = (qpcFreq() * 60) / 1000;

    // Fetch camera transform via Renderer::getRenderViewDup (+0x50) -> getViewMatrixPtr (+0x64)
    using FnGetView = void* (__attribute__((thiscall)) *)(void*);
    using FnGetMat = const Mat4* (__attribute__((thiscall)) *)(void*);
    void* view = reinterpret_cast<FnGetView>(vtblOf(renderer)[0x50 / 4])(renderer);
    const Mat4* vm = view ? reinterpret_cast<FnGetMat>(vtblOf(view)[0x64 / 4])(view) : nullptr;

    bool shouldRun = !g_streamHasLast || nowQpc < g_lastStreamQpc || (nowQpc - g_lastStreamQpc) >= minIntervalTicks || !vm;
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
    g_lastStreamQpc = nowQpc;
    if (vm) {
        g_lastCamPos[0] = vm->m[12];
        g_lastCamPos[1] = vm->m[13];
        g_lastCamPos[2] = vm->m[14];
        g_lastCamFwd[0] = vm->m[8];
        g_lastCamFwd[1] = vm->m[9];
        g_lastCamFwd[2] = vm->m[10];
    }
    ++g_statStreamRun;
    if (g_logEnabled) {
        const int64_t t0 = qpcNow();
        g_origGeomStreamTick(renderer);
        const int64_t dt = qpcNow() - t0;
        g_ticksOrigGeomStream += dt;
        if (dt > g_maxTicksOrigGeomStream) g_maxTicksOrigGeomStream = dt;
    } else {
        g_origGeomStreamTick(renderer);
    }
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

struct TmplRotCacheEntry {
    void* tmpl = nullptr;
    uint32_t classId = 0;
    uint8_t isRotBundle = 0;
};
TmplRotCacheEntry g_interpRotCache[256]{};

inline const TmplRotCacheEntry& lookupInterpTmplRot(void* tmpl) {
    const uint32_t idx = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(tmpl)) >> 4) & 255u;
    TmplRotCacheEntry& slot = g_interpRotCache[idx];
    if (slot.tmpl != tmpl) {
        using FnGetUint  = uint32_t (__attribute__((thiscall)) *)(void*);
        using FnQueryImp = void* (__attribute__((thiscall)) *)(void*, uint32_t);
        void** tVt = vtblOf(tmpl);
        slot.tmpl = tmpl;
        slot.classId = reinterpret_cast<FnGetUint>(tVt[0x10 / 4])(tmpl);
        slot.isRotBundle = (reinterpret_cast<FnQueryImp>(tVt[0x4C / 4])(tmpl, g_cidRotBundleTemplate) != nullptr) ? 1u : 0u;
    }
    return slot;
}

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
    using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
    using FnGetMat = const Mat4& (__attribute__((thiscall)) *)(void*);
    using FnSetMat = void (__attribute__((thiscall)) *)(void*, const Mat4&);

    for (void* cur = obj; cur != nullptr; cur = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(cur) + 0x2C)) {
        const auto* cb = static_cast<const uint8_t*>(cur);
        void* const tmpl = *reinterpret_cast<void* const*>(cb + 0x14);
        uint32_t classId = 0;
        bool isRotBundle = false;
        if (tmpl) {
            const TmplRotCacheEntry& tc = lookupInterpTmplRot(tmpl);
            classId = tc.classId;
            isRotBundle = (tc.isRotBundle != 0u);
        }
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
                eligible = isRotBundle;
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

uint64_t g_statSkelExecCalls = 0;
uint64_t g_statSkelBones = 0;
uint64_t g_statSkelConstSkip = 0;
uint64_t g_statSkelNlerp = 0;
uint64_t g_statSkelFullSlerp = 0;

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
    if (frameCount <= 0) {
        out.frameA = 0;
        out.frameB = 0;
        out.frac = 0.0f;
        out.posScale = 1.0f;
        return;
    }
    const float norm = time * anim->invLength;
    int span = frameCount;
    int fa = -1;
    int fb = 0;
    float frac = 0.0f;

    if (!anim->looping) {
        span = frameCount - 1;
        if (norm >= 1.0f) {
            frac = 1.0f;
            fa = (frameCount > 1) ? (frameCount - 2) : 0;
            fb = frameCount - 1;
        } else if (norm <= 0.0f) {
            frac = 0.0f;
            fa = 0;
            fb = (frameCount > 1) ? 1 : 0;
        }
    }
    if (fa == -1) {
        float f = norm - static_cast<float>(fastFloorInt(norm));
        if (f >= 1.0f) f = 0.0f;
        const float scaled = f * static_cast<float>(span);
        fa = fastFloorInt(scaled);
        frac = scaled - static_cast<float>(fa);
        if (fa >= frameCount) fa = 0;
        fb = fa + 1;
        if (fb >= frameCount) fb = 0;
    }
    out.frameA = fa;
    out.frameB = fb;
    out.frac = frac;
    static constexpr float kInvPrecisionMask[32] = {
        1.0f,
        1.0f / 1.0f,
        1.0f / 3.0f,
        1.0f / 7.0f,
        1.0f / 15.0f,
        1.0f / 31.0f,
        1.0f / 63.0f,
        1.0f / 127.0f,
        1.0f / 255.0f,
        1.0f / 511.0f,
        1.0f / 1023.0f,
        1.0f / 2047.0f,
        1.0f / 4095.0f,
        1.0f / 8191.0f,
        1.0f / 16383.0f,
        1.0f / 32767.0f,
        1.0f / 65535.0f,
        1.0f / 131071.0f,
        1.0f / 262143.0f,
        1.0f / 524287.0f,
        1.0f / 1048575.0f,
        1.0f / 2097151.0f,
        1.0f / 4194303.0f,
        1.0f / 8388607.0f,
        1.0f / 16777215.0f,
        1.0f / 33554431.0f,
        1.0f / 67108863.0f,
        1.0f / 134217727.0f,
        1.0f / 268435455.0f,
        1.0f / 536870911.0f,
        1.0f / 1073741823.0f,
        1.0f / 2147483647.0f,
    };
    out.posScale = kInvPrecisionMask[anim->precisionBits & 31u];
}

inline int16_t decodeChannelSingle(const uint16_t* stream, int frame, int maxSamples = 0) {
    if (!stream || frame < 0) return 0;
    int f = frame;
    int blockStart = 0;
    const uint8_t* header = reinterpret_cast<const uint8_t*>(stream);
    int run = header[0] & 0x7F;
    uint8_t flags = header[0];
    while (f > run - 1) {
        if (run == 0 || header[1] == 0) return 0;
        f -= run;
        blockStart += header[1];
        if (maxSamples > 0 && blockStart >= maxSamples) return 0;
        header = reinterpret_cast<const uint8_t*>(stream + blockStart);
        flags = header[0];
        run = flags & 0x7F;
    }
    if (run == 0) return 0;
    const int sampleIdx = blockStart + 1 + ((flags & 0x80) ? 0 : f);
    if (maxSamples > 0 && sampleIdx >= maxSamples) return 0;
    return static_cast<int16_t>(stream[sampleIdx]);
}

// Single-pass dual-frame RLE decode; returns true if raw samples A and B are identical.
inline bool decodeChannelPair(const BoneDataRaw& bd, int ch, int frameA, int frameB,
                              int frameCount, float scale, float& outA, float& outB) {
    if (frameCount <= 0 || !bd.samples || frameA < 0 || frameB < 0 ||
        frameA >= frameCount || frameB >= frameCount) {
        outA = outB = 0.0f;
        return true;
    }
    const int startOff = ch ? static_cast<int>(bd.channelEnd[ch - 1]) : 0;
    const int maxSamples = (ch < 6) ? (static_cast<int>(bd.channelEnd[ch]) - startOff) : 0;
    if (ch < 6 && maxSamples <= 1) {
        outA = outB = 0.0f;
        return true;
    }
    const uint16_t* stream = bd.samples + startOff;
    if (frameB == frameA + 1) {
        int f = frameA;
        int blockStart = 0;
        const uint8_t* header = reinterpret_cast<const uint8_t*>(stream);
        int run = header[0] & 0x7F;
        uint8_t flags = header[0];
        while (f > run - 1) {
            if (run == 0 || header[1] == 0) {
                outA = outB = 0.0f;
                return true;
            }
            f -= run;
            blockStart += header[1];
            if (maxSamples > 0 && blockStart >= maxSamples) {
                outA = outB = 0.0f;
                return true;
            }
            header = reinterpret_cast<const uint8_t*>(stream + blockStart);
            flags = header[0];
            run = flags & 0x7F;
        }
        if (run == 0) {
            outA = outB = 0.0f;
            return true;
        }
        int16_t sA, sB;
        if (flags & 0x80) {
            if (maxSamples > 0 && blockStart + 1 >= maxSamples) {
                outA = outB = 0.0f;
                return true;
            }
            sA = static_cast<int16_t>(stream[blockStart + 1]);
            if (f + 1 < run) {
                outA = outB = scale * static_cast<float>(sA);
                return true;
            }
            const int nextStart = blockStart + header[1];
            if (header[1] == 0 || (maxSamples > 0 && nextStart + 1 >= maxSamples)) {
                sB = sA;
            } else {
                sB = static_cast<int16_t>(stream[nextStart + 1]);
            }
        } else {
            if (maxSamples > 0 && blockStart + 1 + f >= maxSamples) {
                outA = outB = 0.0f;
                return true;
            }
            sA = static_cast<int16_t>(stream[blockStart + 1 + f]);
            if (f + 1 < run) {
                if (maxSamples > 0 && blockStart + 2 + f >= maxSamples) {
                    sB = sA;
                } else {
                    sB = static_cast<int16_t>(stream[blockStart + 2 + f]);
                }
            } else {
                const int nextStart = blockStart + header[1];
                if (header[1] == 0 || (maxSamples > 0 && nextStart + 1 >= maxSamples)) {
                    sB = sA;
                } else {
                    sB = static_cast<int16_t>(stream[nextStart + 1]);
                }
            }
        }
        outA = scale * static_cast<float>(sA);
        outB = scale * static_cast<float>(sB);
        return sA == sB;
    }
    const int16_t sA = decodeChannelSingle(stream, frameA, maxSamples);
    const int16_t sB = (frameB == frameA) ? sA : decodeChannelSingle(stream, frameB, maxSamples);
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
    if (dot >= 0.98f) {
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
    const float normSq = q.y * q.y + q.x * q.x + q.z * q.z + q.w * q.w;
    if (normSq <= 1e-12f) {
        out.m[0] = 1.0f;  out.m[1] = 0.0f;  out.m[2] = 0.0f;  out.m[3] = 0.0f;
        out.m[4] = 0.0f;  out.m[5] = 1.0f;  out.m[6] = 0.0f;  out.m[7] = 0.0f;
        out.m[8] = 0.0f;  out.m[9] = 0.0f;  out.m[10] = 1.0f; out.m[11] = 0.0f;
        out.m[12] = 0.0f; out.m[13] = 0.0f; out.m[14] = 0.0f; out.m[15] = 1.0f;
        return;
    }
    const float s = 2.0f / normSq;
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

    const int frameCount = static_cast<int>(anim->frameCount);
    if (frameCount <= 0 || boneIndex < static_cast<int>(anim->minBoneId) ||
        boneIndex > static_cast<int>(anim->maxBoneId) ||
        !anim->boneIdToIndex || !anim->boneData ||
        anim->boneIdToIndex[boneIndex] == 0xFFFFu) {
        outRot = {0.0f, 0.0f, 0.0f, 1.0f};
        outPos = {0.0f, 0.0f, 0.0f};
        return;
    }

    const BoneDataRaw& bd = anim->boneData[anim->boneIdToIndex[boneIndex]];
    constexpr float kRotScale = 1.0f / 32767.0f;

    Quat qa, qb;
    const bool rxSame = decodeChannelPair(bd, 0, df.frameA, df.frameB, frameCount, kRotScale, qa.x, qb.x);
    const bool rySame = decodeChannelPair(bd, 1, df.frameA, df.frameB, frameCount, kRotScale, qa.y, qb.y);
    const bool rzSame = decodeChannelPair(bd, 2, df.frameA, df.frameB, frameCount, kRotScale, qa.z, qb.z);
    const bool rwSame = decodeChannelPair(bd, 3, df.frameA, df.frameB, frameCount, kRotScale, qa.w, qb.w);

    if (rxSame && rySame && rzSame && rwSame) {
        outRot = qa;
        ++g_statSkelConstSkip;
    } else {
        quatSlerpFast(outRot, qa, qb, df.frac);
    }

    Vec3 ta, tb;
    const bool txSame = decodeChannelPair(bd, 4, df.frameA, df.frameB, frameCount, df.posScale, ta.x, tb.x);
    const bool tySame = decodeChannelPair(bd, 5, df.frameA, df.frameB, frameCount, df.posScale, ta.y, tb.y);
    const bool tzSame = decodeChannelPair(bd, 6, df.frameA, df.frameB, frameCount, df.posScale, ta.z, tb.z);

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
    ++g_statSkelExecCalls;

    const int boneCount = skel->boneCount;
    const size_t pendingCount = (skel->pending.first && skel->pending.last > skel->pending.first)
        ? static_cast<size_t>(skel->pending.last - skel->pending.first)
        : 0u;

    if (boneCount <= 0 || pendingCount == 0u) {
        if (skel->pending.first) skel->pending.last = skel->pending.first;
        return;
    }

    BoneStagingSlot* const stagingBase = tl_boneStaging;
    const int clampedBones = (boneCount < kSkelMaxBones) ? boneCount : kSkelMaxBones;
    for (int i = 0; i < clampedBones; ++i) {
        stagingBase[i].count = 0;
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
            pushBoneStageIdx(stagingBase[boneIdx], w, sIdx);
        }
    }

    // Keep m_pendingStages capacity warm (like ELF) instead of freeing/reallocating every frame!
    skel->pending.last = skel->pending.first;

    SkeletonBoneRaw* bones = skel->bones;
    const float baseWeight = skel->baseWeight;

    for (int boneIndex = 0; boneIndex < clampedBones; ++boneIndex) {
        SkeletonBoneRaw& bone = bones[boneIndex];
        BoneStagingSlot& staging = stagingBase[boneIndex];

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
}

// ---------------------------------------------------------------------------
// 5. Wave 3B: Fast SSE2 SpriteParticleRenderer::prepare + flat LSD radix sort
// ---------------------------------------------------------------------------
// Retail 0x10171AB0 burns ~0.23 ms/f calling view->getViewMatrix() per particle,
// running x87 fmod/floor/_ftol2 on every particle, and sorting via a 4-pass
// intrusive linked-list bucket sort (8 random pointer dereferences per particle).

struct Plane3F {
    Vec3 normal;
    float d;
};

struct alignas(16) FrustumSseF {
    __m128 nx0, ny0, nz0, d0;
    __m128 anx0, any0, anz0;
    __m128 nx1, ny1, nz1, d1;
    __m128 anx1, any1, anz1;
};

inline FrustumSseF buildFrustumSseF(const Plane3F* p) {
    const __m128 absMask = _mm_castsi128_ps(_mm_set1_epi32(0x7FFFFFFF));
    FrustumSseF f;
    f.nx0 = _mm_set_ps(p[1].normal.x, p[0].normal.x, p[5].normal.x, p[4].normal.x);
    f.ny0 = _mm_set_ps(p[1].normal.y, p[0].normal.y, p[5].normal.y, p[4].normal.y);
    f.nz0 = _mm_set_ps(p[1].normal.z, p[0].normal.z, p[5].normal.z, p[4].normal.z);
    f.d0  = _mm_set_ps(p[1].d,        p[0].d,        p[5].d,        p[4].d);
    f.anx0 = _mm_and_ps(f.nx0, absMask);
    f.any0 = _mm_and_ps(f.ny0, absMask);
    f.anz0 = _mm_and_ps(f.nz0, absMask);
    f.nx1 = _mm_set_ps(p[3].normal.x, p[2].normal.x, p[3].normal.x, p[2].normal.x);
    f.ny1 = _mm_set_ps(p[3].normal.y, p[2].normal.y, p[3].normal.y, p[2].normal.y);
    f.nz1 = _mm_set_ps(p[3].normal.z, p[2].normal.z, p[3].normal.z, p[2].normal.z);
    f.d1  = _mm_set_ps(p[3].d,        p[2].d,        p[3].d,        p[2].d);
    f.anx1 = _mm_and_ps(f.nx1, absMask);
    f.any1 = _mm_and_ps(f.ny1, absMask);
    f.anz1 = _mm_and_ps(f.nz1, absMask);
    return f;
}

inline bool frustumInsideAabbSseF(const FrustumSseF& f, float cx, float cy, float cz,
                                  float hx, float hy, float hz) {
    const __m128 px = _mm_set1_ps(cx);
    const __m128 py = _mm_set1_ps(cy);
    const __m128 pz = _mm_set1_ps(cz);
    const __m128 ex = _mm_set1_ps(hx);
    const __m128 ey = _mm_set1_ps(hy);
    const __m128 ez = _mm_set1_ps(hz);
    const __m128 d0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx0, px), _mm_mul_ps(f.ny0, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz0, pz), f.d0));
    const __m128 r0 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.anx0, ex), _mm_mul_ps(f.any0, ey)),
                                 _mm_mul_ps(f.anz0, ez));
    if (_mm_movemask_ps(_mm_cmpnle_ps(d0, r0)) != 0) return false;
    const __m128 d1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.nx1, px), _mm_mul_ps(f.ny1, py)),
                                 _mm_add_ps(_mm_mul_ps(f.nz1, pz), f.d1));
    const __m128 r1 = _mm_add_ps(_mm_add_ps(_mm_mul_ps(f.anx1, ex), _mm_mul_ps(f.any1, ey)),
                                 _mm_mul_ps(f.anz1, ez));
    return _mm_movemask_ps(_mm_cmpnle_ps(d1, r1)) == 0;
}

struct ParticleSortItem {
    uint32_t key;
    uint8_t* ptr;
};

using FnMat4FullInvertF  = void (__fastcall *)(const Mat4*, Mat4*);
using FnMat4MultF        = void (__attribute__((thiscall)) *)(Mat4*, const Mat4*, const Mat4*);
using FnRendSafeAcos     = float (__stdcall *)(float);
using FnEmitVecInsert    = void (__attribute__((thiscall)) *)(VC71Vector<void*>*, void**, uint32_t, void**);
using FnSpritePrepareEmit = void (__attribute__((thiscall)) *)(void*, void*, void*, void*);
using FnSpritePrep        = void (__attribute__((thiscall)) *)(void*, void*, VC71Vector<void*>*, float, uint32_t);

FnSpritePrep g_origSpritePrep = nullptr;
void** g_rendBaseGlobalPtr = nullptr;
const uint32_t* g_spriteScalarPtr = nullptr;
FnMat4FullInvertF g_fnSpriteMat4Invert = nullptr;
FnMat4MultF g_fnSpriteMat4Mult = nullptr;
FnRendSafeAcos g_fnRendSafeAcos = nullptr;
FnEmitVecInsert g_fnSpriteEmitInsert = nullptr;
void* g_fnSpritePrepareEmitAddr = nullptr;

std::vector<ParticleSortItem> g_partSortA;
std::vector<ParticleSortItem> g_partSortB;

uint64_t g_statSpritePrepCalls = 0;
uint64_t g_statSpriteEmittersVis = 0;
uint64_t g_statSpriteParticles = 0;
int64_t g_ticksSpritePrep = 0;

void fastSpriteRadixSort(uint8_t** arr, uint32_t n) {
    if (n <= 1u) return;
    if (n <= 48u) {
        for (uint32_t i = 1u; i < n; ++i) {
            uint8_t* p = arr[i];
            const uint32_t k = *reinterpret_cast<const uint32_t*>(p + 0x14);
            uint32_t j = i;
            while (j > 0u && *reinterpret_cast<const uint32_t*>(arr[j - 1u] + 0x14) > k) {
                arr[j] = arr[j - 1u];
                --j;
            }
            arr[j] = p;
        }
        return;
    }
    if (g_partSortA.size() < n) {
        g_partSortA.resize(n);
        g_partSortB.resize(n);
    }
    ParticleSortItem* src = g_partSortA.data();
    ParticleSortItem* dst = g_partSortB.data();

    uint32_t hist[4][256] = {};
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t* p = arr[i];
        const uint32_t k = *reinterpret_cast<const uint32_t*>(p + 0x14);
        src[i].key = k;
        src[i].ptr = p;
        ++hist[0][k & 0xFFu];
        ++hist[1][(k >> 8) & 0xFFu];
        ++hist[2][(k >> 16) & 0xFFu];
        ++hist[3][(k >> 24) & 0xFFu];
    }

    for (int pass = 0; pass < 4; ++pass) {
        uint32_t* h = hist[pass];
        const uint32_t firstByte = (src[0].key >> (pass * 8)) & 0xFFu;
        if (h[firstByte] == n) continue;
        uint32_t sum = 0;
        for (int b = 0; b < 256; ++b) {
            const uint32_t c = h[b];
            h[b] = sum;
            sum += c;
        }
        const int shift = pass * 8;
        for (uint32_t i = 0; i < n; ++i) {
            const uint32_t b = (src[i].key >> shift) & 0xFFu;
            dst[h[b]++] = src[i];
        }
        std::swap(src, dst);
    }

    for (uint32_t i = 0; i < n; ++i) {
        arr[i] = src[i].ptr;
    }
}

void fastPrepareSpriteEmitter(uint8_t* self, uint8_t* emit, uint8_t* tmpl,
                              const Vec3& camPos, float nearPlane, const uint8_t* psm) {
    const uint32_t count = *reinterpret_cast<const uint32_t*>(emit + 0x28);
    if (*reinterpret_cast<int32_t*>(tmpl + 0x08) == -1) {
        uint32_t nextId = *reinterpret_cast<uint32_t*>(self + 0x1D70);
        *reinterpret_cast<uint32_t*>(tmpl + 0x08) = nextId;
        *reinterpret_cast<uint32_t*>(self + 0x1D70) = nextId + 1u;
    }

    const uint32_t lodBucket = *reinterpret_cast<const uint32_t*>(tmpl + 0x64);
    const float fadeStart    = *reinterpret_cast<const float*>(psm + lodBucket * 4u + 0x8BEC);
    const float fadeInvRange = *reinterpret_cast<const float*>(psm + lodBucket * 4u + 0x8BE0);
    const float minAlpha     = *reinterpret_cast<const float*>(tmpl + 0x9C);
    const uint16_t tmplId    = *reinterpret_cast<const uint16_t*>(tmpl + 0x04);
    const uint8_t camFade    = tmpl[0x29C];
    const float camFadeDist  = *reinterpret_cast<const float*>(tmpl + 0x288);
    const float camFadeInv   = *reinterpret_cast<const float*>(tmpl + 0x28C);
    const float camFadeAge0  = *reinterpret_cast<const float*>(tmpl + 0x290);
    const float camFadeAgeInv = *reinterpret_cast<const float*>(tmpl + 0x294);
    const float camFadeMinA  = *reinterpret_cast<const float*>(tmpl + 0x298);

    const float zx = *reinterpret_cast<const float*>(self + 0x1C40);
    const float zy = *reinterpret_cast<const float*>(self + 0x1C44);
    const float zz = *reinterpret_cast<const float*>(self + 0x1C48);
    const float zw = *reinterpret_cast<const float*>(self + 0x1C4C);
    const float frameDt = *reinterpret_cast<const float*>(self + 0x1C3C);
    const uint32_t* sinCosTable = reinterpret_cast<const uint32_t*>(self + 0x1E14);

    const float cFC  = *reinterpret_cast<const float*>(tmpl + 0xFC);
    const float c100 = *reinterpret_cast<const float*>(tmpl + 0x100);
    const float c104 = *reinterpret_cast<const float*>(tmpl + 0x104);
    const float c108 = *reinterpret_cast<const float*>(tmpl + 0x108);
    const uint8_t alignedToVel = tmpl[0x21C];
    const uint8_t hasUvAnim = tmpl[0xD4];
    const uint32_t numUvFrames = hasUvAnim ? *reinterpret_cast<const uint32_t*>(tmpl + 0xE0) : 0u;
    const float uvSpeed = hasUvAnim ? *reinterpret_cast<const float*>(tmpl + 0xD0) : 0.0f;
    const uint32_t uvCols = hasUvAnim ? *reinterpret_cast<const uint32_t*>(tmpl + 0xE4) : 1u;
    const float uvInvCols = hasUvAnim ? *reinterpret_cast<const float*>(tmpl + 0xE8) : 0.0f;
    const float uvBaseU = hasUvAnim ? (static_cast<float>(*reinterpret_cast<const int16_t*>(tmpl + 0x21E)) * 3.0518509447574615e-05f) : 0.0f;
    const float uvBaseV = hasUvAnim ? (static_cast<float>(*reinterpret_cast<const int16_t*>(tmpl + 0x220)) * 3.0518509447574615e-05f) : 0.0f;
    const float uvStepU = hasUvAnim ? *reinterpret_cast<const float*>(tmpl + 0x13C) : 0.0f;
    const float uvStepV = hasUvAnim ? *reinterpret_cast<const float*>(tmpl + 0x140) : 0.0f;

    const Mat4* vp = reinterpret_cast<const Mat4*>(self + 0x1C98);
    uint8_t** particles = *reinterpret_cast<uint8_t***>(emit + 0x24);
    uint8_t** outArr = *reinterpret_cast<uint8_t***>(self + 0x18);
    uint32_t outCount = *reinterpret_cast<uint32_t*>(self + 0x1C38);

    constexpr float kTwoPi = 6.2831854820251465f;
    constexpr float kInvTwoPi = 1.0f / kTwoPi;
    constexpr float kRadToLut = 651.8986206054688f;

    for (uint32_t i = 0; i < count; ++i) {
        if (i + 4u < count) {
            __builtin_prefetch(particles[i + 4u], 0, 1);
        }
        uint8_t* p = particles[i];
        *reinterpret_cast<uint16_t*>(p + 0x04) = tmplId;

        const float px = *reinterpret_cast<const float*>(p + 0x18);
        const float py = *reinterpret_cast<const float*>(p + 0x1C);
        const float pz = *reinterpret_cast<const float*>(p + 0x20);
        float z = py * zy + pz * zz + px * zx + zw;
        if (!(z > nearPlane)) continue;

        float alpha = *reinterpret_cast<const float*>(p + 0x58);
        if (z > fadeStart) {
            float t = (z - fadeStart) * fadeInvRange;
            if (t > 1.0f) t = 1.0f;
            const float s = 1.0f - t;
            alpha = s * s * alpha;
        }
        *reinterpret_cast<float*>(p + 0x2C) = alpha;
        if (!(alpha > minAlpha)) continue;

        z -= nearPlane;
        if (camFade && z < camFadeDist) {
            const float age = *reinterpret_cast<const float*>(p + 0x24);
            if (age > camFadeAge0) {
                float af = (age - camFadeAge0) * camFadeAgeInv;
                float ageFactor = (af > 1.0f) ? 0.0f : (1.0f - af);
                float df = (camFadeDist - z) * camFadeInv;
                float newAlpha = (df > 1.0f) ? ageFactor : (df * ageFactor + (1.0f - df));
                *reinterpret_cast<float*>(p + 0x2C) = newAlpha;
                if (!(newAlpha > camFadeMinA)) continue;
            }
        }

        const float dx = camPos.x - px;
        const float dy = camPos.y - py;
        const float dz = camPos.z - pz;
        *reinterpret_cast<float*>(p + 0x14) = dx * dx + dy * dy + dz * dz;

        uint32_t pFlags = *reinterpret_cast<uint32_t*>(p + 0x54);
        if ((pFlags & 0x80u) != 0u) {
            pFlags &= ~0x80u;
            *reinterpret_cast<uint32_t*>(p + 0x54) = pFlags;

            const float age = *reinterpret_cast<const float*>(p + 0x24);
            float poly = ((cFC * age + c100) * age + c104) * age + c108;
            if (poly < 0.0f) poly = 0.0f;
            else if (poly > 1.0f) poly = 1.0f;
            const float effDt = poly * frameDt;

            float rot = *reinterpret_cast<float*>(p + 0x80);
            if (!alignedToVel) {
                rot += effDt * (*reinterpret_cast<const float*>(p + 0x7C));
                // Branchless fmod(rot, 2*pi) preserving IEEE sign of rot
                if (rot >= kTwoPi || rot <= -kTwoPi) {
                    const float q = static_cast<float>(_mm_cvttss_si32(_mm_set_ss(rot * kInvTwoPi)));
                    rot -= q * kTwoPi;
                }
            } else {
                const float vx = *reinterpret_cast<const float*>(p + 0x60) * 0.0010000000474974513f;
                const float vy = *reinterpret_cast<const float*>(p + 0x64) * 0.0010000000474974513f;
                const float vz = *reinterpret_cast<const float*>(p + 0x68) * 0.0010000000474974513f;
                const float qx = px - vx, qy = py - vy, qz = pz - vz;

                const float w0 = pz * vp->m[10] + py * vp->m[6] + px * vp->m[2] + vp->m[14];
                const float y0 = pz * vp->m[9]  + py * vp->m[5] + px * vp->m[1] + vp->m[13];
                const float x0 = pz * vp->m[8]  + py * vp->m[4] + px * vp->m[0] + vp->m[12];

                const float w1 = qz * vp->m[10] + qy * vp->m[6] + qx * vp->m[2] + vp->m[14];
                const float y1 = qz * vp->m[9]  + qy * vp->m[5] + qx * vp->m[1] + vp->m[13];
                const float x1 = qz * vp->m[8]  + qy * vp->m[4] + qx * vp->m[0] + vp->m[12];

                constexpr float kEps = 2.384185791015625e-07f;
                float sx0 = 0.0f, sy0 = 0.0f, sx1 = 0.0f, sy1 = 0.0f;
                if (std::fabs(w0) > kEps) { const float iw = 1.0f / w0; sx0 = x0 * iw; sy0 = y0 * iw; }
                if (std::fabs(w1) > kEps) { const float iw = 1.0f / w1; sx1 = x1 * iw; sy1 = y1 * iw; }
                const float ddx = sx0 - sx1;
                const float ddy = sy0 - sy1;
                const float len = std::sqrt(ddx * ddx + ddy * ddy);
                if (len > kEps && g_fnRendSafeAcos) {
                    const float ang = g_fnRendSafeAcos(ddy / len);
                    rot = (ddx <= 0.0f) ? (kTwoPi - ang) : ang;
                } else {
                    rot = 0.0f;
                }
            }
            *reinterpret_cast<float*>(p + 0x80) = rot;

            const int32_t lutIdx = _mm_cvtss_si32(_mm_set_ss(rot * kRadToLut)) & 0xFFF;
            *reinterpret_cast<uint32_t*>(p + 0x88) = static_cast<uint32_t>(lutIdx);
            *reinterpret_cast<uint32_t*>(p + 0x3C) = sinCosTable[lutIdx];

            if (numUvFrames > 0u) {
                const float frameF = *reinterpret_cast<float*>(p + 0x78) + effDt * uvSpeed;
                *reinterpret_cast<float*>(p + 0x78) = frameF;
                const int32_t frameI = fastFloorInt(frameF);
                *reinterpret_cast<float*>(p + 0x30) = frameF - static_cast<float>(frameI);
                const uint32_t curFrame = static_cast<uint32_t>(frameI) % numUvFrames;
                if (curFrame != (pFlags & 0xFu)) {
                    *reinterpret_cast<uint32_t*>(p + 0x54) = (pFlags & ~0xFu) | (curFrame & 0xFu);
                    const uint32_t nextFrame = (curFrame + 1u) % numUvFrames;
                    const uint32_t col0 = curFrame % uvCols;
                    const uint32_t row0 = curFrame - col0;
                    const uint32_t col1 = nextFrame % uvCols;
                    const uint32_t row1 = nextFrame - col1;
                    *reinterpret_cast<int16_t*>(p + 0x40) = static_cast<int16_t>(
                        static_cast<int32_t>((uvBaseU + static_cast<float>(col0) * uvStepU) * 32767.0f));
                    *reinterpret_cast<int16_t*>(p + 0x42) = static_cast<int16_t>(
                        static_cast<int32_t>((uvBaseV + static_cast<float>(row0) * uvInvCols * uvStepV) * 32767.0f));
                    *reinterpret_cast<int16_t*>(p + 0x44) = static_cast<int16_t>(
                        static_cast<int32_t>((uvBaseU + static_cast<float>(col1) * uvStepU) * 32767.0f));
                    *reinterpret_cast<int16_t*>(p + 0x46) = static_cast<int16_t>(
                        static_cast<int32_t>((uvBaseV + static_cast<float>(row1) * uvInvCols * uvStepV) * 32767.0f));
                }
            }
        }

        outArr[outCount++] = p;
    }

    *reinterpret_cast<uint32_t*>(self + 0x1C38) = outCount;

    auto* visVec = reinterpret_cast<VC71Vector<void*>*>(self + 0x08);
    if (visVec->first && visVec->last < visVec->end) {
        *visVec->last++ = emit;
    } else if (g_fnSpriteEmitInsert) {
        void* val = emit;
        g_fnSpriteEmitInsert(visVec, visVec->last, 1u, &val);
    }
}

void __attribute__((thiscall)) hookSpriteParticlePrep(
    void* rawSelf, void* view, VC71Vector<void*>* emitList, float frameDt, uint32_t flag1P) {
    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    ++g_statSpritePrepCalls;

    if (!view) {
        if (g_origSpritePrep) {
            g_origSpritePrep(rawSelf, view, emitList, frameDt, flag1P);
        }
        if (g_logEnabled) g_ticksSpritePrep += (qpcNow() - t0);
        return;
    }

    auto* self = static_cast<uint8_t*>(rawSelf);
    const uint32_t nEmit = (emitList && emitList->first)
        ? static_cast<uint32_t>(emitList->last - emitList->first)
        : 0u;

    *reinterpret_cast<uint32_t*>(self + 0x1D7C) = 0;
    self[0x1D6C] = 0;
    auto* visVec = reinterpret_cast<VC71Vector<void*>*>(self + 0x08);
    visVec->last = visVec->first;
    *reinterpret_cast<uint32_t*>(self + 0x1820) = 0;
    *reinterpret_cast<uint32_t*>(self + 0x1824) = 0;
    *reinterpret_cast<uint32_t*>(self + 0x1828) = 0;

    if (nEmit == 0u || self[0x1D9C] == 0) {
        if (g_logEnabled) g_ticksSpritePrep += (qpcNow() - t0);
        return;
    }

    using FnGetMat4 = const Mat4* (__attribute__((thiscall)) *)(void*);
    using FnGetPtr  = const void* (__attribute__((thiscall)) *)(void*);
    using FnGetFlt  = float (__attribute__((thiscall)) *)(void*);
    using FnGetU32  = uint32_t (__attribute__((thiscall)) *)(void*);
    using FnGetType = uint32_t (__attribute__((thiscall)) *)(void*);

    const auto* frustumPlanes = static_cast<const Plane3F*>(
        reinterpret_cast<FnGetPtr>(vtblOf(view)[0x74 / 4])(view));
    if (!frustumPlanes) {
        if (g_origSpritePrep) {
            g_origSpritePrep(rawSelf, view, emitList, frameDt, flag1P);
        }
        if (g_logEnabled) g_ticksSpritePrep += (qpcNow() - t0);
        return;
    }

    *reinterpret_cast<float*>(self + 0x1C3C) = frameDt;

    const Mat4* viewMat  = reinterpret_cast<FnGetMat4>(vtblOf(view)[0x68 / 4])(view);
    const Mat4* worldMat = reinterpret_cast<FnGetMat4>(vtblOf(view)[0x64 / 4])(view);
    const Mat4* projMat  = reinterpret_cast<FnGetMat4>(vtblOf(view)[0x6C / 4])(view);

    std::memcpy(self + 0x1C58, viewMat, sizeof(Mat4));
    Mat4 invWorld{};
    g_fnSpriteMat4Invert(worldMat, &invWorld);
    g_fnSpriteMat4Mult(reinterpret_cast<Mat4*>(self + 0x1C98), &invWorld, projMat);

    *reinterpret_cast<uint32_t*>(self + 0x1D18) = g_spriteScalarPtr ? *g_spriteScalarPtr : 0u;
    *reinterpret_cast<float*>(self + 0x1D1C) = 255.0f;
    *reinterpret_cast<uint32_t*>(self + 0x1D20) = 0;
    *reinterpret_cast<uint32_t*>(self + 0x1D24) = 0;

    *reinterpret_cast<float*>(self + 0x1C40) = viewMat->m[2];
    *reinterpret_cast<float*>(self + 0x1C44) = viewMat->m[6];
    *reinterpret_cast<float*>(self + 0x1C48) = viewMat->m[10];
    *reinterpret_cast<float*>(self + 0x1C4C) = viewMat->m[14];

    const FrustumSseF frustumSse = buildFrustumSseF(frustumPlanes);
    const float nearPlane = reinterpret_cast<FnGetFlt>(vtblOf(view)[0x34 / 4])(view);
    const Vec3 camPos{worldMat->m[12], worldMat->m[13], worldMat->m[14]};
    const uint8_t* psm = g_psmGlobalPtr ? static_cast<const uint8_t*>(*g_psmGlobalPtr) : nullptr;
    void* rendBase = g_rendBaseGlobalPtr ? *g_rendBaseGlobalPtr : nullptr;
    const uint32_t frameOrd = rendBase
        ? reinterpret_cast<FnGetU32>(vtblOf(rendBase)[0x54 / 4])(rendBase)
        : 0u;

    const bool wantFlag = ((flag1P & 0xFFu) != 0u);
    void** emits = emitList->first;

    for (uint32_t i = 0; i < nEmit; ++i) {
        if (i + 4u < nEmit) {
            __builtin_prefetch(emits[i + 4u], 0, 1);
        }
        auto* emit = static_cast<uint8_t*>(emits[i]);
        if (reinterpret_cast<FnGetType>(vtblOf(emit)[0x04 / 4])(emit) != 0u) continue;
        if ((emit[0x08] != 0u) != wantFlag) continue;

        const uint32_t pCount = *reinterpret_cast<const uint32_t*>(emit + 0x28);
        if (emit[0x14C] == 0u && pCount == 0u) continue;

        const float minX = *reinterpret_cast<const float*>(emit + 0xFC);
        const float minY = *reinterpret_cast<const float*>(emit + 0x100);
        const float minZ = *reinterpret_cast<const float*>(emit + 0x104);
        const float maxX = *reinterpret_cast<const float*>(emit + 0x108);
        const float maxY = *reinterpret_cast<const float*>(emit + 0x10C);
        const float maxZ = *reinterpret_cast<const float*>(emit + 0x110);
        const float cx = (minX + maxX) * 0.5f;
        const float cy = (minY + maxY) * 0.5f;
        const float cz = (minZ + maxZ) * 0.5f;
        const float hx = (maxX - minX) * 0.5f;
        const float hy = (maxY - minY) * 0.5f;
        const float hz = (maxZ - minZ) * 0.5f;
        if (!frustumInsideAabbSseF(frustumSse, cx, cy, cz, hx, hy, hz)) continue;

        uint8_t* owner = *reinterpret_cast<uint8_t**>(emit + 0x10);
        if (owner) {
            while (true) {
                uint8_t* parent = *reinterpret_cast<uint8_t**>(owner + 0x28);
                if (!parent) break;
                owner = parent;
            }
            if ((owner[0x04] & 1u) != 0u) continue;
        }

        *reinterpret_cast<uint32_t*>(emit + 0x124) = frameOrd;
        emit[0x128] = 1u;
        if (pCount == 0u) continue;

        ++g_statSpriteEmittersVis;
        uint8_t* tmpl = *reinterpret_cast<uint8_t**>(emit + 0x2C);
        void* prepFn = *reinterpret_cast<void**>(tmpl + 0x2A0);
        if (prepFn == g_fnSpritePrepareEmitAddr && psm) {
            fastPrepareSpriteEmitter(self, emit, tmpl, camPos, nearPlane, psm);
        } else {
            reinterpret_cast<FnSpritePrepareEmit>(prepFn)(self, view, emit, tmpl);
        }
    }

    const uint32_t nPart = *reinterpret_cast<uint32_t*>(self + 0x1C38);
    if (nPart > 0u) {
        g_statSpriteParticles += nPart;
        fastSpriteRadixSort(*reinterpret_cast<uint8_t***>(self + 0x18), nPart);
        *reinterpret_cast<uint32_t*>(self + 0x04) = nPart - 1u;
    }

    if (g_logEnabled) g_ticksSpritePrep += (qpcNow() - t0);
}

// ---------------------------------------------------------------------------
// 6. Wave 3C: Distance & visibility-adaptive Soldier::updateAnimationSystems
// ---------------------------------------------------------------------------
// ObjectMgr::frameUpdates spends ~0.25 ms/f running Soldier::updateAnimationSystems
// at full framerate (140+ Hz) on all ~103 soldiers across the map, including ~80
// off-screen / distant remote soldiers whose .baf animations are authored at 24 FPS.
// Gameplay cooldown timers in Soldier::handleFrameUpdate (0x005A65BB+) remain untouched.

using FnSoldierUpdAnim = void (__attribute__((thiscall)) *)(void*, float);
FnSoldierUpdAnim g_origSoldierUpdAnim = nullptr;
void** g_exePlayerMgrPtr = nullptr;

struct SoldierFrameAnimSlot {
    void* soldier = nullptr;
    uint32_t lastFrame = 0;
    uint32_t seenFrame = 0;
    float accumDt = 0.0f;
};
constexpr uint32_t kSoldierFrameAnimSets = 256u;
constexpr uint32_t kSoldierFrameAnimWays = 4u;
SoldierFrameAnimSlot g_soldierFrameAnimCache[kSoldierFrameAnimSets * kSoldierFrameAnimWays];

uint32_t g_soldFrameAnimCachedVisFrame = 0xFFFFFFFFu;
void* g_soldFrameAnimLocalSoldier = nullptr;
float g_soldFrameAnimCamX = 0.0f;
float g_soldFrameAnimCamY = 0.0f;
float g_soldFrameAnimCamZ = 0.0f;

uint64_t g_statSoldAnimRun = 0;
uint64_t g_statSoldAnimSkip = 0;
uint64_t g_statSoldAnimRagSkip = 0;

inline SoldierFrameAnimSlot& lookupSoldierFrameAnimSlot(void* obj, uint32_t frame) {
    const uint32_t setIdx = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(obj) * 2654435761u) >> 24) & (kSoldierFrameAnimSets - 1u);
    SoldierFrameAnimSlot* base = &g_soldierFrameAnimCache[setIdx * kSoldierFrameAnimWays];
    uint32_t victim = 0u;
    uint32_t oldestAge = 0u;
    for (uint32_t w = 0u; w < kSoldierFrameAnimWays; ++w) {
        if (base[w].soldier == obj) return base[w];
        if (base[w].soldier == nullptr) {
            victim = w;
            oldestAge = 0xFFFFFFFFu;
        } else if (oldestAge != 0xFFFFFFFFu) {
            const uint32_t age = frame - base[w].seenFrame;
            if (age >= oldestAge) {
                oldestAge = age;
                victim = w;
            }
        }
    }
    return base[victim];
}

void __attribute__((thiscall)) hookSoldierUpdateAnimSystems(void* soldier, float dt) {
    const auto* sb = static_cast<const uint8_t*>(soldier);
    // Dead ragdoll: retail updateAnimationSystems starts with `if (m_ragDoll) return;`.
    if (*reinterpret_cast<void* const*>(sb + 0x254) != nullptr) {
        ++g_statSoldAnimRagSkip;
        return;
    }

    // Never throttle 1P mode (characterMode != 1).
    if (*reinterpret_cast<const uint32_t*>(sb + 0x2B8) != 1u) {
        ++g_statSoldAnimRun;
        g_origSoldierUpdAnim(soldier, dt);
        return;
    }

    float camX = 0.0f, camY = 0.0f, camZ = 0.0f;
    uint32_t visFrame = 0u;
    objectDrawerGetLastCamera(camX, camY, camZ, visFrame);
    if (visFrame == 0u) {
        ++g_statSoldAnimRun;
        g_origSoldierUpdAnim(soldier, dt);
        return;
    }

    if (visFrame != g_soldFrameAnimCachedVisFrame) {
        g_soldFrameAnimCachedVisFrame = visFrame;
        g_soldFrameAnimCamX = camX;
        g_soldFrameAnimCamY = camY;
        g_soldFrameAnimCamZ = camZ;
        void* localObj = nullptr;
        void* pm = g_exePlayerMgrPtr ? *g_exePlayerMgrPtr : nullptr;
        if (pm) {
            using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
            void* lp = reinterpret_cast<FnGetPtr>(vtblOf(pm)[0x30 / 4])(pm);
            if (lp) {
                localObj = reinterpret_cast<FnGetPtr>(vtblOf(lp)[0x44 / 4])(lp);
            }
        }
        g_soldFrameAnimLocalSoldier = localObj;
    }

    // Never throttle the local player's own soldier.
    if (soldier == g_soldFrameAnimLocalSoldier) {
        ++g_statSoldAnimRun;
        g_origSoldierUpdAnim(soldier, dt);
        return;
    }

    // Read world position without triggering dirty-flag work if clean.
    const uint32_t flags = *reinterpret_cast<const uint32_t*>(sb + 0x04);
    float sx, sy, sz;
    if ((flags & 0x00080000u) == 0u) {
        sx = *reinterpret_cast<const float*>(sb + 0xB8);
        sy = *reinterpret_cast<const float*>(sb + 0xBC);
        sz = *reinterpret_cast<const float*>(sb + 0xC0);
    } else {
        using FnGetPos = const Vec3& (__attribute__((thiscall)) *)(void*);
        const Vec3& p = reinterpret_cast<FnGetPos>(vtblOf(soldier)[0x68 / 4])(soldier);
        sx = p.x; sy = p.y; sz = p.z;
    }

    const float dx = sx - g_soldFrameAnimCamX;
    const float dy = sy - g_soldFrameAnimCamY;
    const float dz = sz - g_soldFrameAnimCamZ;
    const float distSq = dx * dx + dy * dy + dz * dz;

    const bool vis = objectDrawerWasSoldierVisibleRecently(soldier);
    uint32_t stride;
    if (vis) {
        if (distSq < (45.0f * 45.0f)) stride = 1u;
        else if (distSq < (90.0f * 90.0f)) stride = 2u;
        else if (distSq < (150.0f * 150.0f)) stride = 3u;
        else stride = 4u;
    } else {
        stride = (distSq < (25.0f * 25.0f)) ? 2u : 6u;
    }

    if (stride <= 1u) {
        SoldierFrameAnimSlot& slot = lookupSoldierFrameAnimSlot(soldier, visFrame);
        float effDt = dt;
        if (slot.soldier == soldier && slot.accumDt > 0.0f) {
            effDt += slot.accumDt;
            slot.accumDt = 0.0f;
        }
        if (effDt < 0.0f) effDt = 0.0f;
        if (effDt > 0.5f) effDt = 0.5f;
        slot.soldier = soldier;
        slot.lastFrame = visFrame;
        slot.seenFrame = visFrame;
        ++g_statSoldAnimRun;
        g_origSoldierUpdAnim(soldier, effDt);
        return;
    }

    SoldierFrameAnimSlot& slot = lookupSoldierFrameAnimSlot(soldier, visFrame);
    slot.seenFrame = visFrame;
    if (slot.soldier != soldier || visFrame < slot.lastFrame) {
        slot.soldier = soldier;
        slot.lastFrame = visFrame;
        slot.accumDt = 0.0f;
        ++g_statSoldAnimRun;
        g_origSoldierUpdAnim(soldier, dt);
        return;
    }

    const uint32_t age = visFrame - slot.lastFrame;
    const uint32_t phase = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(soldier) >> 6) % stride);
    if (age >= stride || (age >= stride - 1u && (visFrame % stride) == phase)) {
        float effDt = slot.accumDt + dt;
        if (effDt < 0.0f) effDt = 0.0f;
        if (effDt > 0.5f) effDt = 0.5f;
        slot.lastFrame = visFrame;
        slot.accumDt = 0.0f;
        ++g_statSoldAnimRun;
        g_origSoldierUpdAnim(soldier, effDt);
    } else {
        slot.accumDt += dt;
        ++g_statSoldAnimSkip;
    }
}

// ---------------------------------------------------------------------------
// 7. Wave 4A: Zero-alloc RagDollTemplate::updateInstances + distance throttle
// ---------------------------------------------------------------------------
// Retail 0x007EB560 allocates a std::map<float, RagDoll*> on the heap every
// frame, runs 2x sqrtf per ragdoll, and updates all ~30 client cosmetic corpses
// (including off-screen/distant sleeping & settling bodies) at full rate.

struct VC71RagNode {
    VC71RagNode* left;    // +0x00
    VC71RagNode* parent;  // +0x04
    VC71RagNode* right;   // +0x08
    uint8_t* rag;         // +0x0C
    uint8_t val;          // +0x10
    uint8_t pad11[3];     // +0x11
    uint8_t color;        // +0x14
    uint8_t isNil;        // +0x15
    uint8_t pad16[2];     // +0x16
};
static_assert(offsetof(VC71RagNode, rag) == 0x0C, "VC71RagNode::rag offset");
static_assert(offsetof(VC71RagNode, isNil) == 0x15, "VC71RagNode::isNil offset");

struct RagSortEntry {
    float key;
    float distSq;
    float dotRaw;
    uint8_t* rag;
};

struct RagThrottleSlot {
    uint8_t* rag = nullptr;
    uint32_t lastFrame = 0;
    uint32_t seenFrame = 0;
    float accumDt = 0.0f;
};
constexpr uint32_t kRagThrottleSets = 256u;
constexpr uint32_t kRagThrottleWays = 4u;
RagThrottleSlot g_ragThrottleCache[kRagThrottleSets * kRagThrottleWays];

inline RagThrottleSlot& lookupRagThrottleSlot(uint8_t* rag, uint32_t frame) {
    const uint32_t setIdx = ((static_cast<uint32_t>(reinterpret_cast<uintptr_t>(rag) >> 4) * 2654435761u) >> 24) & (kRagThrottleSets - 1u);
    RagThrottleSlot* base = &g_ragThrottleCache[setIdx * kRagThrottleWays];
    uint32_t victim = 0u;
    uint32_t oldestAge = 0u;
    for (uint32_t w = 0u; w < kRagThrottleWays; ++w) {
        if (base[w].rag == rag) return base[w];
        if (base[w].rag == nullptr) {
            victim = w;
            oldestAge = 0xFFFFFFFFu;
        } else if (oldestAge != 0xFFFFFFFFu) {
            const uint32_t age = frame - base[w].seenFrame;
            if (age >= oldestAge) {
                oldestAge = age;
                victim = w;
            }
        }
    }
    return base[victim];
}

using FnRagDollUpdate    = const Vec3& (__attribute__((thiscall)) *)(void*, float);
using FnRagDollApplySkel = void (__attribute__((thiscall)) *)(void*);

FnRagDollUpdate    g_fnRagDollUpdate = nullptr;
FnRagDollApplySkel g_fnRagDollApplySkel = nullptr;
float**            g_ragClientMaxMsPtr = nullptr;
float**            g_ragDtPtr = nullptr;
std::vector<RagSortEntry> g_ragSortBuf;
uint32_t g_ragFrameCounter = 0;

uint64_t g_statRagCalls = 0;
uint64_t g_statRagRunAwake = 0;
uint64_t g_statRagRunSleep = 0;
uint64_t g_statRagSkipAwake = 0;
uint64_t g_statRagSkipSleep = 0;

void __attribute__((thiscall)) hookRagDollUpdateInstances(void* self, uint32_t sortFromViewerRaw,
                                                          const Vec3* viewerPos, const Vec3* viewerDir,
                                                          float dt) {
    if (!self || !g_fnRagDollUpdate) return;
    ++g_statRagCalls;
    const uint32_t frame = ++g_ragFrameCounter;
    const bool sortFromViewer = (sortFromViewerRaw & 0xFFu) != 0;

    auto* tmplBytes = static_cast<uint8_t*>(self);
    VC71RagNode* head = *reinterpret_cast<VC71RagNode**>(tmplBytes + 0xCC);
    if (!head) return;
    VC71RagNode* cur = head->left;
    if (!cur || cur == head) return;

    g_ragSortBuf.clear();

    const float vx = viewerPos ? viewerPos->x : 0.0f;
    const float vy = viewerPos ? viewerPos->y : 0.0f;
    const float vz = viewerPos ? viewerPos->z : 0.0f;
    const float dxDir = viewerDir ? viewerDir->x : 0.0f;
    const float dyDir = viewerDir ? viewerDir->y : 0.0f;
    const float dzDir = viewerDir ? viewerDir->z : 1.0f;

    uint32_t guard = 0;
    while (cur && cur != head && !cur->isNil && guard < 4096u) {
        ++guard;
        uint8_t* rag = cur->rag;
        if (rag) {
            if (rag[0x60] != 0) {
                *reinterpret_cast<int32_t*>(rag + 0x58) = 0; // m_updateMode = 0
            } else if (sortFromViewer) {
                const float rx = *reinterpret_cast<const float*>(rag + 0x20) - vx;
                const float ry = *reinterpret_cast<const float*>(rag + 0x24) - vy;
                const float rz = *reinterpret_cast<const float*>(rag + 0x28) - vz;
                const float distSq = rx * rx + ry * ry + rz * rz;
                const float dotRaw = rx * dxDir + ry * dyDir + rz * dzDir;
                const float key = (dotRaw < 0.0f) ? (9.0f * distSq) : distSq;
                g_ragSortBuf.push_back(RagSortEntry{key, distSq, dotRaw, rag});
            } else {
                g_ragSortBuf.push_back(RagSortEntry{static_cast<float>(guard), 0.0f, 1.0f, rag});
            }
        }
        // Standard VC7.1 RB-tree in-order successor
        if (cur->right && !cur->right->isNil) {
            cur = cur->right;
            while (cur->left && !cur->left->isNil) cur = cur->left;
        } else {
            VC71RagNode* p = cur->parent;
            while (p && !p->isNil && cur == p->right) {
                cur = p;
                p = p->parent;
            }
            cur = p;
        }
    }

    if (g_ragSortBuf.empty()) return;

    if (sortFromViewer && g_ragSortBuf.size() > 1) {
        std::sort(g_ragSortBuf.begin(), g_ragSortBuf.end(),
                  [](const RagSortEntry& a, const RagSortEntry& b) { return a.key < b.key; });
    }

    const float rawMaxMs = (g_ragClientMaxMsPtr && *g_ragClientMaxMsPtr) ? **g_ragClientMaxMsPtr : 1.0f;
    const float maxClientMs = (rawMaxMs > 0.35f) ? rawMaxMs : 0.35f;
    const int64_t deadline = sortFromViewer
        ? (qpcNow() + static_cast<int64_t>(static_cast<double>(maxClientMs) * static_cast<double>(qpcFreq()) * 0.001))
        : 0;
    int awakeSeen = 0;

    for (const RagSortEntry& e : g_ragSortBuf) {
        uint8_t* rag = e.rag;
        *reinterpret_cast<int32_t*>(rag + 0x58) = 0; // m_updateMode = 0

        if (!sortFromViewer) {
            g_fnRagDollUpdate(rag, dt);
            if (g_fnRagDollApplySkel) g_fnRagDollApplySkel(rag);
            continue;
        }

        const bool awake = (rag[0x1D] != 0);
        uint32_t stride = awake ? 1u : 6u;
        const bool behind = (e.dotRaw < 0.0f) && (e.dotRaw * e.dotRaw > 0.04f * e.distSq);
        bool useFastMode2 = false;
        if (e.distSq >= 200.0f * 200.0f) {
            stride = awake ? 5u : 30u;
            useFastMode2 = true;
        } else if (e.distSq >= 110.0f * 110.0f || (behind && e.distSq >= 20.0f * 20.0f)) {
            stride = awake ? 3u : 20u;
            useFastMode2 = true;
        } else if (e.distSq >= 45.0f * 45.0f) {
            stride = awake ? 2u : 10u;
            useFastMode2 = true;
        }

        float effDt = dt;
        RagThrottleSlot& slot = lookupRagThrottleSlot(rag, frame);
        const uint32_t prevLastFrame = slot.lastFrame;
        const bool wasSameRag = (slot.rag == rag);
        const uint32_t prevAge = (wasSameRag && frame >= prevLastFrame) ? (frame - prevLastFrame) : stride;
        slot.seenFrame = frame;
        if (stride <= 1u) {
            if (slot.rag == rag && slot.accumDt > 0.0f) {
                effDt += slot.accumDt;
                slot.accumDt = 0.0f;
            }
            slot.rag = rag;
            slot.lastFrame = frame;
        } else {
            if (slot.rag != rag || frame < slot.lastFrame) {
                slot.rag = rag;
                slot.lastFrame = frame;
                slot.accumDt = 0.0f;
            } else {
                const uint32_t age = frame - slot.lastFrame;
                const uint32_t phase = static_cast<uint32_t>((reinterpret_cast<uintptr_t>(rag) >> 6) % stride);
                if (age >= stride || (age >= stride - 1u && (frame % stride) == phase)) {
                    effDt = slot.accumDt + dt;
                    slot.lastFrame = frame;
                    slot.accumDt = 0.0f;
                } else {
                    slot.accumDt += dt;
                    if (awake) ++g_statRagSkipAwake;
                    else ++g_statRagSkipSleep;
                    continue;
                }
            }
        }

        int32_t mode = useFastMode2 ? 2 : ((awakeSeen > 2) ? 1 : 0);
        if (qpcNow() > deadline) {
            if (!awake && prevAge < stride * 2u) {
                slot.accumDt = effDt;
                if (wasSameRag) slot.lastFrame = prevLastFrame;
                ++g_statRagSkipSleep;
                continue;
            }
            if (awakeSeen >= 2 && e.distSq >= 25.0f * 25.0f &&
                prevAge < std::max<uint32_t>(stride, 2u) * 2u) {
                slot.accumDt = effDt;
                if (wasSameRag) slot.lastFrame = prevLastFrame;
                ++g_statRagSkipAwake;
                continue;
            }
            mode = 2; // Force fast collision LOD (skips capsule-vs-mesh) past deadline
        }

        if (awake) {
            if (effDt > 0.05f) effDt = 0.05f;
            // Cap m_stepAccumulator (+0x4C) for ALL awake ragdolls (including stride==1) so a frame
            // hitch or leftover accumulator executes at most 1 physics substep per frame while
            // still draining m_sleepTimer at 100% real time.
            const float ragDt = (g_ragDtPtr && *g_ragDtPtr && **g_ragDtPtr > 0.001f) ? **g_ragDtPtr : 0.01667f;
            const float baseStep = (mode == 0) ? ragDt : (ragDt * 1.5f);
            float& acc = *reinterpret_cast<float*>(rag + 0x4C);
            if (acc + effDt >= 1.95f * baseStep) {
                const float target = baseStep * 1.05f - effDt;
                acc = (target > 0.0f) ? target : 0.0f;
            }
            ++g_statRagRunAwake;
            ++awakeSeen;
        } else {
            if (effDt > 0.5f) effDt = 0.5f;
            ++g_statRagRunSleep;
        }

        *reinterpret_cast<int32_t*>(rag + 0x58) = mode;
        g_fnRagDollUpdate(rag, effDt);
    }
}

} // namespace

bool installFrameOptHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, LogFn logFn) {
    if (!cfg.optCullPrep || !exeMod || !rendMod) return false;

    g_logEnabled = cfg.logEnabled;

    uint8_t* exeBase = reinterpret_cast<uint8_t*>(exeMod);
    uint8_t* rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_iatRandPtr = reinterpret_cast<FnCrtRand*>(exeBase + proffsets::exe::kIat_Msvcr71_Rand);

    g_psmGlobalPtr = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_ParticleManager);
    g_rendererGlobalPtr = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_Renderer);
    g_fnObjGetAbsPos = exeBase + proffsets::exe::kFn_Obj_GetAbsPos;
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
    ok += patchRel32CallRva(exeBase,
                            proffsets::exe::kCallSite_PlayerGasClouds,
                            proffsets::exe::kFn_Player_HandleGasClouds,
                            reinterpret_cast<void*>(&hookPlayerHandleGasClouds),
                            "Player::handleGasClouds",
                            logFn);
    const int geomStreamOk = patchRel32CallRva(rendBase,
                            proffsets::renddx9::kCallSite_GeomStreamTick,
                            proffsets::renddx9::kFn_GeomStreamTick,
                            reinterpret_cast<void*>(&hookGeomStreamTick),
                            "Renderer::geomStreamTick",
                            logFn);
    ok += geomStreamOk;
    if (geomStreamOk) {
        setRenderEndBarrierActive(true);
    }

    int okInterp = 0;
    const uintptr_t interpSites[4] = {
        proffsets::exe::kCallSite_FrameInterp_Obj1,
        proffsets::exe::kCallSite_FrameInterp_Obj2,
        proffsets::exe::kCallSite_FrameInterp_Obj3,
        proffsets::exe::kCallSite_FrameInterp_Obj4,
    };
    for (int i = 0; i < 4; ++i) {
        okInterp += patchRel32CallRva(exeBase,
                                      interpSites[i],
                                      proffsets::exe::kFn_FrameInterp_InterpObj,
                                      reinterpret_cast<void*>(&hookFrameInterpObject),
                                      "FrameInterp::interpObj",
                                      logFn);
    }

    int okSkel = patchRel32CallRva(exeBase,
                                   proffsets::exe::kCallSite_Skel_ExecAnims,
                                   proffsets::exe::kFn_Skel_ExecuteAnimations,
                                   reinterpret_cast<void*>(&hookSkeletonExecuteAnimations),
                                   "Skeleton::executeAnimations",
                                   logFn);

    // Wave 3B: SpriteParticleRenderer::prepare + flat LSD radix sort
    g_origSpritePrep          = reinterpret_cast<FnSpritePrep>(rendBase + proffsets::renddx9::kFn_PSM_SpritePrep);
    g_rendBaseGlobalPtr       = reinterpret_cast<void**>(rendBase + proffsets::renddx9::kGlobal_RendererBase);
    g_spriteScalarPtr         = reinterpret_cast<const uint32_t*>(rendBase + proffsets::renddx9::kGlobal_SpriteParticleScalar);
    g_fnSpriteMat4Invert      = reinterpret_cast<FnMat4FullInvertF>(rendBase + proffsets::renddx9::kFn_Mat4_FullInvert);
    g_fnSpriteMat4Mult        = reinterpret_cast<FnMat4MultF>(rendBase + proffsets::renddx9::kFn_Mat4_Mult);
    g_fnRendSafeAcos          = reinterpret_cast<FnRendSafeAcos>(rendBase + proffsets::renddx9::kFn_Rend_SafeAcos);
    g_fnSpriteEmitInsert      = reinterpret_cast<FnEmitVecInsert>(rendBase + proffsets::renddx9::kFn_PSM_SpriteEmitVecInsert);
    g_fnSpritePrepareEmitAddr = rendBase + proffsets::renddx9::kFn_PSM_SpritePrepareEmit;
    g_partSortA.reserve(4096);
    g_partSortB.reserve(4096);

    int okSprite = 0;
    okSprite += patchRel32CallRva(rendBase,
                                  proffsets::renddx9::kCallSite_PSM_SpritePrep1,
                                  proffsets::renddx9::kFn_PSM_SpritePrep,
                                  reinterpret_cast<void*>(&hookSpriteParticlePrep),
                                  "PSM::spritePrep1",
                                  logFn);
    okSprite += patchRel32CallRva(rendBase,
                                  proffsets::renddx9::kCallSite_PSM_SpritePrep2,
                                  proffsets::renddx9::kFn_PSM_SpritePrep,
                                  reinterpret_cast<void*>(&hookSpriteParticlePrep),
                                  "PSM::spritePrep2",
                                  logFn);

    // Wave 3C: Distance & visibility-adaptive Soldier::updateAnimationSystems
    g_origSoldierUpdAnim = reinterpret_cast<FnSoldierUpdAnim>(exeBase + proffsets::exe::kFn_Soldier_UpdAnimSystems);
    g_exePlayerMgrPtr    = reinterpret_cast<void**>(exeBase + proffsets::exe::kGlobal_PlayerManager);
    int okSoldAnim = patchRel32CallRva(exeBase,
                                       proffsets::exe::kCallSite_Soldier_UpdAnim,
                                       proffsets::exe::kFn_Soldier_UpdAnimSystems,
                                       reinterpret_cast<void*>(&hookSoldierUpdateAnimSystems),
                                       "Soldier::updateAnimSystems",
                                       logFn);

    // Wave 4A: Zero-alloc RagDollTemplate::updateInstances + distance/visibility LOD & throttle.
    // Detour directly at function entry (0x007EB560) with a 5-byte JMP so external call-site
    // profilers (bench/hook at 0x0040D2AE) continue to compose cleanly.
    g_fnRagDollUpdate    = reinterpret_cast<FnRagDollUpdate>(exeBase + proffsets::exe::kFn_RagDoll_Update);
    g_fnRagDollApplySkel = reinterpret_cast<FnRagDollApplySkel>(exeBase + proffsets::exe::kFn_RagDoll_ApplyOnSkeleton);
    g_ragClientMaxMsPtr  = reinterpret_cast<float**>(exeBase + proffsets::exe::kGlobal_RagDollClientMaxMs);
    g_ragDtPtr           = reinterpret_cast<float**>(exeBase + proffsets::exe::kGlobal_RagDollDt);
    g_ragSortBuf.reserve(64);
    int okRag = 0;
    {
        uint8_t* fnSite = exeBase + proffsets::exe::kFn_RagDollUpdate;
        if (fnSite[0] == 0x55 && fnSite[1] == 0x8B && fnSite[2] == 0xEC &&
            fnSite[3] == 0x83 && fnSite[4] == 0xEC && fnSite[5] == 0x40) {
            DWORD oldProt = 0;
            if (VirtualProtect(fnSite, 6, PAGE_EXECUTE_READWRITE, &oldProt)) {
                int32_t rel = static_cast<int32_t>(
                    reinterpret_cast<uintptr_t>(&hookRagDollUpdateInstances) -
                    reinterpret_cast<uintptr_t>(fnSite + 5));
                fnSite[0] = 0xE9;
                std::memcpy(fnSite + 1, &rel, 4);
                fnSite[5] = 0x90;
                VirtualProtect(fnSite, 6, oldProt, &oldProt);
                FlushInstructionCache(GetCurrentProcess(), fnSite, 6);
                okRag = 1;
            }
        } else if (logFn) {
            logFn("skip RagDollTmpl::updateInstances prologue mismatch");
        }
    }

    logFn("frame_opt hooks installed: %d/2 (gasClouds + geomStreamTick), interpObj=%d/4, skelExec=%d/1, spritePrep=%d/2, soldAnim=%d/1, ragUpd=%d/1",
          ok, okInterp, okSkel, okSprite, okSoldAnim, okRag);
    return (ok + okInterp + okSkel + okSprite + okSoldAnim + okRag) > 0;
}

void resetFrameCaches() {
    std::fill(std::begin(g_interpRotCache), std::end(g_interpRotCache), TmplRotCacheEntry{});
    std::fill(std::begin(g_soldierFrameAnimCache), std::end(g_soldierFrameAnimCache), SoldierFrameAnimSlot{});
    std::fill(std::begin(g_ragThrottleCache), std::end(g_ragThrottleCache), RagThrottleSlot{});
    g_streamHasLast = false;
}

void logFrameOptStats(LogFn logFn) {
    if (!logFn || (g_statGasCalls == 0 && g_statStreamRun == 0 && g_statInterpVisited == 0)) return;
    const double origGsMs = 1000.0 / static_cast<double>(qpcFreq());
    const double origGsAvg = g_statStreamRun ? (g_ticksOrigGeomStream * origGsMs / g_statStreamRun) : 0.0;
    const double origGsMax = g_maxTicksOrigGeomStream * origGsMs;
    logFn("frame_opt stats: gasClouds(calls=%llu scans=%llu empty=%llu cached=%llu blurs=%llu) "
          "geomStream(run=%llu skip=%llu origAvg=%.3fms origMax=%.3fms) interpObj(vis=%llu skipSame=%llu transOnly=%llu slerp=%llu) "
          "skelExec(calls=%llu bones=%llu cSkip=%llu nlerp=%llu slerp=%llu)",
          static_cast<unsigned long long>(g_statGasCalls),
          static_cast<unsigned long long>(g_statGasScans),
          static_cast<unsigned long long>(g_statGasEmptySkips),
          static_cast<unsigned long long>(g_statGasCachedRuns),
          static_cast<unsigned long long>(g_statGasBlursTriggered),
          static_cast<unsigned long long>(g_statStreamRun),
          static_cast<unsigned long long>(g_statStreamSkip),
          origGsAvg, origGsMax,
          static_cast<unsigned long long>(g_statInterpVisited),
          static_cast<unsigned long long>(g_statInterpSkipSame),
          static_cast<unsigned long long>(g_statInterpTransOnly),
          static_cast<unsigned long long>(g_statInterpFullSlerp),
          static_cast<unsigned long long>(g_statSkelExecCalls),
          static_cast<unsigned long long>(g_statSkelBones),
          static_cast<unsigned long long>(g_statSkelConstSkip),
          static_cast<unsigned long long>(g_statSkelNlerp),
          static_cast<unsigned long long>(g_statSkelFullSlerp));
    const double spriteTotalMs = static_cast<double>(g_ticksSpritePrep) * 1000.0 / static_cast<double>(qpcFreq());
    logFn("frame_opt wave3/4 stats: spritePrep(calls=%llu totalMs=%.1f visEmits=%llu particles=%llu) soldAnim(run=%llu skip=%llu ragSkip=%llu) ragDoll(calls=%llu runA=%llu runS=%llu skipA=%llu skipS=%llu)",
          static_cast<unsigned long long>(g_statSpritePrepCalls),
          spriteTotalMs,
          static_cast<unsigned long long>(g_statSpriteEmittersVis),
          static_cast<unsigned long long>(g_statSpriteParticles),
          static_cast<unsigned long long>(g_statSoldAnimRun),
          static_cast<unsigned long long>(g_statSoldAnimSkip),
          static_cast<unsigned long long>(g_statSoldAnimRagSkip),
          static_cast<unsigned long long>(g_statRagCalls),
          static_cast<unsigned long long>(g_statRagRunAwake),
          static_cast<unsigned long long>(g_statRagRunSleep),
          static_cast<unsigned long long>(g_statRagSkipAwake),
          static_cast<unsigned long long>(g_statRagSkipSleep));
}

} // namespace propti
