#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

namespace prbench {

constexpr uint32_t kHitboxShmMagic = 0x50524842u; // 'PRHB'
constexpr uint32_t kHitboxShmVersion = 3;
constexpr uint32_t kMaxHitboxCapsules = 24;
constexpr uint32_t kServerRingSize = 16;

struct HitboxCapsule {
    float p0[3];     // world-space capsule start
    float p1[3];     // world-space capsule end
    float radius;    // capsule radius in meters
    int32_t boneIdx; // skeleton bone index (47 = head in BF2/PR)
    int32_t matId;   // collision material / hitPart
};

struct HitboxPoseSnapshot {
    uint32_t valid;
    float rootPos[3];      // soldier root world position
    float facingDeg;       // yaw in degrees
    float pitchDeg;        // lookUpDownAngle in degrees
    int32_t pose;          // 0=stand, 1=crouch, 2=prone
    float vel[3];          // SoldierPhysicsNode positionalSpeed
    float headCenter[3];   // world-space head capsule midpoint
    uint32_t camValid;     // 1 if exact server SoldierCamera world transform was read
    float camPos[3];       // exact server SoldierCamera world eye position
    float camFwd[3];       // exact server SoldierCamera world forward look vector
    uint32_t capsuleCount;
    HitboxCapsule capsules[kMaxHitboxCapsules];
};

// File-backed shared memory mapped by:
//   - Python DeterministicUdpProxy (writes proxy_* fields)
//   - PRBF2_w32ded.exe dbghelp.dll (writes server_* / observer_* / target_* under seqlock)
//   - PRBF2.exe observer d3d9.dll (reads all fields lock-free via seqlock)
struct alignas(64) ServerHitboxShm {
    uint32_t magic;
    uint32_t version;
    volatile uint32_t seq;      // seqlock: odd = server writing, even = stable
    uint32_t pad0;

    // Written by Python DeterministicUdpProxy (independent cacheline)
    volatile uint32_t proxySeq;
    float proxyRttMs;
    float proxyC2sMs;
    float proxyS2cMs;
    float proxyJitterMs;
    float proxyLossPct;
    uint32_t proxyActive;
    uint32_t proxyDropCount;

    // Written by PRBF2_w32ded.exe on every 30 Hz GameServer::simulateFrame
    uint32_t serverTick;
    double   serverWorldTime;
    int64_t  serverQpc;
    int64_t  serverQpcFreq;

    uint32_t observerFound;
    int32_t  observerPlayerId;
    uint32_t observerPingMs;
    uint32_t observerInterpMs;
    float    observerLatencySec;     // exact LatencyCompensation::getLatency(observer)
    float    observerEffRewindSec;   // observerLatencySec - proxyC2sSec (for shot-now hitbox)

