#include "interp_skel_internal.h"

#include <atomic>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <vector>

#include "pr_offsets.h"
#include "pr_patch.h"
#include "srw_lock.h"

namespace propti::frame {

namespace {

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
constexpr size_t kSkelMaxPreppedStages = 128u;
static_assert(kSkelMaxPreppedStages <= 128u, "stageIdx must fit in uint8_t (< 128)");

struct BoneStagingSlot {
    uint8_t stageIdx[kSkelMaxStagesPerBone];
    uint8_t count;
    uint8_t pad[2];
};
static_assert(sizeof(BoneStagingSlot) == 8, "BoneStagingSlot must be 8 bytes");

struct SkelTlsScratch {
    BoneStagingSlot boneStaging[kSkelMaxBones];
    PreppedStage preppedStages[kSkelMaxPreppedStages];
};

// Verified retail RVAs (PRBF2.exe v1.9.0.1)
constexpr uintptr_t kFn_Skel_Transform     = 0x3F5360; // 0x007F5360 Skeleton::transform
constexpr uintptr_t kFn_Skel_ApplyIkSolver = 0x3F32A0; // 0x007F32A0 Skeleton::applyIkSolver
constexpr size_t    kSkelIkHandleStride    = 84u;      // 0x54 bytes

using FnSkelExecAnims = void (__attribute__((thiscall)) *)(SkeletonRaw*);
using FnSkelApplyIk   = int  (__attribute__((thiscall)) *)(SkeletonRaw*, const void*);
FnSkelExecAnims g_origSkelExecAnims = nullptr;
FnSkelApplyIk   g_origSkelApplyIk   = nullptr;
bool g_skelTransformHooked = false;
// Serializes fallback calls into retail's non-thread-safe global g_boneStaging[256].
SRWLOCK g_origSkelFallbackLock = SRWLOCK_INIT;

std::atomic<DWORD> g_skelTlsIndex{TLS_OUT_OF_INDEXES};
INIT_ONCE g_skelTlsOnce = INIT_ONCE_STATIC_INIT;
SRWLOCK g_skelTlsListLock = SRWLOCK_INIT;
std::vector<SkelTlsScratch*> g_skelTlsAllocs;

PR_HOOK_ALIGN BOOL CALLBACK initSkelTlsOnce(PINIT_ONCE, PVOID, PVOID*) {
    g_skelTlsIndex.store(TlsAlloc(), std::memory_order_release);
    return TRUE;
}

SkelTlsScratch* acquireSkelTlsScratch() {
    DWORD tlsIdx = g_skelTlsIndex.load(std::memory_order_acquire);
    if (__builtin_expect(tlsIdx == TLS_OUT_OF_INDEXES, 0)) {
        InitOnceExecuteOnce(&g_skelTlsOnce, initSkelTlsOnce, nullptr, nullptr);
        tlsIdx = g_skelTlsIndex.load(std::memory_order_acquire);
        if (tlsIdx == TLS_OUT_OF_INDEXES) return nullptr;
    }
    auto* scratch = static_cast<SkelTlsScratch*>(TlsGetValue(tlsIdx));
    if (scratch) return scratch;
    scratch = static_cast<SkelTlsScratch*>(std::calloc(1, sizeof(SkelTlsScratch)));
    if (!scratch) return nullptr;
    if (!TlsSetValue(tlsIdx, scratch)) {
        std::free(scratch);
        return nullptr;
    }
    {
        SrwExclusiveGuard lk(g_skelTlsListLock);
        g_skelTlsAllocs.push_back(scratch);
    }
    return scratch;
}

using FnCrtRand = int (__cdecl *)();
FnCrtRand* g_iatRandPtr = nullptr;

std::atomic<uint32_t> g_statSkelExecCalls{0};
std::atomic<uint32_t> g_statSkelBones{0};
std::atomic<uint32_t> g_statSkelConstSkip{0};
std::atomic<uint32_t> g_statSkelNlerp{0};
std::atomic<uint32_t> g_statSkelFullSlerp{0};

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
    float norm = time * anim->invLength;
    if (!(norm == norm)) norm = 0.0f;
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
        float f = norm - static_cast<float>(fastFloorIntGuarded(norm));
        if (!(f >= 0.0f && f < 1.0f)) f = 0.0f;
        const float scaled = f * static_cast<float>(span);
        fa = fastFloorIntGuarded(scaled);
        frac = scaled - static_cast<float>(fa);
        if (fa < 0 || fa >= frameCount) fa = 0;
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

inline void sampleBoneAnimFast(const DecodedAnimFrame& df, int boneIndex,
                               Quat& outRot, Vec3& outPos, float jitter,
                               SkelLocalStats* ls) {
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
        if (ls) ++ls->constSkip;
    } else {
        quatSlerpFast(outRot, qa, qb, df.frac, ls);
    }

