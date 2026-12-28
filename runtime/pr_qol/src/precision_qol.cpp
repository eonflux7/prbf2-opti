#include "precision_qol.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "pr_offsets.h"

namespace prqol {

namespace {

struct Mat4f {
    float m[16];
};

struct Mat4d {
    double m[16];
};

struct ViewPrecisionSlot {
    std::atomic<uint32_t> seq{0}; // even = stable, odd = writer active
    const void* viewPtr = nullptr;
    const Mat4f* invViewPtr = nullptr;
    const Mat4f* viewProjPtr = nullptr;
    double camPos[3] = {0.0, 0.0, 0.0};
    Mat4d invViewRot{};     // pure R^T (translation = 0)
    Mat4d invView{};        // full world-to-view in double
    Mat4d proj{};           // projection in double
    Mat4f viewProjF{};      // exact float32 ViewProj written to RenderView+0xFC
    Mat4f camRelViewProjF{};// exact float32 (invViewRot * proj) computed in double
};

constexpr int kViewSlots = 4;
ViewPrecisionSlot g_viewSlots[kViewSlots];
std::atomic<uint32_t> g_nextSlot{0};

uint64_t g_wvpCamRelHits = 0;
uint64_t g_wvpStackCopyHits = 0;
uint64_t g_wvCamRelHits = 0;
uint64_t g_bmCamRelBatches = 0;
uint64_t g_bmCamRelDraws = 0;
uint64_t g_1pWeaponUnquantHits = 0;

using FnMat4Mult = Mat4f*(__thiscall*)(Mat4f* out, const Mat4f* a, const Mat4f* b);
FnMat4Mult g_origMat4Mult = nullptr;

// Unquantized 1P weapon object-space bone cache captured from Soldier::updateAnimationSystems
// right before float32 world-space multiplication (0x0061F8DE) quantizes them to 0.49mm at +/-4km.
constexpr uint32_t kMax1pWeaponBones = 16;
struct Weapon1pLocalCache {
    std::atomic<uint32_t> seq{0};
    void* objParams = nullptr; // BundledMesh + 0x34 (RaObjectParameters*)
    uint32_t boneCount = 0;
    Mat4f soldierTransform{};
    Mat4f localBones[kMax1pWeaponBones]{};
};
Weapon1pLocalCache g_1pWeaponCache;

// ---------------------------------------------------------------------------
// RaShader BundledMesh camera-relative precision state (main render thread)
// ---------------------------------------------------------------------------
using FnRaBegin         = uint32_t (__attribute__((thiscall)) *)(void* shader, void* entry);
using FnRaEnd           = void (__attribute__((thiscall)) *)(void* shader);
using FnRaApplyInstance = void (__attribute__((thiscall)) *)(void* shader, void* entry);
using FnRaApplyTemplate = void (__attribute__((thiscall)) *)(void* shader, void* entry);
using FnRaDraw          = void (__attribute__((thiscall)) *)(void* shader, void* entry);

FnRaBegin         g_origRaBegin         = nullptr;
FnRaEnd           g_origRaEnd           = nullptr;
FnRaApplyInstance g_origRaApplyInstance = nullptr;
FnRaApplyTemplate g_origRaApplyTemplate = nullptr;
FnRaDraw          g_origRaDraw          = nullptr;

void** g_raShaderConstantsPtr = nullptr;
void*  g_vtMat4               = nullptr;
void*  g_vtMatrixPointerArray = nullptr;
void*  g_vtLightRecordPtr     = nullptr;

// Active BundledMesh camera-relative batch state (begin .. end on render thread)
bool   g_bmHooksInstalled = false;
bool   g_bmCamRelActive   = false;
void*  g_bmActiveShader   = nullptr;
double g_bmCamPos[3]    = {0.0, 0.0, 0.0};
Mat4f  g_bmCamRelViewProjF{};

constexpr uint32_t kMaxBmBones = 64;

inline void mat4fToD(const Mat4f& src, Mat4d& dst) {
    for (int i = 0; i < 16; ++i) dst.m[i] = static_cast<double>(src.m[i]);
}

inline void mat4dToF(const Mat4d& src, Mat4f& dst) {
    for (int i = 0; i < 16; ++i) dst.m[i] = static_cast<float>(src.m[i]);
}

inline void mulMat4d(const Mat4d& a, const Mat4d& b, Mat4d& out) {
    for (int r = 0; r < 4; ++r) {
        const double a0 = a.m[r * 4 + 0];
        const double a1 = a.m[r * 4 + 1];
        const double a2 = a.m[r * 4 + 2];
        const double a3 = a.m[r * 4 + 3];
        out.m[r * 4 + 0] = a0 * b.m[0] + a1 * b.m[4] + a2 * b.m[8]  + a3 * b.m[12];
        out.m[r * 4 + 1] = a0 * b.m[1] + a1 * b.m[5] + a2 * b.m[9]  + a3 * b.m[13];
        out.m[r * 4 + 2] = a0 * b.m[2] + a1 * b.m[6] + a2 * b.m[10] + a3 * b.m[14];
        out.m[r * 4 + 3] = a0 * b.m[3] + a1 * b.m[7] + a2 * b.m[11] + a3 * b.m[15];
    }
}

// Compute rigid inverse of camera-to-world matrix `view` in 64-bit double.
inline void computeRigidInverseD(const Mat4f& view,
                                 double outCamPos[3],
                                 Mat4d& outInvRot,
                                 Mat4d& outInvView) {
    const double r00 = static_cast<double>(view.m[0]);
    const double r01 = static_cast<double>(view.m[1]);
    const double r02 = static_cast<double>(view.m[2]);

    const double r10 = static_cast<double>(view.m[4]);
    const double r11 = static_cast<double>(view.m[5]);
    const double r12 = static_cast<double>(view.m[6]);

    const double r20 = static_cast<double>(view.m[8]);
    const double r21 = static_cast<double>(view.m[9]);
    const double r22 = static_cast<double>(view.m[10]);

    const double px = static_cast<double>(view.m[12]);
    const double py = static_cast<double>(view.m[13]);
    const double pz = static_cast<double>(view.m[14]);

    outCamPos[0] = px;
    outCamPos[1] = py;
    outCamPos[2] = pz;

    // Transpose upper 3x3
    outInvRot.m[0]  = r00; outInvRot.m[1]  = r10; outInvRot.m[2]  = r20; outInvRot.m[3]  = 0.0;
    outInvRot.m[4]  = r01; outInvRot.m[5]  = r11; outInvRot.m[6]  = r21; outInvRot.m[7]  = 0.0;
    outInvRot.m[8]  = r02; outInvRot.m[9]  = r12; outInvRot.m[10] = r22; outInvRot.m[11] = 0.0;
    outInvRot.m[12] = 0.0; outInvRot.m[13] = 0.0; outInvRot.m[14] = 0.0; outInvRot.m[15] = 1.0;

    outInvView = outInvRot;
    outInvView.m[12] = -(px * r00 + py * r01 + pz * r02);
    outInvView.m[13] = -(px * r10 + py * r11 + pz * r12);
    outInvView.m[14] = -(px * r20 + py * r21 + pz * r22);
    outInvView.m[15] = 1.0;
}

ViewPrecisionSlot* findOrAllocSlot(const void* viewPtr) {
    for (int i = 0; i < kViewSlots; ++i) {
        if (g_viewSlots[i].viewPtr == viewPtr) return &g_viewSlots[i];
    }
    for (int i = 0; i < kViewSlots; ++i) {
        if (g_viewSlots[i].viewPtr == nullptr) return &g_viewSlots[i];
    }
    uint32_t idx = g_nextSlot.fetch_add(1, std::memory_order_relaxed) % kViewSlots;
    return &g_viewSlots[idx];
}

// RenderView::getInverseViewMatrixPtr (RendDX9.dll 0x101C2E80)
//   +0x3C: m_matrix[0] (camera-to-world)
//   +0x7C: m_matrix[1] (inverseView)
//   +0x424: m_state424 (bit 0 = inverseView dirty)
Mat4f* __fastcall hookGetInverseViewMatrixPtr(void* thisPtr, void* /*edx*/) {
    auto* self = static_cast<uint8_t*>(thisPtr);
    auto* state424 = reinterpret_cast<uint32_t*>(self + 0x424);
    auto* invViewF = reinterpret_cast<Mat4f*>(self + 0x7C);

    if ((*state424 & 1u) != 0) {
        const auto* viewF = reinterpret_cast<const Mat4f*>(self + 0x3C);
        double camPos[3];
        Mat4d invRotD{}, invViewD{};
        computeRigidInverseD(*viewF, camPos, invRotD, invViewD);
        mat4dToF(invViewD, *invViewF);
        *state424 &= ~1u;

        ViewPrecisionSlot* slot = findOrAllocSlot(thisPtr);
        uint32_t s = slot->seq.load(std::memory_order_relaxed);
        slot->seq.store(s + 1, std::memory_order_release);
        if (slot->viewPtr != thisPtr) {
            slot->viewProjPtr = nullptr;
            slot->proj = {};
            slot->viewProjF = {};
            slot->camRelViewProjF = {};
        }
        slot->viewPtr = thisPtr;
        slot->invViewPtr = invViewF;
        slot->camPos[0] = camPos[0];
        slot->camPos[1] = camPos[1];
        slot->camPos[2] = camPos[2];
        slot->invViewRot = invRotD;
        slot->invView = invViewD;
        slot->seq.store(s + 2, std::memory_order_release);
    }

    return invViewF;
}

// RenderView::getViewProjectionMatrixPtr (RendDX9.dll 0x101C2EE0)
//   +0xFC:  m_matrix[3] (viewProj)
//   +0x42C: m_dirty42C
Mat4f* __fastcall hookGetViewProjectionMatrixPtr(void* thisPtr, void* /*edx*/) {
    auto* self = static_cast<uint8_t*>(thisPtr);
    uint8_t* dirty42C = self + 0x42C;
    auto* viewProjF = reinterpret_cast<Mat4f*>(self + 0xFC);

    if (*dirty42C != 0) {
        auto** vt = *reinterpret_cast<void***>(thisPtr);
        using FnGetMat = Mat4f*(__thiscall*)(void*);
        // Match retail virtual call order: projection (+0x6C) then inverseView (+0x68)
        const Mat4f* projF = reinterpret_cast<FnGetMat>(vt[0x6C / 4])(thisPtr);
        const Mat4f* invViewF = reinterpret_cast<FnGetMat>(vt[0x68 / 4])(thisPtr);
        const auto* viewF = reinterpret_cast<const Mat4f*>(self + 0x3C);

        double camPos[3];
        Mat4d invRotD{}, invViewD{}, projD{}, viewProjD{}, camRelVpD{};
        computeRigidInverseD(*viewF, camPos, invRotD, invViewD);
        mat4fToD(*projF, projD);
        mulMat4d(invViewD, projD, viewProjD);
        mulMat4d(invRotD, projD, camRelVpD);
        mat4dToF(viewProjD, *viewProjF);
        *dirty42C = 0;

        Mat4f camRelVpF{};
        mat4dToF(camRelVpD, camRelVpF);

        ViewPrecisionSlot* slot = findOrAllocSlot(thisPtr);
        uint32_t s = slot->seq.load(std::memory_order_relaxed);
        slot->seq.store(s + 1, std::memory_order_release);
        slot->viewPtr = thisPtr;
        slot->invViewPtr = invViewF;
        slot->viewProjPtr = viewProjF;
        slot->camPos[0] = camPos[0];
        slot->camPos[1] = camPos[1];
        slot->camPos[2] = camPos[2];
        slot->invViewRot = invRotD;
        slot->invView = invViewD;
        slot->proj = projD;
        slot->viewProjF = *viewProjF;
        slot->camRelViewProjF = camRelVpF;
        slot->seq.store(s + 2, std::memory_order_release);
    }

    return viewProjF;
}

// Mat4::mult (RendDX9.dll 0x10078120): Mat4* __thiscall(Mat4* out, const Mat4* a, const Mat4* b)
// Eliminates float32 catastrophic cancellation at +/-4096m map borders by computing
// camera-relative (World - camPos) * invViewRot * Proj in 64-bit double whenever `b` is
// an active RenderView's ViewProj or InverseView matrix.
Mat4f* __fastcall hookMat4Mult(Mat4f* out, void* /*edx*/, const Mat4f* a, const Mat4f* b) {
    // Lock-free seqlock lookup across active RenderViews (4 pointer compares)
    for (int i = 0; i < kViewSlots; ++i) {
        const ViewPrecisionSlot& slot = g_viewSlots[i];
        uint32_t s1 = slot.seq.load(std::memory_order_acquire);
        if ((s1 & 1u) != 0) continue;

        const bool isVP = (slot.viewProjPtr == b);
        const bool isIV = (!isVP && slot.invViewPtr == b);
        if (!isVP && !isIV) continue;

        const bool isAffine = (a->m[3] == 0.0f && a->m[7] == 0.0f &&
                               a->m[11] == 0.0f && a->m[15] == 1.0f);

        double camPos[3] = {0.0, 0.0, 0.0};
        Mat4d invRotD{};
        Mat4d invViewD{};
        Mat4d projD{};
        if (isAffine) {
            camPos[0] = slot.camPos[0];
            camPos[1] = slot.camPos[1];
            camPos[2] = slot.camPos[2];
            invRotD = slot.invViewRot;
        } else {
            invViewD = slot.invView;
        }
        if (isVP) {
            projD = slot.proj;
        }

        uint32_t s2 = slot.seq.load(std::memory_order_acquire);
        if (s1 != s2) continue;

        Mat4d aD{};
        mat4fToD(*a, aD);

        Mat4d wvD{};
        if (isAffine) {
            // Subtract camera world position in double BEFORE rotation/projection:
            // eliminates +/-4096m catastrophic cancellation for 1P weapons, scopes & meshes!
            aD.m[12] -= camPos[0];
            aD.m[13] -= camPos[1];
            aD.m[14] -= camPos[2];
            mulMat4d(aD, invRotD, wvD);
        } else {
            mulMat4d(aD, invViewD, wvD);
        }

        if (isVP) {
            Mat4d wvpD{};
            mulMat4d(wvD, projD, wvpD);
            mat4dToF(wvpD, *out);
            ++g_wvpCamRelHits;
        } else {
            mat4dToF(wvD, *out);
            ++g_wvCamRelHits;
        }
        return out;
    }

    // Fallback value-match for callers that copy RenderView::getViewProjectionMatrixPtr()
    // onto the local stack before calling Mat4::mult (e.g., RoadCompiledRenderer 0x10145143).
    const bool isAffineA = (a->m[3] == 0.0f && a->m[7] == 0.0f &&
                            a->m[11] == 0.0f && a->m[15] == 1.0f);
    if (isAffineA) {
        for (int i = 0; i < kViewSlots; ++i) {
            const ViewPrecisionSlot& slot = g_viewSlots[i];
            uint32_t s1 = slot.seq.load(std::memory_order_acquire);
            if ((s1 & 1u) != 0 || !slot.viewProjPtr) continue;

            if (b->m[15] != slot.viewProjF.m[15] || b->m[14] != slot.viewProjF.m[14]) continue;
            if (std::memcmp(b, &slot.viewProjF, sizeof(Mat4f)) != 0) continue;

            double camPos[3] = {slot.camPos[0], slot.camPos[1], slot.camPos[2]};
            Mat4d invRotD = slot.invViewRot;
            Mat4d projD = slot.proj;

            uint32_t s2 = slot.seq.load(std::memory_order_acquire);
            if (s1 != s2) continue;

            Mat4d aD{}, wvD{}, wvpD{};
            mat4fToD(*a, aD);
            aD.m[12] -= camPos[0];
            aD.m[13] -= camPos[1];
            aD.m[14] -= camPos[2];
            mulMat4d(aD, invRotD, wvD);
            mulMat4d(wvD, projD, wvpD);
            mat4dToF(wvpD, *out);
            ++g_wvpStackCopyHits;
            return out;
        }
    }

    // General non-hit fallback: call retail float32 Mat4::mult via trampoline
    if (g_origMat4Mult) {
        return g_origMat4Mult(out, a, b);
    }
    Mat4d aD{}, bD{}, resD{};
    mat4fToD(*a, aD);
    mat4fToD(*b, bD);
    mulMat4d(aD, bD, resD);
    mat4dToF(resD, *out);
    return out;
}

// ---------------------------------------------------------------------------
// BundledMesh (1P weapon / cockpit / vehicles) camera-relative RaShader hooks
// ---------------------------------------------------------------------------
// BundledMesh does NOT compute WorldViewProjection on CPU: rashaderbm.fx does
//   WorldPos = mul(ObjectPos, GeomBones[i]);  HPos = mul(WorldPos, ViewProjection);
// on the GPU in float32, causing 0.5-2mm wobble on 1P weapons at +/-4096m borders.
//
// We shift GeomBones, ViewProjection, WorldSpaceCamPos, HemiMapConstants,
// ShadowProjMat/ShadowOccProjMat/ShadowTrapMat, and Lights[0].pos consistently
// by -camPos in 64-bit double for the duration of each RaShaderBM begin/apply/draw
// call, then immediately restore every mutated block so SkinnedMesh (1P hands),
// StaticMesh, and pr_opti.dll stay 100% untouched and exact.

inline void shiftRow3ByCamPos(const Mat4f& src, const double camPos[3], Mat4f& dst) {
    dst = src;
    for (int c = 0; c < 4; ++c) {
        const double v = camPos[0] * static_cast<double>(src.m[0 + c]) +
                         camPos[1] * static_cast<double>(src.m[4 + c]) +
                         camPos[2] * static_cast<double>(src.m[8 + c]) +
                         static_cast<double>(src.m[12 + c]);
        dst.m[12 + c] = static_cast<float>(v);
    }
}

bool matchBundledMeshViewSlot(void* entry, double outCamPos[3], Mat4f& outCamRelVpF) {
    if (!entry || !g_raShaderConstantsPtr || !*g_raShaderConstantsPtr) return false;
    auto* entryBytes = static_cast<uint8_t*>(entry);
    auto* objParams = *reinterpret_cast<uint8_t**>(entryBytes + 0x118);
    if (!objParams) return false;

    // Verify this object block actually has BundledMesh GeomBones + ViewProjection holders
    void* vpVptr = *reinterpret_cast<void**>(objParams + 0x04C);
    void* gbVptr = *reinterpret_cast<void**>(objParams + 0x1A0);
    if (vpVptr != g_vtMat4 || gbVptr != g_vtMatrixPointerArray) return false;

    uintptr_t bonePtrs = *reinterpret_cast<uintptr_t*>(objParams + 0x1A4);
    uint32_t boneCount = *reinterpret_cast<uint32_t*>(objParams + 0x1A8);
    if (bonePtrs == 0 || boneCount == 0 || boneCount > kMaxBmBones) return false;

    const auto* entryVp = reinterpret_cast<const Mat4f*>(objParams + 0x050);

    // Read global WorldSpaceCamPos (RaShaderConstants + 96) to ensure we only match
    // main-world / 1P-weapon views (never reflection/envmap/shadow views).
    auto* rc = static_cast<uint8_t*>(*g_raShaderConstantsPtr);
    const auto* worldCam = reinterpret_cast<const float*>(rc + 96);

    for (int i = 0; i < kViewSlots; ++i) {
        const ViewPrecisionSlot& slot = g_viewSlots[i];
        uint32_t s1 = slot.seq.load(std::memory_order_acquire);
        if ((s1 & 1u) != 0 || !slot.viewProjPtr) continue;

        if (std::memcmp(entryVp, &slot.viewProjF, sizeof(Mat4f)) != 0) continue;

        double cp[3] = {slot.camPos[0], slot.camPos[1], slot.camPos[2]};
        Mat4f crVp = slot.camRelViewProjF;

        uint32_t s2 = slot.seq.load(std::memory_order_acquire);
        if (s1 != s2) continue;

        // Only bother shifting when > 16m away from map origin
        if (cp[0] * cp[0] + cp[1] * cp[1] + cp[2] * cp[2] <= 256.0) return false;

        // Confirm WorldSpaceCamPos agrees with this RenderView's camera position
        if (std::fabs(cp[0] - static_cast<double>(worldCam[0])) > 1.0 ||
            std::fabs(cp[1] - static_cast<double>(worldCam[1])) > 1.0 ||
            std::fabs(cp[2] - static_cast<double>(worldCam[2])) > 1.0) {
            return false;
        }

        outCamPos[0] = cp[0];
        outCamPos[1] = cp[1];
        outCamPos[2] = cp[2];
        outCamRelVpF = crVp;
        return true;
    }
    return false;
}

// Temporarily shifts global RaShaderConstants (WorldSpaceCamPos, HemiMapConstants) and
// optionally entry->objectParameters->viewProjection, restoring all on scope exit.
struct ScopedBmGlobalShift {
    uint8_t* rc = nullptr;
    uint8_t* objParams = nullptr;
    float origCamPos[3] = {};
    float origHemiXY[2] = {};
    Mat4f origViewProj{};
    bool patchedRc = false;
    bool patchedVp = false;

