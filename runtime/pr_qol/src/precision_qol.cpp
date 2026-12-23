#include "precision_qol.h"

#include <atomic>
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
    Mat4d invViewRot{}; // pure R^T (translation = 0)
    Mat4d invView{};    // full world-to-view in double
    Mat4d proj{};       // projection in double
};

constexpr int kViewSlots = 4;
ViewPrecisionSlot g_viewSlots[kViewSlots];
std::atomic<uint32_t> g_nextSlot{0};

std::atomic<uint64_t> g_wvpCamRelHits{0};
std::atomic<uint64_t> g_wvCamRelHits{0};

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
        Mat4d invRotD{}, invViewD{}, projD{}, viewProjD{};
        computeRigidInverseD(*viewF, camPos, invRotD, invViewD);
        mat4fToD(*projF, projD);
        mulMat4d(invViewD, projD, viewProjD);
        mat4dToF(viewProjD, *viewProjF);
        *dirty42C = 0;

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

        double camPos[3] = {slot.camPos[0], slot.camPos[1], slot.camPos[2]};
        Mat4d invRotD = slot.invViewRot;
        Mat4d invViewD = slot.invView;
        Mat4d projD = slot.proj;

        uint32_t s2 = slot.seq.load(std::memory_order_acquire);
        if (s1 != s2) continue;

        Mat4d aD{};
        mat4fToD(*a, aD);
        const bool isAffine = (a->m[3] == 0.0f && a->m[7] == 0.0f &&
                               a->m[11] == 0.0f && a->m[15] == 1.0f);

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
            g_wvpCamRelHits.fetch_add(1, std::memory_order_relaxed);
        } else {
            mat4dToF(wvD, *out);
            g_wvCamRelHits.fetch_add(1, std::memory_order_relaxed);
        }
        return out;
    }

    // General aliasing-safe double-precision 4x4 matrix multiply
    Mat4d aD{}, bD{}, resD{};
    mat4fToD(*a, aD);
    mat4fToD(*b, bD);
    mulMat4d(aD, bD, resD);
    mat4dToF(resD, *out);
    return out;
}

} // namespace

void installPrecisionQol(uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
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
    bool ok3 = patchJump(fnMat4Mult, reinterpret_cast<const void*>(&hookMat4Mult), 6);

    if (logFn) {
        logFn("fix_large_map_jitter: installed camera-relative double-precision WVP (invView=%d viewProj=%d mat4Mult=%d)",
              ok1 ? 1 : 0, ok2 ? 1 : 0, ok3 ? 1 : 0);
    }
}

void logPrecisionQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("precision_stats: cam_rel_wvp=%llu cam_rel_wv=%llu",
          static_cast<unsigned long long>(g_wvpCamRelHits.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_wvCamRelHits.load(std::memory_order_relaxed)));
}

} // namespace prqol