    Vec3 ta, tb;
    const bool txSame = decodeChannelPair(bd, 4, df.frameA, df.frameB, frameCount, df.posScale, ta.x, tb.x);
    const bool tySame = decodeChannelPair(bd, 5, df.frameA, df.frameB, frameCount, df.posScale, ta.y, tb.y);
    const bool tzSame = decodeChannelPair(bd, 6, df.frameA, df.frameB, frameCount, df.posScale, ta.z, tb.z);

    if (txSame && tySame && tzSame) {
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

inline void pushBoneStageIdx(BoneStagingSlot& slot, float weight, uint8_t stageIdx) {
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
    slot.count = static_cast<uint8_t>(count + 1);
}

} // namespace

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

namespace {

void calculateTransformedFast(SkeletonRaw* skel, int boneIndex, const DecodedAnimFrame& df,
                              Quat& outRot, Vec3& outPos, SkelLocalStats* ls) {
    Quat accum{0.0f, 0.0f, 0.0f, 1.0f};
    Mat4 hierarchy{};
    hierarchy.m[0] = hierarchy.m[5] = hierarchy.m[10] = hierarchy.m[15] = 1.0f;

    if (boneIndex != -1 && skel->boneTemplates && skel->bones) {
        int bone = boneIndex;
        int steps = 0;
        do {
            if (bone < 0 || bone >= skel->boneCount || ++steps > skel->boneCount) break;
            Quat sample{0.0f, 0.0f, 0.0f, 1.0f};
            Vec3 pos{0.0f, 0.0f, 0.0f};
            sampleBoneAnimFast(df, bone, sample, pos, 1.0f, ls);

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
    // quatFromMatFast always returns a unit quaternion, so inverse == conjugate.
    inv.x = -inv.x;
    inv.y = -inv.y;
    inv.z = -inv.z;

    const float ax = accum.x, ay = accum.y, az = accum.z, aw = accum.w;
    outRot.w = inv.w * aw - (ay * inv.y + ax * inv.x + az * inv.z);
    outRot.x = (inv.x * aw + (ay * inv.z - az * inv.y)) + inv.w * ax;
    outRot.y = inv.y * aw + (az * inv.x - ax * inv.z) + inv.w * ay;
    outRot.z = inv.z * aw + (ax * inv.y - ay * inv.x) + inv.w * az;
}

// ---------------------------------------------------------------------------
// 5. SSE2 Skeleton::transform (PRBF2.exe 0x007F5360)
// ---------------------------------------------------------------------------
// Matches retail Mat4::mult (0x006D9840): row-vector affine product (out = a * b).
// Safe for in-place aliasing (&out == &a or &out == &b) and 100% thread-safe.
inline void mat4AffineMultSSE(Mat4& out, const Mat4& a, const Mat4& b) noexcept {
    const __m128 b0 = _mm_loadu_ps(b.m + 0);
    const __m128 b1 = _mm_loadu_ps(b.m + 4);
    const __m128 b2 = _mm_loadu_ps(b.m + 8);
    const __m128 b3 = _mm_loadu_ps(b.m + 12);

    const __m128 a0 = _mm_loadu_ps(a.m + 0);
    const __m128 r0 = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(a0, a0, _MM_SHUFFLE(0, 0, 0, 0)), b0),
                   _mm_mul_ps(_mm_shuffle_ps(a0, a0, _MM_SHUFFLE(1, 1, 1, 1)), b1)),
        _mm_mul_ps(_mm_shuffle_ps(a0, a0, _MM_SHUFFLE(2, 2, 2, 2)), b2));