    ScopedBmGlobalShift(void* entry, const double camPos[3], const Mat4f& camRelVp) {
        if (g_raShaderConstantsPtr && *g_raShaderConstantsPtr) {
            rc = static_cast<uint8_t*>(*g_raShaderConstantsPtr);
            auto* wCam = reinterpret_cast<float*>(rc + 96);
            auto* hemi = reinterpret_cast<float*>(rc + 320);
            origCamPos[0] = wCam[0];
            origCamPos[1] = wCam[1];
            origCamPos[2] = wCam[2];
            origHemiXY[0] = hemi[0];
            origHemiXY[1] = hemi[1];

            // WorldPos' = WorldPos - camPos => WorldSpaceCamPos' = (0, 0, 0)
            wCam[0] = 0.0f;
            wCam[1] = 0.0f;
            wCam[2] = 0.0f;
            // RPixel_GetHemiTex uses (WorldPos.xz - HemiMapConstants.xy) / size
            hemi[0] = static_cast<float>(static_cast<double>(origHemiXY[0]) - camPos[0]);
            hemi[1] = static_cast<float>(static_cast<double>(origHemiXY[1]) - camPos[2]);
            patchedRc = true;
        }
        if (entry) {
            auto* entryBytes = static_cast<uint8_t*>(entry);
            objParams = *reinterpret_cast<uint8_t**>(entryBytes + 0x118);
            if (objParams && *reinterpret_cast<void**>(objParams + 0x04C) == g_vtMat4) {
                auto* vp = reinterpret_cast<Mat4f*>(objParams + 0x050);
                origViewProj = *vp;
                *vp = camRelVp;
                patchedVp = true;
            }
        }
    }

