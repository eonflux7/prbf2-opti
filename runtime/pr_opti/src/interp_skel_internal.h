#pragma once

#include <cfloat>
#include <cmath>
#include <cstdint>
#include <emmintrin.h>

#include "frame_internal.h"

namespace propti::frame {

// ---------------------------------------------------------------------------
// Inline quaternion math shared by frame_interp_opt.cpp and skel_anim_opt.cpp
// ---------------------------------------------------------------------------
struct SkelLocalStats {
    uint32_t bones = 0;
    uint32_t constSkip = 0;
    uint32_t nlerp = 0;
    uint32_t fullSlerp = 0;
};

inline void quatSlerpFast(Quat& out, const Quat& a, const Quat& b, float t, SkelLocalStats* ls = nullptr) {
    float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (!std::isfinite(dot)) {
        const bool aFinite = std::isfinite(a.x) && std::isfinite(a.y) &&
                             std::isfinite(a.z) && std::isfinite(a.w);
        out = aFinite ? a : Quat{0.0f, 0.0f, 0.0f, 1.0f};
        if (ls) ++ls->constSkip;
        return;
    }
    float sign = 1.0f;
    if (dot < 0.0f) {
        dot = -dot;
        sign = -1.0f;
    }
    if (!(dot < 0.98f)) {
        const __m128 va = _mm_loadu_ps(&a.x);
        const __m128 vb = _mm_loadu_ps(&b.x);
        const __m128 vs0 = _mm_set1_ps(1.0f - t);
        const __m128 vs1 = _mm_set1_ps(sign * t);
        __m128 vr = _mm_add_ps(_mm_mul_ps(va, vs0), _mm_mul_ps(vb, vs1));
        if (dot < 0.999999f) {
            const __m128 sq = _mm_mul_ps(vr, vr);
            const __m128 sh1 = _mm_shuffle_ps(sq, sq, _MM_SHUFFLE(2, 3, 0, 1));
            const __m128 sum1 = _mm_add_ps(sq, sh1);
            const __m128 sh2 = _mm_shuffle_ps(sum1, sum1, _MM_SHUFFLE(1, 0, 3, 2));
            const __m128 lenSq = _mm_add_ps(sum1, sh2);
            const float lenSqF = _mm_cvtss_f32(lenSq);
            if (!(lenSqF > 1e-12f) || !std::isfinite(lenSqF)) {
                out = {0.0f, 0.0f, 0.0f, 1.0f};
                if (ls) ++ls->nlerp;
                return;
            }
            const __m128 y = _mm_rsqrt_ss(lenSq);
            const __m128 invLen = _mm_mul_ss(
                y, _mm_sub_ss(_mm_set_ss(1.5f),
                              _mm_mul_ss(_mm_mul_ss(_mm_set_ss(0.5f), lenSq), _mm_mul_ss(y, y))));
            vr = _mm_mul_ps(vr, _mm_shuffle_ps(invLen, invLen, 0));
        }
        _mm_storeu_ps(&out.x, vr);
        if (ls) ++ls->nlerp;
        return;
    }
    const float theta = std::acos(dot);
    const float tTheta = t * theta;
    const float sinTheta = std::sqrt(1.0f - dot * dot);
    const float s1Abs = std::sin(tTheta) / sinTheta;
    const float s0 = std::cos(tTheta) - dot * s1Abs;
    const float s1 = sign * s1Abs;
    out.x = a.x * s0 + b.x * s1;
    out.y = a.y * s0 + b.y * s1;
    out.z = a.z * s0 + b.z * s1;
    out.w = a.w * s0 + b.w * s1;
    if (ls) ++ls->fullSlerp;
}

inline void quatToMatFast(const Quat& q, Mat4& out) {
    const float normSq = q.y * q.y + q.x * q.x + q.z * q.z + q.w * q.w;
    if (!(normSq > 1e-12f) || !std::isfinite(normSq)) {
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

// Internal bridge from skel_anim_opt.cpp to frame_interp_opt.cpp
void initFrameInterpOpt(uint8_t* exeBase);
void fillFrameInterpStats(InterpSkelStats& s);

} // namespace propti::frame