    const __m128 a1 = _mm_loadu_ps(a.m + 4);
    const __m128 r1 = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(a1, a1, _MM_SHUFFLE(0, 0, 0, 0)), b0),
                   _mm_mul_ps(_mm_shuffle_ps(a1, a1, _MM_SHUFFLE(1, 1, 1, 1)), b1)),
        _mm_mul_ps(_mm_shuffle_ps(a1, a1, _MM_SHUFFLE(2, 2, 2, 2)), b2));

    const __m128 a2 = _mm_loadu_ps(a.m + 8);
    const __m128 r2 = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(a2, a2, _MM_SHUFFLE(0, 0, 0, 0)), b0),
                   _mm_mul_ps(_mm_shuffle_ps(a2, a2, _MM_SHUFFLE(1, 1, 1, 1)), b1)),
        _mm_mul_ps(_mm_shuffle_ps(a2, a2, _MM_SHUFFLE(2, 2, 2, 2)), b2));

    const __m128 a3 = _mm_loadu_ps(a.m + 12);
    const __m128 r3 = _mm_add_ps(
        _mm_add_ps(
            _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(a3, a3, _MM_SHUFFLE(0, 0, 0, 0)), b0),
                       _mm_mul_ps(_mm_shuffle_ps(a3, a3, _MM_SHUFFLE(1, 1, 1, 1)), b1)),
            _mm_mul_ps(_mm_shuffle_ps(a3, a3, _MM_SHUFFLE(2, 2, 2, 2)), b2)),
        b3);

    _mm_storeu_ps(out.m + 0, r0);
    _mm_storeu_ps(out.m + 4, r1);
    _mm_storeu_ps(out.m + 8, r2);
    _mm_storeu_ps(out.m + 12, r3);
    out.m[3] = 0.0f;
    out.m[7] = 0.0f;
    out.m[11] = 0.0f;
    out.m[15] = 1.0f;
}

// Matches retail Mat4::rotMult (0x006D9CC0) with explicit translation copy & affine col 3.
inline void mat4RotMultCopyTransSSE(Mat4& out, const Mat4& a, const Mat4& b) noexcept {
    const __m128 b0 = _mm_loadu_ps(b.m + 0);
    const __m128 b1 = _mm_loadu_ps(b.m + 4);
    const __m128 b2 = _mm_loadu_ps(b.m + 8);

    const __m128 a0 = _mm_loadu_ps(a.m + 0);
    const __m128 r0 = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(a0, a0, _MM_SHUFFLE(0, 0, 0, 0)), b0),
                   _mm_mul_ps(_mm_shuffle_ps(a0, a0, _MM_SHUFFLE(1, 1, 1, 1)), b1)),
        _mm_mul_ps(_mm_shuffle_ps(a0, a0, _MM_SHUFFLE(2, 2, 2, 2)), b2));

    const __m128 a1 = _mm_loadu_ps(a.m + 4);
    const __m128 r1 = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(a1, a1, _MM_SHUFFLE(0, 0, 0, 0)), b0),
                   _mm_mul_ps(_mm_shuffle_ps(a1, a1, _MM_SHUFFLE(1, 1, 1, 1)), b1)),
        _mm_mul_ps(_mm_shuffle_ps(a1, a1, _MM_SHUFFLE(2, 2, 2, 2)), b2));

    const __m128 a2 = _mm_loadu_ps(a.m + 8);
    const __m128 r2 = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(_mm_shuffle_ps(a2, a2, _MM_SHUFFLE(0, 0, 0, 0)), b0),
                   _mm_mul_ps(_mm_shuffle_ps(a2, a2, _MM_SHUFFLE(1, 1, 1, 1)), b1)),
        _mm_mul_ps(_mm_shuffle_ps(a2, a2, _MM_SHUFFLE(2, 2, 2, 2)), b2));

    const __m128 t = _mm_loadu_ps(a.m + 12);
    _mm_storeu_ps(out.m + 0, r0);
    _mm_storeu_ps(out.m + 4, r1);
    _mm_storeu_ps(out.m + 8, r2);
    _mm_storeu_ps(out.m + 12, t);
    out.m[3] = 0.0f;
    out.m[7] = 0.0f;
    out.m[11] = 0.0f;
    out.m[15] = 1.0f;
}