    ~ScopedBmGlobalShift() {
        if (patchedVp && objParams) {
            *reinterpret_cast<Mat4f*>(objParams + 0x050) = origViewProj;
        }
        if (patchedRc && rc) {
            auto* wCam = reinterpret_cast<float*>(rc + 96);
            auto* hemi = reinterpret_cast<float*>(rc + 320);
            wCam[0] = origCamPos[0];
            wCam[1] = origCamPos[1];
            wCam[2] = origCamPos[2];
            hemi[0] = origHemiXY[0];
            hemi[1] = origHemiXY[1];
        }
    }
};

// Temporarily shifts per-instance BundledMesh GeomBones, Shadow matrices, Lights[0].pos,
// plus global constants, restoring everything unconditionally on scope exit.
struct ScopedBmInstanceShift {
    ScopedBmGlobalShift globalGuard;
    uint8_t* objParams = nullptr;
    uintptr_t origBonePtrs = 0;
    Mat4f origShadowProj{};
    Mat4f origShadowOcc{};
    Mat4f origShadowTrap{};
    bool patchedBones = false;
    bool patchedShadows = false;

    float* lightPosPtr = nullptr;
    float origLightPos[3] = {};
    bool patchedLight = false;

    Mat4f shiftedBones[kMaxBmBones];
    const Mat4f* shiftedBonePtrs[kMaxBmBones];

