#include "interp_skel_internal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <emmintrin.h>
#include <iterator>

#include "pr_offsets.h"

namespace propti::frame {

namespace {

// ---------------------------------------------------------------------------
// 3. BF2FrameInterpolator::interpolateObject stationary & translation-only fast-path
// ---------------------------------------------------------------------------
using FnPushInterpEntry = void (__attribute__((thiscall)) *)(VC71Vector<InterpEntryRaw>*, const InterpEntryRaw*);

FnPushInterpEntry g_fnPushInterpEntry = nullptr;
uint32_t g_cidCameraTemplate     = 0;
uint32_t g_cidFreeCameraTemplate = 0;
uint32_t g_cidSoldierTemplate    = 0;
uint32_t g_cidRotBundleTemplate  = 0;

uint64_t g_statInterpVisited = 0;
uint64_t g_statInterpSkipSame = 0;
uint64_t g_statInterpTransOnly = 0;
uint64_t g_statInterpFullSlerp = 0;
uint64_t g_statInterp3dTeleports = 0;
uint64_t g_statInterpFastVertSaved = 0;
// Default false: pr_opti stays 100% vanilla retail unless pr_qol explicitly opts in
// via PrOpti_SetFrameInterpGuards(1) when fix_frame_interp_guards = 1.
std::atomic<bool> g_frameOptInterpGuards{false};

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

void interpObjectImpl(FrameInterpRaw* self, void* obj, float fraction, bool useGuards) {
    using FnGetPtr = void* (__attribute__((thiscall)) *)(void*);
    using FnGetMat = const Mat4& (__attribute__((thiscall)) *)(void*);
    using FnSetMat = void (__attribute__((thiscall)) *)(void*, const Mat4&);

    for (void* cur = obj; cur != nullptr; cur = *reinterpret_cast<void* const*>(static_cast<const uint8_t*>(cur) + 0x2C)) {
        const auto* cb = static_cast<const uint8_t*>(cur);
        void* const tmpl = *reinterpret_cast<void* const*>(cb + 0x14);
        uint32_t classId = 0;
        bool isRotBundle = false;
        if (tmpl) {
            const TmplRotCacheEntry& tc = lookupTmplRotCached(g_sharedTmplRotCache, tmpl, g_cidRotBundleTemplate);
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
        const bool eligible = !parent || (useGuards && classId == g_cidSoldierTemplate) || isRotBundle;

        if (eligible) {
            const Mat4* currentTransform = parent
                ? &reinterpret_cast<FnGetMat>(vtblOf(cur)[0xE4 / 4])(cur)
                : &reinterpret_cast<FnGetMat>(vtblOf(cur)[0x80 / 4])(cur);
            const Mat4* previous = *reinterpret_cast<const Mat4* const*>(cb + 0x08);
            if (previous) {
                bool passGuard = false;
                if (useGuards) {
                    const float dx = currentTransform->m[12] - previous->m[12];
                    const float dy = currentTransform->m[13] - previous->m[13];
                    const float dz = currentTransform->m[14] - previous->m[14];
                    const int32_t clampedTicks = (self && self->ticks > 1) ? (self->ticks < 4 ? self->ticks : 4) : 1;
                    const float maxDist = 25.0f * static_cast<float>(clampedTicks);
                    const float distSq = dx * dx + dy * dy + dz * dz;
                    const bool pass3d = std::isfinite(distSq) && distSq < maxDist * maxDist;
                    const bool passOldY = std::fabs(dy) < 4.0f;
                    if (!pass3d) {
                        if (passOldY) ++g_statInterp3dTeleports;
                    } else {
                        if (!passOldY) ++g_statInterpFastVertSaved;
                        passGuard = true;
                    }
                } else {
                    passGuard = (std::fabs(currentTransform->m[13] - previous->m[13]) < 4.0f);
                }

                if (passGuard) {
                    ++g_statInterpVisited;
                    const float* pm = previous->m;
                    const float* cm = currentTransform->m;
                    const __m128 eq0 = _mm_cmpeq_ps(_mm_loadu_ps(pm + 0),  _mm_loadu_ps(cm + 0));
                    const __m128 eq1 = _mm_cmpeq_ps(_mm_loadu_ps(pm + 4),  _mm_loadu_ps(cm + 4));
                    const __m128 eq2 = _mm_cmpeq_ps(_mm_loadu_ps(pm + 8),  _mm_loadu_ps(cm + 8));
                    const __m128 eq3 = _mm_cmpeq_ps(_mm_loadu_ps(pm + 12), _mm_loadu_ps(cm + 12));
                    const int mRot = _mm_movemask_ps(_mm_and_ps(_mm_and_ps(eq0, eq1), eq2));
                    const int m3   = _mm_movemask_ps(eq3);
                    const bool allSame = ((mRot & m3) == 0xF);
                    if (allSame) {
                        // Stationary between sim ticks: A -> A interpolation is an exact identity no-op,
                        // avoiding Quat conversions, setTransformation dirtying, and postRender restore.
                        ++g_statInterpSkipSame;
                    } else {
                        pushInterpEntry(self, cur, *currentTransform);

                        Mat4 out;
                        const bool rotSame = ((mRot & 0x7) == 0x7);

                        if (rotSame) {
                            ++g_statInterpTransOnly;
                            out = *currentTransform;
                            out.m[12] = pm[12] + (cm[12] - pm[12]) * fraction;
                            out.m[13] = pm[13] + (cm[13] - pm[13]) * fraction;
                            out.m[14] = pm[14] + (cm[14] - pm[14]) * fraction;
                        } else {
                            ++g_statInterpFullSlerp;
                            Quat from, to, blended;
                            quatFromMatFast(from, *previous);
                            quatFromMatFast(to, *currentTransform);
                            quatSlerpFast(blended, from, to, fraction);
                            quatToMatFast(blended, out);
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
        }

        if (child) {
            interpObjectImpl(self, child, fraction, useGuards);
        }
    }
}

} // namespace

void initFrameInterpOpt(uint8_t* exeBase) {
    g_fnPushInterpEntry     = reinterpret_cast<FnPushInterpEntry>(exeBase + proffsets::exe::kFn_FrameInterp_PushEntry);
    g_cidCameraTemplate     = *reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_CameraTemplate);
    g_cidFreeCameraTemplate = *reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_FreeCamTemplate);
    g_cidSoldierTemplate    = *reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_SoldierTemplate);
    g_cidRotBundleTemplate  = *reinterpret_cast<const uint32_t*>(exeBase + proffsets::exe::kGlobal_CID_RotBundleTmpl);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookFrameInterpObject(FrameInterpRaw* self, void* obj, float fraction) {
    const bool useGuards = g_frameOptInterpGuards.load(std::memory_order_relaxed);
    interpObjectImpl(self, obj, fraction, useGuards);
}

void setInterpGuards(bool enabled) {
    g_frameOptInterpGuards.store(enabled, std::memory_order_release);
}

void resetInterpSkelCaches() {
    std::fill(std::begin(g_sharedTmplRotCache), std::end(g_sharedTmplRotCache), TmplRotCacheEntry{});
}

void fillFrameInterpStats(InterpSkelStats& s) {
    s.interpVisited       = g_statInterpVisited;
    s.interpSkipSame      = g_statInterpSkipSame;
    s.interpTransOnly     = g_statInterpTransOnly;
    s.interpFullSlerp     = g_statInterpFullSlerp;
    s.interp3dTeleports   = g_statInterp3dTeleports;
    s.interpFastVertSaved = g_statInterpFastVertSaved;
}

} // namespace propti::frame