// Replaces retail Skeleton::transform (0x007F5360):
//   - calls TLS-safe hookSkeletonExecuteAnimations directly
//   - drops dead accum.rotMult chain on override bones (verified unused in 0x007F5360..0x007F55C4)
//   - uses SSE2 affine 4x4 multiplies (zero shared global scratch, 100% thread-safe)
PR_HOOK_ALIGN void __attribute__((thiscall)) hookSkeletonTransform(SkeletonRaw* skel, const Mat4* parent, int maxDepth) {
    if (!skel) return;
    hookSkeletonExecuteAnimations(skel);

    const int boneCount = skel->boneCount;
    SkeletonBoneRaw* const bones = skel->bones;
    const SkeletonBoneTmplRaw* const boneTemplates = skel->boneTemplates;
    Mat4* const transforms = skel->transforms;
    if (boneCount <= 0 || !bones || !boneTemplates || !transforms) return;

    for (int i = 0; i < boneCount; ++i) {
        const SkeletonBoneRaw& bone = bones[i];
        const SkeletonBoneTmplRaw& tmpl = boneTemplates[i];
        Mat4& out = transforms[i];
        const int parentIndex = static_cast<int>(tmpl.parentIndex);

        if (!bone.transformEnabled || (maxDepth >= 0 && tmpl.depth > maxDepth)) {
            if (parentIndex >= 0 && parentIndex < boneCount) {
                const Mat4& p = transforms[parentIndex];
                out.m[12] = p.m[12];
                out.m[13] = p.m[13];
                out.m[14] = p.m[14];
            }
            continue;
        }

        if (bone.ikHandleIndex != -1) {
            const uint8_t* const ikBase = skel->ikHandles.first;
            if (g_origSkelApplyIk && ikBase && bone.ikHandleIndex >= 0) {
                const int nextIdx = g_origSkelApplyIk(
                    skel, ikBase + static_cast<size_t>(bone.ikHandleIndex) * kSkelIkHandleStride);
                if (nextIdx >= i) {
                    i = nextIdx;
                }
            }
            continue;
        }

        if (parentIndex < 0) {
            if (parent) {
                mat4AffineMultSSE(out, bone.transform, *parent);
            } else {
                out = bone.transform;
            }
            if (bone.overrideMat) {
                mat4AffineMultSSE(out, out, *bone.overrideMat);
            }
        } else if (parentIndex < boneCount) {
            const Mat4& p = transforms[parentIndex];
            if (!bone.overrideMat) {
                mat4AffineMultSSE(out, bone.transform, p);
            } else {
                Mat4 tmp;
                mat4AffineMultSSE(tmp, bone.transform, p);
                mat4RotMultCopyTransSSE(out, tmp, *bone.overrideMat);
            }
        }
    }
}

} // namespace