    ScopedBmInstanceShift(void* entry, const double camPos[3], const Mat4f& camRelVp)
        : globalGuard(entry, camPos, camRelVp) {
        if (!entry) return;
        auto* entryBytes = static_cast<uint8_t*>(entry);
        objParams = *reinterpret_cast<uint8_t**>(entryBytes + 0x118);
        if (objParams && *reinterpret_cast<void**>(objParams + 0x1A0) == g_vtMatrixPointerArray) {
            origBonePtrs = *reinterpret_cast<uintptr_t*>(objParams + 0x1A4);
            uint32_t count = *reinterpret_cast<uint32_t*>(objParams + 0x1A8);
            if (origBonePtrs != 0 && count > 0 && count <= kMaxBmBones) {
                const auto** srcPtrs = reinterpret_cast<const Mat4f**>(origBonePtrs);

                // Fast check: if this BundledMesh is the local 1P weapon captured before
                // Soldier::updateAnimationSystems multiplied its object-space bones by
                // soldierTransform in float32, compute localBone[i] * (soldierTransform - camPos)
                // in 64-bit double — eliminating the 0.49mm positional snapping at +/-4096m!
                bool usedUnquant1p = false;
                uint32_t wSeq1 = g_1pWeaponCache.seq.load(std::memory_order_acquire);
                if ((wSeq1 & 1u) == 0 && g_1pWeaponCache.objParams == objParams &&
                    g_1pWeaponCache.boneCount > 0 && srcPtrs[0] != nullptr) {
                    Mat4f cacheSoldier = g_1pWeaponCache.soldierTransform;
                    uint32_t cacheCount = g_1pWeaponCache.boneCount;
                    Mat4f cacheLocal[kMax1pWeaponBones];
                    const uint32_t copyN = cacheCount < kMax1pWeaponBones ? cacheCount : kMax1pWeaponBones;
                    std::memcpy(cacheLocal, g_1pWeaponCache.localBones, copyN * sizeof(Mat4f));
                    uint32_t wSeq2 = g_1pWeaponCache.seq.load(std::memory_order_acquire);

                    if (wSeq1 == wSeq2) {
                        Mat4d soldierCamRelD{};
                        mat4fToD(cacheSoldier, soldierCamRelD);
                        soldierCamRelD.m[12] -= camPos[0];
                        soldierCamRelD.m[13] -= camPos[1];
                        soldierCamRelD.m[14] -= camPos[2];

                        Mat4d local0D{}, camRel0D{};
                        mat4fToD(cacheLocal[0], local0D);
                        mulMat4d(local0D, soldierCamRelD, camRel0D);

                        // Sanity check: unquantized part 0 must match quantized world part 0 within 5cm
                        const double qx = static_cast<double>(srcPtrs[0]->m[12]) - camPos[0];
                        const double qy = static_cast<double>(srcPtrs[0]->m[13]) - camPos[1];
                        const double qz = static_cast<double>(srcPtrs[0]->m[14]) - camPos[2];
                        if (std::fabs(camRel0D.m[12] - qx) < 0.05 &&
                            std::fabs(camRel0D.m[13] - qy) < 0.05 &&
                            std::fabs(camRel0D.m[14] - qz) < 0.05) {
                            mat4dToF(camRel0D, shiftedBones[0]);
                            shiftedBonePtrs[0] = &shiftedBones[0];
                            for (uint32_t i = 1; i < count; ++i) {
                                if (i < copyN) {
                                    Mat4d locD{}, crD{};
                                    mat4fToD(cacheLocal[i], locD);
                                    mulMat4d(locD, soldierCamRelD, crD);
                                    mat4dToF(crD, shiftedBones[i]);
                                    shiftedBonePtrs[i] = &shiftedBones[i];
                                } else if (srcPtrs[i]) {
                                    shiftedBones[i] = *srcPtrs[i];
                                    shiftedBones[i].m[12] = static_cast<float>(static_cast<double>(srcPtrs[i]->m[12]) - camPos[0]);
                                    shiftedBones[i].m[13] = static_cast<float>(static_cast<double>(srcPtrs[i]->m[13]) - camPos[1]);
                                    shiftedBones[i].m[14] = static_cast<float>(static_cast<double>(srcPtrs[i]->m[14]) - camPos[2]);
                                    shiftedBonePtrs[i] = &shiftedBones[i];
                                } else {
                                    shiftedBonePtrs[i] = nullptr;
                                }
                            }
                            usedUnquant1p = true;
                            ++g_1pWeaponUnquantHits;
                        }
                    }
                }

                if (!usedUnquant1p) {
                    for (uint32_t i = 0; i < count; ++i) {
                        if (srcPtrs[i]) {
                            shiftedBones[i] = *srcPtrs[i];
                            shiftedBones[i].m[12] = static_cast<float>(static_cast<double>(srcPtrs[i]->m[12]) - camPos[0]);
                            shiftedBones[i].m[13] = static_cast<float>(static_cast<double>(srcPtrs[i]->m[13]) - camPos[1]);
                            shiftedBones[i].m[14] = static_cast<float>(static_cast<double>(srcPtrs[i]->m[14]) - camPos[2]);
                            shiftedBonePtrs[i] = &shiftedBones[i];
                        } else {
                            shiftedBonePtrs[i] = nullptr;
                        }
                    }
                }
                *reinterpret_cast<uintptr_t*>(objParams + 0x1A4) = reinterpret_cast<uintptr_t>(shiftedBonePtrs);
                patchedBones = true;
            }
        }

        if (objParams &&
            *reinterpret_cast<void**>(objParams + 0x0D4) == g_vtMat4 &&
            *reinterpret_cast<void**>(objParams + 0x118) == g_vtMat4 &&
            *reinterpret_cast<void**>(objParams + 0x15C) == g_vtMat4) {
            auto* sp = reinterpret_cast<Mat4f*>(objParams + 0x0D8);
            auto* so = reinterpret_cast<Mat4f*>(objParams + 0x11C);
            auto* st = reinterpret_cast<Mat4f*>(objParams + 0x160);
            origShadowProj = *sp;
            origShadowOcc  = *so;
            origShadowTrap = *st;
            shiftRow3ByCamPos(origShadowProj, camPos, *sp);
            shiftRow3ByCamPos(origShadowOcc,  camPos, *so);
            shiftRow3ByCamPos(origShadowTrap, camPos, *st);
            patchedShadows = true;
        }

        // Shift point-light position Lights[0].pos (entry->lightArray at +0x11C, lights holder at +0x124)
        if (*reinterpret_cast<void**>(entryBytes + 0x124) == g_vtLightRecordPtr) {
            auto* lightRec = *reinterpret_cast<float**>(entryBytes + 0x128);
            if (lightRec) {
                lightPosPtr = lightRec;
                origLightPos[0] = lightRec[0];
                origLightPos[1] = lightRec[1];
                origLightPos[2] = lightRec[2];
                lightRec[0] = static_cast<float>(static_cast<double>(origLightPos[0]) - camPos[0]);
                lightRec[1] = static_cast<float>(static_cast<double>(origLightPos[1]) - camPos[1]);
                lightRec[2] = static_cast<float>(static_cast<double>(origLightPos[2]) - camPos[2]);
                patchedLight = true;
            }
        }
    }

