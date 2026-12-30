#include "interp_skel_internal.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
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

static_assert(sizeof(InterpEntryRaw) == 0x44, "InterpEntryRaw must be 0x44 bytes");

// Retail PRBF2.exe RVAs for Wave B4 FrameInterp optimizations (verified via objdump):
constexpr uintptr_t kPatch_FI_RendererLookup = 0x05C1A2; // 0x0045C1A2..0x0045C1CB (41B std::string("Renderer") lookup)
constexpr uintptr_t kCallSite_FI_LocalVehSet = 0x05C3D0; // 0x0045C3D0: call dword ptr [edx+0x88] (6B)
constexpr uintptr_t kFn_FI_PostRender        = 0x05C4B0; // 0x0045C4B0: BF2FrameInterpolator::postRender
constexpr uintptr_t kIat_MsvcStrCtor         = 0x47F46C; // 0x0087F46C (std::string::ctor(const char*))
constexpr uintptr_t kIat_MsvcStrDtor         = 0x47F228; // 0x0087F228 (std::string::dtor())

uint64_t g_statInterpVisited = 0;
uint64_t g_statInterpSkipSame = 0;
uint64_t g_statInterpTransOnly = 0;
uint64_t g_statInterpFullSlerp = 0;
uint64_t g_statInterp3dTeleports = 0;
uint64_t g_statInterpFastVertSaved = 0;
uint64_t g_statInterpGridSuppress = 0;
uint64_t g_statInterpPostRestore = 0;

void** g_fiClassMgrPtr = nullptr;
void** g_fiIatStrCtorPtr = nullptr;
void** g_fiIatStrDtorPtr = nullptr;
void*  g_fiCachedRenderer = nullptr;

// Helper to call Object::setAbsoluteTransformation (+0x88) during render-only
// FrameInterp::interpolate / postRender without queueing dead WeakPtr entries into
// ObjectManager::m_objectsToUpdateInGrid (updateObjectsInGrid never runs between them).
inline void setAbsTransNoGridQueue(void* obj, const Mat4& mat) {
    using FnSetMat = void (__attribute__((thiscall)) *)(void*, const Mat4&);
    auto* ob = static_cast<uint8_t*>(obj);
    const uint8_t savedQueued = ob[0x79];
    ob[0x79] = 1u;
    reinterpret_cast<FnSetMat>(vtblOf(obj)[0x88 / 4])(obj, mat);
    ob[0x79] = savedQueued;
    if (savedQueued == 0u) ++g_statInterpGridSuppress;
}

PR_HOOK_ALIGN void* __cdecl getCachedRendererForInterp() {
    if (g_fiCachedRenderer) return g_fiCachedRenderer;
    if (!g_fiClassMgrPtr || !*g_fiClassMgrPtr ||
        !g_fiIatStrCtorPtr || !*g_fiIatStrCtorPtr ||
        !g_fiIatStrDtorPtr || !*g_fiIatStrDtorPtr) {
        return nullptr;
    }
    struct alignas(4) MsvcStringRaw {
        uint8_t bytes[0x20];
    };
    MsvcStringRaw name{};
    using FnStrCtor = void (__attribute__((thiscall)) *)(void*, const char*);
    using FnStrDtor = void (__attribute__((thiscall)) *)(void*);
    using FnGetSingleton = void* (__attribute__((thiscall)) *)(void*, const void*);
    reinterpret_cast<FnStrCtor>(*g_fiIatStrCtorPtr)(&name, "Renderer");
    void* cm = *g_fiClassMgrPtr;
    void* renderer = reinterpret_cast<FnGetSingleton>(vtblOf(cm)[0x48 / 4])(cm, &name);
    reinterpret_cast<FnStrDtor>(*g_fiIatStrDtorPtr)(&name);
    g_fiCachedRenderer = renderer;
    return renderer;
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookFrameInterpLocalVehSetAbs(void* obj, const Mat4* mat) {
    if (!obj || !mat) return;
    setAbsTransNoGridQueue(obj, *mat);
}

PR_HOOK_ALIGN void __attribute__((thiscall)) hookFrameInterpPostRender(FrameInterpRaw* self) {
    if (!self) return;
    auto& entries = self->entries;
    if (!entries.first || entries.first == entries.last) return;

    using FnSetMat = void (__attribute__((thiscall)) *)(void*, const Mat4&);
    for (InterpEntryRaw* it = entries.first; it != entries.last; ++it) {
        void* obj = it->object;
        if (!obj) continue;
        ++g_statInterpPostRestore;
        if (*reinterpret_cast<void* const*>(static_cast<const uint8_t*>(obj) + 0x28) == nullptr) {
            setAbsTransNoGridQueue(obj, it->transform);
        } else {
            reinterpret_cast<FnSetMat>(vtblOf(obj)[0xE8 / 4])(obj, it->transform);
        }
    }
    entries.last = entries.first;
}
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
                            setAbsTransNoGridQueue(cur, out);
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
    g_fiClassMgrPtr         = reinterpret_cast<void**>(exeBase + proffsets::exe::kGlobal_ClassManager);
    g_fiIatStrCtorPtr       = reinterpret_cast<void**>(exeBase + kIat_MsvcStrCtor);
    g_fiIatStrDtorPtr       = reinterpret_cast<void**>(exeBase + kIat_MsvcStrDtor);
}