void initInterpSkel(uint8_t* exeBase) {
    initFrameInterpOpt(exeBase);
    g_iatRandPtr        = reinterpret_cast<FnCrtRand*>(exeBase + proffsets::exe::kIat_Msvcr71_Rand);
    g_origSkelExecAnims = reinterpret_cast<FnSkelExecAnims>(exeBase + proffsets::exe::kFn_Skel_ExecuteAnimations);
    g_origSkelApplyIk   = reinterpret_cast<FnSkelApplyIk>(exeBase + kFn_Skel_ApplyIkSolver);
    if (!g_skelTransformHooked) {
        // Leaves 0x007F5370 intact so frame_opt.cpp's call-site patch still verifies cleanly.
        static const uint8_t kSkelTransformExpected[9] = {
            0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x08, 0x01, 0x00, 0x00
        };
        g_skelTransformHooked = patchRel32Jump(
            exeBase + kFn_Skel_Transform,
            kSkelTransformExpected, sizeof(kSkelTransformExpected),
            reinterpret_cast<const void*>(&hookSkeletonTransform),
            nullptr,
            "Skeleton::transform");
    }
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookSkeletonExecuteAnimations(SkeletonRaw* skel) {
    if (!skel) return;
    if (g_logEnabled) g_statSkelExecCalls.fetch_add(1u, std::memory_order_relaxed);

    const int boneCount = skel->boneCount;
    const size_t pendingCount = (skel->pending.first && skel->pending.last > skel->pending.first)
        ? static_cast<size_t>(skel->pending.last - skel->pending.first)
        : 0u;

    SkeletonBoneRaw* const bones = skel->bones;
    if (boneCount <= 0 || pendingCount == 0u || !bones) {
        if (skel->pending.first) skel->pending.last = skel->pending.first;
        return;
    }

    if (pendingCount > kSkelMaxPreppedStages) {
        if (g_origSkelExecAnims) {
            SrwExclusiveGuard lk(g_origSkelFallbackLock);
            g_origSkelExecAnims(skel);
        }
        return;
    }

    SkelTlsScratch* const scratch = acquireSkelTlsScratch();
    if (!scratch) {
        if (g_origSkelExecAnims) {
            SrwExclusiveGuard lk(g_origSkelFallbackLock);
            g_origSkelExecAnims(skel);
        }
        return;
    }
    BoneStagingSlot* const stagingBase = scratch->boneStaging;
    PreppedStage* const preppedStages = scratch->preppedStages;
    const int clampedBones = (boneCount < kSkelMaxBones) ? boneCount : kSkelMaxBones;

    // Precompute decoded frame indices once per ApplyStage (instead of 75x per bone).
    // All BoneStagingSlot::count entries are guaranteed 0 on entry (calloc + per-bone clear below).
    const size_t stageLimit = pendingCount;
    const ApplyStageRaw* pending = skel->pending.first;
    for (size_t s = 0; s < stageLimit; ++s) {
        PreppedStage& ps = preppedStages[s];
        ps.raw = pending[s];
        computeAnimFrame(ps.raw.animA, ps.raw.timeA, ps.frameA);
        if (ps.raw.animB) {
            computeAnimFrame(ps.raw.animB, ps.raw.timeB, ps.frameB);
        }

        const BoneAnimationRaw* animA = ps.raw.animA;
        if (!animA) continue;
        const int aBones = animA->boneCount;
        const uint16_t* ids = animA->boneIds;
        if (aBones <= 0 || !ids) continue;
        const int baseBone = animA->baseBone;
        const bool isBlended = (ps.raw.animB != nullptr);
        const float w = ps.raw.weight;
        const uint8_t sIdx = static_cast<uint8_t>(s);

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

    const float baseWeight = skel->baseWeight;

    const bool logStats = g_logEnabled;
    SkelLocalStats ls{};
    SkelLocalStats* const lsPtr = logStats ? &ls : nullptr;

    for (int boneIndex = 0; boneIndex < clampedBones; ++boneIndex) {
        SkeletonBoneRaw& bone = bones[boneIndex];
        BoneStagingSlot& staging = stagingBase[boneIndex];

        if (!bone.transformEnabled) {
            staging.count = 0;
            continue;
        }
        const int stageCount = staging.count;
        if (stageCount == 0) continue;
        ++ls.bones;

        Quat accRot{0.0f, 0.0f, 0.0f, 1.0f};
        Vec3 accPos{0.0f, 0.0f, 0.0f};
        float runningWeight = baseWeight;

        for (int si = 0; si < stageCount; ++si) {
            const PreppedStage& ps = preppedStages[staging.stageIdx[si]];
            const float stageWeight = ps.raw.weight;
            runningWeight *= ps.raw.weightFactor;

            Quat stageRot{0.0f, 0.0f, 0.0f, 1.0f};
            Vec3 stagePos{0.0f, 0.0f, 0.0f};

            if (ps.raw.animB) {
                Quat rotA{0.0f, 0.0f, 0.0f, 1.0f}, rotB{0.0f, 0.0f, 0.0f, 1.0f};
                Vec3 posA{0.0f, 0.0f, 0.0f}, posB{0.0f, 0.0f, 0.0f};
                sampleBoneAnimFast(ps.frameA, boneIndex, rotA, posA, stageWeight, lsPtr);
                sampleBoneAnimFast(ps.frameB, boneIndex, rotB, posB, stageWeight, lsPtr);
                const float blend = ps.raw.blend;
                quatSlerpFast(stageRot, rotA, rotB, blend, lsPtr);
                stagePos.x = posA.x + (posB.x - posA.x) * blend;
                stagePos.y = posA.y + (posB.y - posA.y) * blend;
                stagePos.z = posA.z + (posB.z - posA.z) * blend;
            } else {
                if (ps.raw.animA->baseBone == boneIndex) {
                    calculateTransformedFast(skel, boneIndex, ps.frameA, stageRot, stagePos, lsPtr);
                } else {
                    sampleBoneAnimFast(ps.frameA, boneIndex, stageRot, stagePos, stageWeight, lsPtr);
                }
            }

            if (si > 0 && stageWeight < 1.0f) {
                const Quat prev = accRot;
                quatSlerpFast(accRot, prev, stageRot, stageWeight, lsPtr);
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
            quatSlerpFast(accRot, current, animated, runningWeight, lsPtr);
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

    if (logStats) {
        if (ls.bones) g_statSkelBones.fetch_add(ls.bones, std::memory_order_relaxed);
        if (ls.constSkip) g_statSkelConstSkip.fetch_add(ls.constSkip, std::memory_order_relaxed);
        if (ls.nlerp) g_statSkelNlerp.fetch_add(ls.nlerp, std::memory_order_relaxed);
        if (ls.fullSlerp) g_statSkelFullSlerp.fetch_add(ls.fullSlerp, std::memory_order_relaxed);
    }
}

void shutdownInterpSkel() {
    SrwExclusiveGuard lk(g_skelTlsListLock);
    const DWORD tlsIdx = g_skelTlsIndex.exchange(TLS_OUT_OF_INDEXES, std::memory_order_acq_rel);
    if (tlsIdx != TLS_OUT_OF_INDEXES) {
        TlsFree(tlsIdx);
    }
    for (SkelTlsScratch* p : g_skelTlsAllocs) {
        std::free(p);
    }
    g_skelTlsAllocs.clear();
}

InterpSkelStats getInterpSkelStats() {
    InterpSkelStats s;
    fillFrameInterpStats(s);
    s.skelExecCalls = g_statSkelExecCalls.load(std::memory_order_relaxed);
    s.skelBones     = g_statSkelBones.load(std::memory_order_relaxed);
    s.skelConstSkip = g_statSkelConstSkip.load(std::memory_order_relaxed);
    s.skelNlerp     = g_statSkelNlerp.load(std::memory_order_relaxed);
    s.skelFullSlerp = g_statSkelFullSlerp.load(std::memory_order_relaxed);
    return s;
}

} // namespace propti::frame