    ~ScopedBmInstanceShift() {
        if (patchedLight && lightPosPtr) {
            lightPosPtr[0] = origLightPos[0];
            lightPosPtr[1] = origLightPos[1];
            lightPosPtr[2] = origLightPos[2];
        }
        if (patchedShadows && objParams) {
            *reinterpret_cast<Mat4f*>(objParams + 0x0D8) = origShadowProj;
            *reinterpret_cast<Mat4f*>(objParams + 0x11C) = origShadowOcc;
            *reinterpret_cast<Mat4f*>(objParams + 0x160) = origShadowTrap;
        }
        if (patchedBones && objParams) {
            *reinterpret_cast<uintptr_t*>(objParams + 0x1A4) = origBonePtrs;
        }
    }
};

uint32_t __attribute__((thiscall)) hookRaShaderBegin(void* shader, void* entry) {
    g_bmCamRelActive = false;
    g_bmActiveShader = nullptr;

    double camPos[3] = {0.0, 0.0, 0.0};
    Mat4f camRelVp{};
    if (matchBundledMeshViewSlot(entry, camPos, camRelVp)) {
        g_bmCamRelActive = true;
        g_bmActiveShader = shader;
        g_bmCamPos[0] = camPos[0];
        g_bmCamPos[1] = camPos[1];
        g_bmCamPos[2] = camPos[2];
        g_bmCamRelViewProjF = camRelVp;
        ++g_bmCamRelBatches;

        ScopedBmGlobalShift guard(entry, g_bmCamPos, g_bmCamRelViewProjF);
        uint32_t passes = g_origRaBegin(shader, entry);
        if (passes == 0) {
            g_bmCamRelActive = false;
            g_bmActiveShader = nullptr;
        }
        return passes;
    }

    return g_origRaBegin(shader, entry);
}

void __attribute__((thiscall)) hookRaShaderEnd(void* shader) {
    g_bmCamRelActive = false;
    g_bmActiveShader = nullptr;
    g_origRaEnd(shader);
}

void __attribute__((thiscall)) hookRaShaderApplyTemplate(void* shader, void* entry) {
    if (g_bmCamRelActive && shader == g_bmActiveShader) {
        ScopedBmGlobalShift guard(entry, g_bmCamPos, g_bmCamRelViewProjF);
        g_origRaApplyTemplate(shader, entry);
        return;
    }
    g_origRaApplyTemplate(shader, entry);
}

void __attribute__((thiscall)) hookRaShaderApplyInstance(void* shader, void* entry) {
    if (g_bmCamRelActive && shader == g_bmActiveShader) {
        ScopedBmInstanceShift guard(entry, g_bmCamPos, g_bmCamRelViewProjF);
        g_origRaApplyInstance(shader, entry);
        return;
    }
    g_origRaApplyInstance(shader, entry);
}

void __attribute__((thiscall)) hookRaShaderDraw(void* shader, void* entry) {
    if (g_bmCamRelActive && shader == g_bmActiveShader) {
        ++g_bmCamRelDraws;
        ScopedBmInstanceShift guard(entry, g_bmCamPos, g_bmCamRelViewProjF);
        g_origRaDraw(shader, entry);
        return;
    }
    g_origRaDraw(shader, entry);
}

bool chainRaVtableSlot(void** vtbl, int slotIdx, void* replacement, void** outOrig) {
    DWORD oldProt = 0;
    if (!VirtualProtect(&vtbl[slotIdx], sizeof(void*), PAGE_READWRITE, &oldProt)) {
        return false;
    }
    *outOrig = vtbl[slotIdx];
    vtbl[slotIdx] = replacement;
    VirtualProtect(&vtbl[slotIdx], sizeof(void*), oldProt, &oldProt);
    return true;
}

bool installBundledMeshCamRelHooks(uintptr_t rendBase) {
    using namespace proffsets::renddx9;
    g_raShaderConstantsPtr = reinterpret_cast<void**>(rendBase + kGlobal_RaShaderConstants);
    g_vtMat4               = reinterpret_cast<void*>(rendBase + kVtable_RaParam_Mat4);
    g_vtMatrixPointerArray = reinterpret_cast<void*>(rendBase + kVtable_RaParam_MatrixPointerArray);
    g_vtLightRecordPtr     = reinterpret_cast<void*>(rendBase + kVtable_RaParam_LightRecordPtr);

    void** vtbl = reinterpret_cast<void**>(rendBase + kVtable_RaShader);
    void* origBegin = nullptr;
    void* origEnd   = nullptr;
    void* origInst  = nullptr;
    void* origTmpl  = nullptr;
    void* origDraw  = nullptr;

    // Chain on top of either retail RendDX9.dll OR pr_opti.dll's already-installed RaShader hooks.
    bool ok = true;
    ok = ok && chainRaVtableSlot(vtbl, kSlot_RaShader_Begin,         reinterpret_cast<void*>(&hookRaShaderBegin),         &origBegin);
    ok = ok && chainRaVtableSlot(vtbl, kSlot_RaShader_End,           reinterpret_cast<void*>(&hookRaShaderEnd),           &origEnd);
    ok = ok && chainRaVtableSlot(vtbl, kSlot_RaShader_ApplyInstance, reinterpret_cast<void*>(&hookRaShaderApplyInstance), &origInst);
    ok = ok && chainRaVtableSlot(vtbl, kSlot_RaShader_ApplyTemplate, reinterpret_cast<void*>(&hookRaShaderApplyTemplate), &origTmpl);
    ok = ok && chainRaVtableSlot(vtbl, kSlot_RaShader_Draw,          reinterpret_cast<void*>(&hookRaShaderDraw),          &origDraw);

    g_origRaBegin         = reinterpret_cast<FnRaBegin>(origBegin);
    g_origRaEnd           = reinterpret_cast<FnRaEnd>(origEnd);
    g_origRaApplyInstance = reinterpret_cast<FnRaApplyInstance>(origInst);
    g_origRaApplyTemplate = reinterpret_cast<FnRaApplyTemplate>(origTmpl);
    g_origRaDraw          = reinterpret_cast<FnRaDraw>(origDraw);
    g_bmHooksInstalled    = ok;
    return ok;
}

void __stdcall capture1pWeaponBones(void* skeleton, const Mat4f* soldierTransform, void* weaponGeometry) {
    if (!skeleton || !soldierTransform || !weaponGeometry) return;
    auto* skelBytes = static_cast<uint8_t*>(skeleton);
    const auto* transforms = *reinterpret_cast<const Mat4f* const*>(skelBytes + 0x10);
    const int32_t totalBones = *reinterpret_cast<const int32_t*>(skelBytes + 0x14);
    if (!transforms || totalBones <= 54 || totalBones > 256) return;

    uint32_t count = static_cast<uint32_t>(totalBones - 54);
    if (count > kMax1pWeaponBones) count = kMax1pWeaponBones;

    uint32_t s = g_1pWeaponCache.seq.load(std::memory_order_relaxed);
    g_1pWeaponCache.seq.store(s + 1, std::memory_order_release);
    g_1pWeaponCache.objParams = static_cast<uint8_t*>(weaponGeometry) + 0x34; // BundledMesh::m_parameters
    g_1pWeaponCache.boneCount = count;
    g_1pWeaponCache.soldierTransform = *soldierTransform;
    std::memcpy(g_1pWeaponCache.localBones, transforms + 54, count * sizeof(Mat4f));
    g_1pWeaponCache.seq.store(s + 2, std::memory_order_release);
}

bool install1pWeaponBoneCaptureHook(uintptr_t exeBase) {
    if (!exeBase) return false;
    // 0x0061F8DE: 8B 86 B8 02 00 00 (mov eax, [esi+0x2B8])
    static const uint8_t kExpected[6] = {0x8B, 0x86, 0xB8, 0x02, 0x00, 0x00};
    uint8_t* site = reinterpret_cast<uint8_t*>(exeBase + proffsets::exe::kPatch_Soldier_1pWeaponBones);
    if (!verifyBytes(site, kExpected, sizeof(kExpected))) {
        return false;
    }

    uint8_t* stub = static_cast<uint8_t*>(
        VirtualAlloc(nullptr, 256, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!stub) return false;

    // Emit stub saving GPRs, EFLAGS, AND XMM0..XMM7 so GCC SSE2 codegen in capture1pWeaponBones
    // can never clobber live XMM registers across this mid-function hook.
    uint8_t code[160];
    size_t p = 0;
    // mov eax, [esi+0x2B8]
    std::memcpy(code + p, kExpected, 6); p += 6;
    // test eax, eax
    code[p++] = 0x85; code[p++] = 0xC0;
    // jnz rel32 (patched below)
    code[p++] = 0x0F; code[p++] = 0x85;
    const size_t jnzDispPos = p;
    p += 4;
    // pushad; pushfd
    code[p++] = 0x60;
    code[p++] = 0x9C;
    // sub esp, 0x80 (128 bytes for XMM0..XMM7)
    code[p++] = 0x81; code[p++] = 0xEC; code[p++] = 0x80; code[p++] = 0x00; code[p++] = 0x00; code[p++] = 0x00;
    // movdqu [esp + i*16], xmm{i}
    for (uint8_t i = 0; i < 8; ++i) {
        code[p++] = 0xF3; code[p++] = 0x0F; code[p++] = 0x7F;
        if (i == 0) {
            code[p++] = 0x04; code[p++] = 0x24;
        } else {
            code[p++] = static_cast<uint8_t>(0x44u | (i << 3));
            code[p++] = 0x24;
            code[p++] = static_cast<uint8_t>(i * 16u);
        }
    }
    // push ebx; push [ebp-8]; push [ebp-4]
    code[p++] = 0x53;
    code[p++] = 0xFF; code[p++] = 0x75; code[p++] = 0xF8;
    code[p++] = 0xFF; code[p++] = 0x75; code[p++] = 0xFC;
    // call capture1pWeaponBones (__stdcall)
    code[p++] = 0xE8;
    const int32_t callRel = static_cast<int32_t>(
        reinterpret_cast<uintptr_t>(&capture1pWeaponBones) -
        (reinterpret_cast<uintptr_t>(stub) + p + 4));
    std::memcpy(code + p, &callRel, 4); p += 4;
    // movdqu xmm{i}, [esp + i*16]
    for (uint8_t i = 0; i < 8; ++i) {
        code[p++] = 0xF3; code[p++] = 0x0F; code[p++] = 0x6F;
        if (i == 0) {
            code[p++] = 0x04; code[p++] = 0x24;
        } else {
            code[p++] = static_cast<uint8_t>(0x44u | (i << 3));
            code[p++] = 0x24;
            code[p++] = static_cast<uint8_t>(i * 16u);
        }
    }
    // add esp, 0x80
    code[p++] = 0x81; code[p++] = 0xC4; code[p++] = 0x80; code[p++] = 0x00; code[p++] = 0x00; code[p++] = 0x00;
    // popfd; popad
    code[p++] = 0x9D;
    code[p++] = 0x61;
    // Patch jnz rel32 target to jump right here (jmp site + 6)
    const int32_t jnzRel = static_cast<int32_t>(p - (jnzDispPos + 4));
    std::memcpy(code + jnzDispPos, &jnzRel, 4);
    // jmp site + 6
    code[p++] = 0xE9;
    const int32_t jmpRel = static_cast<int32_t>(
        (reinterpret_cast<uintptr_t>(site) + 6) -
        (reinterpret_cast<uintptr_t>(stub) + p + 4));
    std::memcpy(code + p, &jmpRel, 4); p += 4;

    std::memcpy(stub, code, p);
    FlushInstructionCache(GetCurrentProcess(), stub, p);

    if (!patchJump(site, stub, 6)) {
        VirtualFree(stub, 0, MEM_RELEASE);
        return false;
    }
    return true;
}

} // namespace

void installPrecisionQol(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    if (!rendBase || !cfg.fixLargeMapJitter) return;

    // 1. RenderView::getInverseViewMatrixPtr (0x101C2E80): 56 8B F1 F6 86 24 04 00 00 01
    static const uint8_t kExpInvView[10] = {0x56, 0x8B, 0xF1, 0xF6, 0x86, 0x24, 0x04, 0x00, 0x00, 0x01};
    // 2. RenderView::getViewProjectionMatrixPtr (0x101C2EE0): 56 8B F1 80 BE 2C 04 00 00 00
    static const uint8_t kExpViewProj[10] = {0x56, 0x8B, 0xF1, 0x80, 0xBE, 0x2C, 0x04, 0x00, 0x00, 0x00};
    // 3. Mat4::mult (0x10078120): 55 8B EC 8B 55 0C
    static const uint8_t kExpMat4Mult[6] = {0x55, 0x8B, 0xEC, 0x8B, 0x55, 0x0C};

    void* fnInvView = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_RenderView_GetInvView);
    void* fnViewProj = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_RenderView_GetViewProj);
    void* fnMat4Mult = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_Mat4_Mult);

    if (!verifyBytes(fnInvView, kExpInvView, sizeof(kExpInvView)) ||
        !verifyBytes(fnViewProj, kExpViewProj, sizeof(kExpViewProj)) ||
        !verifyBytes(fnMat4Mult, kExpMat4Mult, sizeof(kExpMat4Mult))) {
        if (logFn) {
            logFn("fix_large_map_jitter: prologue mismatch (invView=%p viewProj=%p mat4Mult=%p)",
                  fnInvView, fnViewProj, fnMat4Mult);
        }
        return;
    }

    bool ok1 = patchJump(fnInvView, reinterpret_cast<const void*>(&hookGetInverseViewMatrixPtr), 5);
    bool ok2 = patchJump(fnViewProj, reinterpret_cast<const void*>(&hookGetViewProjectionMatrixPtr), 5);
    void* mat4Tramp = installDetour(fnMat4Mult, reinterpret_cast<const void*>(&hookMat4Mult),
                                    kExpMat4Mult, sizeof(kExpMat4Mult),
                                    reinterpret_cast<void**>(&g_origMat4Mult));
    bool ok3 = (mat4Tramp != nullptr);
    bool ok4 = installBundledMeshCamRelHooks(rendBase);
    bool ok5 = install1pWeaponBoneCaptureHook(exeBase);

    if (logFn) {
        logFn("fix_large_map_jitter: installed camera-relative double-precision WVP (invView=%d viewProj=%d mat4Mult=%d bundledMesh=%d weapon1p=%d)",
              ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0, ok4 ? 1 : 0, ok5 ? 1 : 0);
    }
}

void logPrecisionQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("precision_stats: cam_rel_wvp=%llu cam_rel_wvp_copy=%llu cam_rel_wv=%llu bm_batches=%llu bm_draws=%llu weapon1p_unquant=%llu",
          static_cast<unsigned long long>(g_wvpCamRelHits),
          static_cast<unsigned long long>(g_wvpStackCopyHits),
          static_cast<unsigned long long>(g_wvCamRelHits),
          static_cast<unsigned long long>(g_bmCamRelBatches),
          static_cast<unsigned long long>(g_bmCamRelDraws),
          static_cast<unsigned long long>(g_1pWeaponUnquantHits));
}

extern "C" __declspec(dllexport) void WINAPI PrQol_GetRaFastLoopBridge(
    void** outApplyInst, void** outDraw,
    const bool** outBmActive, const void* const** outBmShader) {
    if (outApplyInst) *outApplyInst = g_bmHooksInstalled ? reinterpret_cast<void*>(&hookRaShaderApplyInstance) : nullptr;
    if (outDraw)      *outDraw      = g_bmHooksInstalled ? reinterpret_cast<void*>(&hookRaShaderDraw) : nullptr;
    if (outBmActive)  *outBmActive  = &g_bmCamRelActive;
    if (outBmShader)  *outBmShader  = &g_bmActiveShader;
}

} // namespace prqol