    uint32_t targetFound;
    int32_t  targetPlayerId;
    HitboxPoseSnapshot live;         // current un-rewound server hitbox at serverTick
    HitboxPoseSnapshot shotRewind;   // exact server hitbox if observer shoots RIGHT NOW
    HitboxPoseSnapshot rawRewind;    // server hitbox rewound by full observerLatencySec from serverTick
};

// ---------------------------------------------------------------------------
// Shared BF2 Skeleton capsule extractor (exact match to Skeleton::getCollisionBoneTransform
// verified in PRBF2_w32ded.exe 0x00716370 and OpenBF2 Skeleton.cpp:1569-1614).
// ---------------------------------------------------------------------------
struct Bf2Mat4 {
    float m[16];
};

inline Bf2Mat4 bf2Mat4Identity() {
    Bf2Mat4 r{};
    r.m[0] = 1.0f; r.m[5] = 1.0f; r.m[10] = 1.0f; r.m[15] = 1.0f;
    return r;
}

inline Bf2Mat4 bf2Mat4Mul(const Bf2Mat4& a, const Bf2Mat4& b) {
    Bf2Mat4 out{};
    for (int row = 0; row < 4; ++row) {
        const float a0 = a.m[row * 4 + 0];
        const float a1 = a.m[row * 4 + 1];
        const float a2 = a.m[row * 4 + 2];
        const float a3 = a.m[row * 4 + 3];
        out.m[row * 4 + 0] = a0 * b.m[0] + a1 * b.m[4] + a2 * b.m[8]  + a3 * b.m[12];
        out.m[row * 4 + 1] = a0 * b.m[1] + a1 * b.m[5] + a2 * b.m[9]  + a3 * b.m[13];
        out.m[row * 4 + 2] = a0 * b.m[2] + a1 * b.m[6] + a2 * b.m[10] + a3 * b.m[14];
        out.m[row * 4 + 3] = a0 * b.m[3] + a1 * b.m[7] + a2 * b.m[11] + a3 * b.m[15];
    }
    return out;
}

inline Bf2Mat4 bf2RotateX90(bool neg) {
    // OpenBF2 Mat4.cpp:612: m[5]=cos, m[6]=sin, m[9]=-sin, m[10]=cos
    Bf2Mat4 r = bf2Mat4Identity();
    const float s = neg ? -1.0f : 1.0f;
    r.m[5] = 0.0f;
    r.m[6] = s;
    r.m[9] = -s;
    r.m[10] = 0.0f;
    return r;
}

// Verified PE anim::BoneTemplate (36 bytes):
//   +0x00 int32_t m_index
//   +0x04 int16_t m_nameId, +0x06 int16_t m_parentIndex
//   +0x08 int32_t m_depth / material? (mat is at +0x20)
//   +0x0C float m_collisionOffset[3]
//   +0x18 float m_float18 (signed capsule length)
//   +0x1C float m_float1C (capsule radius)
//   +0x20 int32_t m_material
inline uint32_t extractSkeletonCapsules(const void* skeletonPtr, const float worldMat[16],
                                        HitboxCapsule* outCaps, uint32_t maxCaps,
                                        float outHeadCenter[3]) {
    outHeadCenter[0] = worldMat[12];
    outHeadCenter[1] = worldMat[13] + 1.55f;
    outHeadCenter[2] = worldMat[14];
    if (!skeletonPtr || !outCaps || maxCaps == 0) return 0;

    const auto* skel = static_cast<const uint8_t*>(skeletonPtr);
    const uint8_t* boneTemplates = *reinterpret_cast<const uint8_t* const*>(skel + 0x08);
    const Bf2Mat4* boneTransforms = *reinterpret_cast<const Bf2Mat4* const*>(skel + 0x10);
    const int32_t* vecFirst = *reinterpret_cast<const int32_t* const*>(skel + 0x2C);
    const int32_t* vecLast = *reinterpret_cast<const int32_t* const*>(skel + 0x30);
    if (!boneTemplates || !boneTransforms || !vecFirst || !vecLast || vecLast < vecFirst) {
        return 0;
    }

    const uintptr_t countRaw = static_cast<uintptr_t>(vecLast - vecFirst);
    if (countRaw == 0 || countRaw > 128) return 0;

    Bf2Mat4 world{};
    std::memcpy(world.m, worldMat, sizeof(world.m));

    uint32_t written = 0;
    bool foundHead = false;
    float bestHeadY = -1e9f;

    for (uint32_t i = 0; i < countRaw && written < maxCaps; ++i) {
        const int32_t boneIdx = vecFirst[i];
        if (boneIdx < 0 || boneIdx >= 128) continue;

        const uint8_t* tmpl = boneTemplates + static_cast<size_t>(boneIdx) * 36u;
        const float ox = *reinterpret_cast<const float*>(tmpl + 0x0C);
        const float oy = *reinterpret_cast<const float*>(tmpl + 0x10);
        const float oz = *reinterpret_cast<const float*>(tmpl + 0x14);
        const float signedLen = *reinterpret_cast<const float*>(tmpl + 0x18);
        const float radius = *reinterpret_cast<const float*>(tmpl + 0x1C);
        const int32_t matId = *reinterpret_cast<const int32_t*>(tmpl + 0x20);

        if (!std::isfinite(signedLen) || !std::isfinite(radius) || radius <= 0.001f || radius > 2.0f) {
            continue;
        }

        const bool flipped = (signedLen < 0.0f);
        Bf2Mat4 local = bf2Mat4Identity();
        local.m[12] = ox;
        local.m[13] = oy;
        local.m[14] = flipped ? oz : -oz;

        const Bf2Mat4 rotX = bf2RotateX90(flipped);
        Bf2Mat4 m = bf2Mat4Mul(local, rotX);
        m = bf2Mat4Mul(m, boneTransforms[boneIdx]);
        m = bf2Mat4Mul(m, world);

        const float len = std::fabs(signedLen);
        HitboxCapsule& c = outCaps[written++];
        c.p0[0] = m.m[12];
        c.p0[1] = m.m[13];
        c.p0[2] = m.m[14];
        c.p1[0] = m.m[12] + m.m[8] * len;
        c.p1[1] = m.m[13] + m.m[9] * len;
        c.p1[2] = m.m[14] + m.m[10] * len;
        c.radius = radius;
        c.boneIdx = boneIdx;
        c.matId = matId;

        const float midX = 0.5f * (c.p0[0] + c.p1[0]);
        const float midY = 0.5f * (c.p0[1] + c.p1[1]);
        const float midZ = 0.5f * (c.p0[2] + c.p1[2]);
        if (boneIdx == 47 || (!foundHead && midY > bestHeadY)) {
            if (boneIdx == 47) foundHead = true;
            bestHeadY = midY;
            outHeadCenter[0] = midX;
            outHeadCenter[1] = midY;
            outHeadCenter[2] = midZ;
        }
    }
    return written;
}

// Segment-to-segment squared distance for ray-vs-capsule virtual hit-reg testing
inline bool rayHitsCapsule(const float rayOrig[3], const float rayDir[3], float maxDist,
                           const HitboxCapsule& cap, float& outT) {
    const float u[3] = {rayDir[0] * maxDist, rayDir[1] * maxDist, rayDir[2] * maxDist};
    const float v[3] = {cap.p1[0] - cap.p0[0], cap.p1[1] - cap.p0[1], cap.p1[2] - cap.p0[2]};
    const float w[3] = {rayOrig[0] - cap.p0[0], rayOrig[1] - cap.p0[1], rayOrig[2] - cap.p0[2]};

    const float a = u[0] * u[0] + u[1] * u[1] + u[2] * u[2];
    const float b = u[0] * v[0] + u[1] * v[1] + u[2] * v[2];
    const float c = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
    const float d = u[0] * w[0] + u[1] * w[1] + u[2] * w[2];
    const float e = v[0] * w[0] + v[1] * w[1] + v[2] * w[2];
    const float D = a * c - b * b;

    float sc, sN, sD = D;
    float tc, tN, tD = D;

    if (D < 1e-7f) {
        sN = 0.0f; sD = 1.0f;
        tN = e;    tD = c;
    } else {
        sN = (b * e - c * d);
        tN = (a * e - b * d);
        if (sN < 0.0f) {
            sN = 0.0f; tN = e; tD = c;
        } else if (sN > sD) {
            sN = sD; tN = e + b; tD = c;
        }
    }

    if (tN < 0.0f) {
        tN = 0.0f;
        if (-d < 0.0f) { sN = 0.0f; }
        else if (-d > a) { sN = sD; }
        else { sN = -d; sD = a; }
    } else if (tN > tD) {
        tN = tD;
        if ((-d + b) < 0.0f) { sN = 0.0f; }
        else if ((-d + b) > a) { sN = sD; }
        else { sN = (-d + b); sD = a; }
    }

    sc = (std::fabs(sN) < 1e-7f) ? 0.0f : sN / sD;
    tc = (std::fabs(tN) < 1e-7f) ? 0.0f : tN / tD;

    const float dx = w[0] + (sc * u[0]) - (tc * v[0]);
    const float dy = w[1] + (sc * u[1]) - (tc * v[1]);
    const float dz = w[2] + (sc * u[2]) - (tc * v[2]);
    const float distSq = dx * dx + dy * dy + dz * dz;
    if (distSq <= cap.radius * cap.radius) {
        outT = sc * maxDist;
        return true;
    }
    return false;
}

inline bool rayHitsSnapshot(const float rayOrig[3], const float rayDir[3], float maxDist,
                            const HitboxPoseSnapshot& snap) {
    if (!snap.valid || snap.capsuleCount == 0) return false;
    float bestT = maxDist + 1.0f;
    bool hit = false;
    for (uint32_t i = 0; i < snap.capsuleCount; ++i) {
        float t = 0.0f;
        if (rayHitsCapsule(rayOrig, rayDir, maxDist, snap.capsules[i], t)) {
            if (t < bestT) bestT = t;
            hit = true;
        }
    }
    return hit;
}

} // namespace prbench