int installFrameInterpExtraHooks(uint8_t* exeBase, LogFn logFn) {
    int ok = 0;

    static const uint8_t kPostExpected[6] = {0x55, 0x8B, 0xEC, 0x51, 0x53, 0x56};
    ok += patchRel32Jump(
        exeBase + kFn_FI_PostRender,
        kPostExpected, sizeof(kPostExpected),
        reinterpret_cast<const void*>(&hookFrameInterpPostRender),
        logFn,
        "FrameInterp::postRender") ? 1 : 0;

    static const uint8_t kLocalSetExpected[6] = {0xFF, 0x92, 0x88, 0x00, 0x00, 0x00};
    ok += patchBytesToCall(
        exeBase + kCallSite_FI_LocalVehSet,
        kLocalSetExpected, sizeof(kLocalSetExpected),
        reinterpret_cast<const void*>(&hookFrameInterpLocalVehSetAbs),
        logFn,
        "FrameInterp::localVehSetAbs") ? 1 : 0;

    // Replace 41-byte per-frame std::string("Renderer") ClassManager lookup at 0x0045C1A2..0x0045C1CB.
    static const uint8_t kRendererLookupExpected[14] = {
        0x68, 0x7C, 0x80, 0x89, 0x00,       // push 0x0089807C ("Renderer")
        0x8D, 0x4D, 0xD0,                   // lea ecx, [ebp-0x30]
        0xFF, 0x15, 0x6C, 0xF4, 0x87, 0x00  // call ds:0x0087F46C
    };
    uint8_t* site = exeBase + kPatch_FI_RendererLookup;
    if (isReadable(site, 41u) && std::memcmp(site, kRendererLookupExpected, sizeof(kRendererLookupExpected)) == 0) {
        uint8_t patch[41];
        std::memset(patch, 0x90, sizeof(patch));
        patch[0] = 0xE8;
        const int32_t rel = static_cast<int32_t>(
            reinterpret_cast<uintptr_t>(&getCachedRendererForInterp) -
            reinterpret_cast<uintptr_t>(site + 5u));
        std::memcpy(patch + 1, &rel, sizeof(rel));
        patch[5] = 0x89; // mov dword ptr [ebp-0x0C], eax
        patch[6] = 0x45;
        patch[7] = 0xF4;
        patch[8] = 0xEB; // jmp +0x1F -> 0x0045C1CB
        patch[9] = 0x1F;
        ok += patchBytes(site, nullptr, patch, sizeof(patch), logFn, "FrameInterp::cachedRenderer") ? 1 : 0;
    } else if (logFn) {
        logFn("skip bytes FrameInterp::cachedRenderer: byte mismatch at %p", site);
    }

    return ok;
}

void logFrameInterpExtraStats(LogFn logFn) {
    if (!logFn) return;
    logFn("waveB4 frameInterp stats: gridSuppress=%llu postRestore=%llu cachedRend=%d",
          static_cast<unsigned long long>(g_statInterpGridSuppress),
          static_cast<unsigned long long>(g_statInterpPostRestore),
          g_fiCachedRenderer ? 1 : 0);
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
    g_fiCachedRenderer = nullptr;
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
