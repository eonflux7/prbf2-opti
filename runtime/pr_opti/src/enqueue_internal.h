#pragma once

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <vector>

#include "enqueue_opt.h"
#include "load_opt.h"
#include "pr_engine_abi.h"
#include "pr_math_sse.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "srw_lock.h"
#include "timing.h"

namespace propti::enq {

// ---------------------------------------------------------------------------
// Retail VC7.1 / RendDX9.dll ABI structs (beyond shared pr_engine_abi.h)
// ---------------------------------------------------------------------------

struct RenderEntryPoolRaw {
    uint32_t next;                   // +0x00
    VC71Vector<uint8_t*> entries;    // +0x04 (first at +0x08, last at +0x0C)
};
static_assert(offsetof(RenderEntryPoolRaw, entries) == 0x04, "RenderEntryPool entries offset");

struct RenderQueueTableRaw {
    void* vptr;                      // +0x00
    void* slots[32];                 // +0x04..+0x83 (slots[1] = RSMTTransparency at +0x08)
};

struct StaticMeshGeomRaw {
    uint8_t pad00[0x10];             // +0x00..+0x0F (lods VC71Vector)
    VC71Vector<float> lodDistances;  // +0x10..+0x1F (first at +0x14)
};
static_assert(sizeof(StaticMeshGeomRaw) == 0x20, "StaticMeshGeom stride is 0x20");

struct EngineTextureRaw {
    void* vptr;                      // +0x00
    int32_t refCount;                // +0x04
    void* baseTexture;               // +0x08 (IDirect3DBaseTexture9*)
};

struct Vec2 {
    float x, y;
};

struct RaLightRecordRaw {
    uint8_t pad00[0x0C];
    float direction[3];              // +0x0C
    float color[3];                  // +0x18
    float scaled24;                  // +0x24
    float specularColor[3];          // +0x28
};

constexpr size_t kStaticMeshMaterialSize  = 0x204;
constexpr size_t kSkinnedMeshMaterialSize = 0x1C8;

// ---------------------------------------------------------------------------
// Function pointer types
// ---------------------------------------------------------------------------

using FnEnqueueOrig         = void (__attribute__((thiscall)) *)(ObjectDrawerRaw*, float);
using FnGeomDraw            = void (__attribute__((thiscall)) *)(void*, void*, void*, int);
using FnGeomNext            = void* (__attribute__((thiscall)) *)(void*);
using FnPoolAcquire         = uint8_t* (__attribute__((thiscall)) *)(RenderEntryPoolRaw*);
using FnRenderQueueAdd      = void (__attribute__((thiscall)) *)(void*, uint8_t*);
using FnFindShaderBits      = void* (__stdcall *)(uint32_t);
using FnMat4FullInvert      = void (__fastcall *)(const Mat4*, Mat4*);
using FnMeshBoundsFinalize  = void (__attribute__((thiscall)) *)(LocalBoundingBoxRaw*);
using FnSkinnedUpdateHeight = void (__attribute__((thiscall)) *)(void*);
using FnSkinnedUpdateLod    = void (__attribute__((thiscall)) *)(void*);
using FnSkinnedUpdateBones  = void (__attribute__((thiscall)) *)(void*);
using FnSkinnedMode         = int (__attribute__((thiscall)) *)(void*);
using FnRendererPostTime    = double (__attribute__((thiscall)) *)(void*);
using FnLightMgrFadeSecs    = double (__attribute__((thiscall)) *)(void*);
using FnSampleShadowMap     = float (__attribute__((thiscall)) *)(void*, float, float);
using FnBmUpdate            = void (__attribute__((thiscall)) *)(void*);
using FnBmAnimIndex         = uint32_t (__attribute__((thiscall)) *)(void*, const Vec3*);
using FnBmTmplGetShader     = void* (__attribute__((thiscall)) *)(void*, uint32_t);
using FnGetZeroMat          = const Mat4* (__cdecl *)();

using FnComAddRef           = ULONG (__stdcall *)(void*);
using FnComRelease          = ULONG (__stdcall *)(void*);

// ---------------------------------------------------------------------------
// Shared globals (defined in enqueue_opt.cpp)
// ---------------------------------------------------------------------------

extern uint8_t* g_rendBase;
extern uint8_t* g_exeBase;
extern ThreadPool* g_pool;
extern bool g_mtEnqueue;
extern bool g_logEnabled;

extern FnEnqueueOrig         g_origEnqueue;
extern FnPoolAcquire         g_poolAcquire;
extern FnRenderQueueAdd      g_renderQueueAdd;
extern FnFindShaderBits      g_findShaderBits;
extern FnFindShaderBits      g_skinnedFindShaderBits;
extern FnMat4FullInvert      g_mat4FullInvert;
extern FnMeshBoundsFinalize  g_meshBoundsFinalize;
extern FnSkinnedUpdateHeight g_skinnedUpdateHeight;
extern FnSkinnedUpdateLod    g_skinnedUpdateLod;
extern FnSkinnedUpdateBones  g_skinnedUpdateBones;
extern FnSkinnedMode         g_skinnedMode;
extern FnRendererPostTime    g_rendererPostTime;
extern FnLightMgrFadeSecs    g_lightMgrFadeSecs;
extern FnBmUpdate            g_bmUpdateHeight;
extern FnBmAnimIndex         g_bmAnimIndex;
extern FnBmUpdate            g_bmUpdateLod;
extern FnBmTmplGetShader     g_bmTmplGetShader;
extern FnGetZeroMat          g_fnGetZeroMat;
extern void**                g_bmStateMgrPtr;
extern const VC71Vector<uint32_t>* g_bmQualityMasks;
extern uint8_t**             g_bmEnvTexOwnerPtr;
extern const Mat4*           g_bmZeroMatCached;

extern void* g_vtableStaticMesh;
extern void* g_vtableBundledMesh;
extern void* g_vtableSkinnedMesh;

extern void** g_rendererBasePtr;
extern void** g_rendererPtr;
extern RenderEntryPoolRaw** g_renderEntryPoolPtr;
extern RenderQueueTableRaw** g_renderQueuesPtr;
extern uint8_t** g_staticMeshRendererPtr;
extern uint8_t** g_skinnedMeshRendererPtr;
extern uint8_t** g_lightManagerPtr;
extern void** g_playerManagerPtr;
extern void** g_windManagerPtr;

extern const uint32_t* g_shaderComboFlags;
extern VC71Vector<uint32_t>* g_staticMeshQualityMasks;
extern VC71Vector<uint32_t>* g_skinnedMeshQualityMasks;

extern uint64_t g_statDynLightKeptFast;
extern uint64_t g_statDynLightHitFb;

// ---------------------------------------------------------------------------
// Per-frame snapshot & worker scratch structs
// ---------------------------------------------------------------------------

struct WindAffectorSphere {
    float x, y, z;
    float radiusSq;
};

struct DynamicLightSphere {
    float x, y, z;
    float radius;
};

constexpr uint32_t kMaxWindAffectors = 128u;
constexpr uint32_t kMaxDynamicLights = 128u;

struct FrameSnapshot {
    // --- Worker-hot fields (packed into the first ~320 bytes) ---
    alignas(16) float camRelViewProjF[16] = {};
    FrustumPlanesRaw frustum;
    Mat4 camMat;
    Mat4 dupCamMat;
    Mat4 viewProj;
    double dupCamPosD[3] = {0.0, 0.0, 0.0};

    uint8_t** poolEntries = nullptr;
    void* transparencyQueue = nullptr;
    const uint32_t* qualityMasksFirst = nullptr;
    uint32_t qualityMasksCount = 0;

    float invZoom = 1.0f;
    float lodScale = 1.0f;
    uint32_t frameOrdinal = 0;
    uint32_t raPath = 0;
    int32_t smrMaxLightmapLod = 9;
    float shaderLodThresholds[4] = {};

    Vec3 staticSunColor{1.0f, 1.0f, 1.0f};
    Vec3 skyLightDir{0.0f, -1.0f, 0.0f};
    Vec3 skyLightColor{1.0f, 1.0f, 1.0f};
    Vec3 treeSunColor{1.0f, 1.0f, 1.0f};
    Vec3 treeAmbientColor{0.5f, 0.5f, 0.5f};
    Vec3 staticSkyColor{0.5f, 0.5f, 0.5f};
    float globalWindSpeed = 0.0f;

    bool valid = false;
    bool hasCamRelViewProjD = false;
    bool shaderLodEnabled = false;
    bool useLodAsQuality = false;
    bool smrEnabled = true;
    bool smrCullMaterials = true;
    bool smrForceLod0 = false;
    bool allowOvergrowth = true;
    bool qualityUsesLightmaps = true;
    bool hasSkyLight = false;

    // SkinnedMesh full-parallel snapshot fields
    const uint32_t* skmQualityMasksFirst = nullptr;
    uint32_t skmQualityMasksCount = 0;
    uint8_t* lightMgr = nullptr;
    FnSampleShadowMap fnSampleShadow = nullptr;
    FnSampleShadowMap fnSampleShadowIO = nullptr;
    void* localPlayer1PRoot = nullptr;
    double skmPostTime = 0.0;
    double skmFadeSeconds = 1.0;
    int skmMode = 0;
    uint32_t skmVideoQuality = 0;
    float skmShaderLodDist = 100.0f;
    float skmShadowSunScalePower = 1.0f;
    Vec2 skmShadowSunHeightFade{0.0f, 1.0f};
    Vec3 skmSunColor{1.0f, 1.0f, 1.0f};
    Vec3 skmSunSpecColor{1.0f, 1.0f, 1.0f};
    Vec3 skmSkyColor{0.5f, 0.5f, 0.5f};
    bool skmEnabled = true;
    bool skmLitPath = true;
    bool skmFlag69C = false;
    bool skmExpansionPack = false;

    // BundledMesh & view snapshot fields
    void* mainView = nullptr;
    void* viewDup = nullptr;
    const uint32_t* bmQualityMasksFirst = nullptr;
    uint32_t bmQualityMasksCount = 0;
    EngineTextureRaw* bmEnvTex = nullptr;
    bool bmEnabled = false;
    bool bmUseShaderLod = false;

    // Wind & dynamic light counts/flags (header end)
    uint32_t activeWindAffectorCount = 0;
    uint32_t dynLightCount = 0;
    bool tooManyWindAffectors = false;
    bool forceAllDynamicLights = false;

    // --- Cold 2 KB arrays at the very end (skipped by captureFrameSnapshot header memset) ---
    WindAffectorSphere windAffectors[kMaxWindAffectors]{};
    DynamicLightSphere dynLights[kMaxDynamicLights]{};
};
static_assert(std::is_trivially_copyable<FrameSnapshot>::value &&
              std::is_standard_layout<FrameSnapshot>::value,
              "FrameSnapshot must remain trivially copyable & standard-layout for partial header memset");

struct PendingQueueItem {
    void* queue;
    uint8_t* entry;
    void* desiredLightMap; // IDirect3DBaseTexture9* (COM swap on main thread)
};

constexpr uint32_t kPoolChunkSize = 32u;
constexpr uint32_t kStaticShaderCacheMask  = 63u; // 64 sets x 2 ways (1 KB)
constexpr uint32_t kSkinnedShaderCacheMask = 31u; // 32 sets x 2 ways (512 B)

struct ShaderLookupEntry {
    uint32_t key = 0xFFFFFFFFu;
    void* shader = nullptr;
};

// Read-only during parallelFor; mutated strictly on the main thread outside parallelFor.
struct KnownShaderMap {
    struct Entry {
        uint32_t key = 0xFFFFFFFFu;
        void* shader = nullptr;
        bool used = false;
    };
    std::vector<Entry> slots;
    size_t count = 0;

    void clear() {
        slots.clear();
        count = 0;
    }

    inline bool find(uint32_t key, void*& outShader) const noexcept {
        if (slots.empty()) return false;
        const size_t mask = slots.size() - 1u;
        size_t h = static_cast<size_t>((key ^ (key >> 16)) * 2654435761u) & mask;
        for (size_t probe = 0; probe < slots.size(); ++probe) {
            const Entry& e = slots[(h + probe) & mask];
            if (!e.used) return false;
            if (e.key == key) {
                outShader = e.shader;
                return true;
            }
        }
        return false;
    }

    void insert(uint32_t key, void* shader) {
        if (slots.empty() || (count + 1u) * 10u >= slots.size() * 6u) {
            const size_t newCap = slots.empty() ? 256u : (slots.size() * 2u);
            std::vector<Entry> next(newCap);
            const size_t mask = newCap - 1u;
            for (const Entry& old : slots) {
                if (!old.used) continue;
                size_t h = static_cast<size_t>((old.key ^ (old.key >> 16)) * 2654435761u) & mask;
                while (next[h].used) h = (h + 1u) & mask;
                next[h] = old;
            }
            slots.swap(next);
        }
        const size_t mask = slots.size() - 1u;
        size_t h = static_cast<size_t>((key ^ (key >> 16)) * 2654435761u) & mask;
        while (slots[h].used) {
            if (slots[h].key == key) {
                slots[h].shader = shader;
                return;
            }
            h = (h + 1u) & mask;
        }
        slots[h] = Entry{key, shader, true};
        ++count;
    }
};

extern KnownShaderMap g_knownStaticShaders;
extern KnownShaderMap g_knownSkinnedShaders;

struct alignas(64) WorkerScratch {
    std::vector<PendingQueueItem> items;
    std::vector<uint8_t*> fallbackStatic;
    std::vector<uint8_t*> fallbackSkinned;
    std::vector<uint32_t> missingStaticKeys;
    std::vector<uint32_t> missingSkinnedKeys;
    uint32_t culledMaterials = 0;
    uint32_t dynLightKeptFast = 0;
    uint32_t dynLightHitFb = 0;
    uint32_t poolChunkSize = kPoolChunkSize;
    ShaderLookupEntry staticShaderCache[kStaticShaderCacheMask + 1u][2];
    ShaderLookupEntry skinnedShaderCache[kSkinnedShaderCacheMask + 1u][2];

    // Never invokes g_findShaderBits on a worker thread (avoids off-main-thread D3DXCreateEffect / D3D9).
    // On a cache miss during parallel execution, records the missing key and returns false so the mesh
    // falls back to main-thread draw while main thread populates g_knownStaticShaders for all future frames.
    inline bool tryLookupStaticShader(uint32_t key, bool allowDirect, void*& outShader) {
        ShaderLookupEntry* set = staticShaderCache[((key ^ (key >> 16) ^ (key >> 7)) * 2654435761u >> 24) & kStaticShaderCacheMask];
        if (set[0].key == key) { outShader = set[0].shader; return true; }
        if (set[1].key == key) {
            std::swap(set[0], set[1]);
            outShader = set[0].shader;
            return true;
        }
        void* s = nullptr;
        if (g_knownStaticShaders.find(key, s)) {
            set[1] = set[0];
            set[0] = ShaderLookupEntry{key, s};
            outShader = s;
            return true;
        }
        if (allowDirect) {
            s = g_findShaderBits(key);
            g_knownStaticShaders.insert(key, s);
            set[1] = set[0];
            set[0] = ShaderLookupEntry{key, s};
            outShader = s;
            return true;
        }
        missingStaticKeys.push_back(key);
        return false;
    }

    inline bool tryLookupSkinnedShader(uint32_t key, bool allowDirect, void*& outShader) {
        ShaderLookupEntry* set = skinnedShaderCache[(key * 2654435761u >> 24) & kSkinnedShaderCacheMask];
        if (set[0].key == key) { outShader = set[0].shader; return true; }
        if (set[1].key == key) {
            std::swap(set[0], set[1]);
            outShader = set[0].shader;
            return true;
        }
        void* s = nullptr;
        if (g_knownSkinnedShaders.find(key, s)) {
            set[1] = set[0];
            set[0] = ShaderLookupEntry{key, s};
            outShader = s;
            return true;
        }
        if (allowDirect) {
            propti::diagCheckSkinnedShaderLookup(key, "enqueue_direct");
            s = g_skinnedFindShaderBits(key);
            g_knownSkinnedShaders.insert(key, s);
            set[1] = set[0];
            set[0] = ShaderLookupEntry{key, s};
            outShader = s;
            return true;
        }
        missingSkinnedKeys.push_back(key);
        return false;
    }
};

struct SkinnedWorkItem {
    uint8_t* skm;
    uint8_t isCaster;
};

struct FallbackItem {
    void* geom;
    uint8_t kind; // 0=other, 1=staticFb, 2=bundled, 3=skinned
};

extern WorkerScratch g_workerScratch[kMaxWorkers];
extern std::vector<uint8_t*> g_staticBatch;
extern std::vector<SkinnedWorkItem> g_skinnedBatch;

// ---------------------------------------------------------------------------
// Shared inline accessors & math/lighting helpers
// ---------------------------------------------------------------------------

using propti::fieldAt;
using propti::cfieldAt;

inline void* walkRootParent(void* obj) noexcept {
    return propti::getRootParentInline(obj);
}

inline void computeCamPosObjectSpace(const float invM[16], const double camPosD[3], float out[3]) {
    const double cx = camPosD[0];
    const double cy = camPosD[1];
    const double cz = camPosD[2];
    out[0] = static_cast<float>((static_cast<double>(invM[8])  * cz + static_cast<double>(invM[4]) * cy + static_cast<double>(invM[0]) * cx) + static_cast<double>(invM[12]));
    out[1] = static_cast<float>((static_cast<double>(invM[9])  * cz + static_cast<double>(invM[5]) * cy + static_cast<double>(invM[1]) * cx) + static_cast<double>(invM[13]));
    out[2] = static_cast<float>((static_cast<double>(invM[10]) * cz + static_cast<double>(invM[6]) * cy + static_cast<double>(invM[2]) * cx) + static_cast<double>(invM[14]));
}

inline void transformDirByInvMat(const float invM[16], const Vec3& d, float out[3]) {
    out[0] = invM[0] * d.x + invM[4] * d.y + invM[8]  * d.z;
    out[1] = invM[1] * d.x + invM[5] * d.y + invM[9]  * d.z;
    out[2] = invM[2] * d.x + invM[6] * d.y + invM[10] * d.z;
}

inline void easeFadeTowardOne(double postTime, double& lastTime, double fadeSeconds, float& curFade) {
    const double elapsed = postTime - lastTime;
    lastTime = postTime;
    double frac = (fadeSeconds > 0.0) ? (elapsed / fadeSeconds) : 1.0;
    if (!(frac >= 0.0)) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    curFade = static_cast<float>(curFade + frac * (1.0 - static_cast<double>(curFade)));
}

inline float computeHemiShadowFactor(const FrameSnapshot& snap, float px, float pz,
                                     bool underRoof, float height, bool* outInside = nullptr) {
    const float sample = snap.fnSampleShadow(snap.lightMgr, px, pz);
    const bool inside = (snap.fnSampleShadowIO(snap.lightMgr, px, pz) < 0.5f);
    if (outInside) *outInside = inside;
    double factor = 1.0;
    if (underRoof) {
        factor = inside ? static_cast<double>(sample) : 1.0;
    } else if (!inside) {
        const float rangeX = snap.skmShadowSunHeightFade.x;
        const float denom = snap.skmShadowSunHeightFade.y - rangeX;
        const float rawU = (denom != 0.0f) ? ((height - rangeX) / denom) : 1.0f;
        const float u = clampFloat(rawU, 0.0f, 1.0f);
        factor = static_cast<double>(u) + (1.0 - static_cast<double>(u)) * static_cast<double>(sample);
    }
    return (factor == 1.0)
        ? 1.0f
        : static_cast<float>(std::pow(factor, static_cast<double>(snap.skmShadowSunScalePower)));
}

inline void mat4FullMult(float out[16], const float a[16], const float b[16]) {
    const __m128 b0 = _mm_loadu_ps(&b[0]);
    const __m128 b1 = _mm_loadu_ps(&b[4]);
    const __m128 b2 = _mm_loadu_ps(&b[8]);
    const __m128 b3 = _mm_loadu_ps(&b[12]);
    for (int r = 0; r < 4; ++r) {
        const float* ar = &a[r * 4];
        __m128 res = _mm_mul_ps(_mm_set1_ps(ar[0]), b0);
        res = _mm_add_ps(res, _mm_mul_ps(_mm_set1_ps(ar[1]), b1));
        res = _mm_add_ps(res, _mm_mul_ps(_mm_set1_ps(ar[2]), b2));
        res = _mm_add_ps(res, _mm_mul_ps(_mm_set1_ps(ar[3]), b3));
        _mm_storeu_ps(&out[r * 4], res);
    }
}

inline void mat4CamRelWvpD(float out[16], const float world[16], const FrameSnapshot& snap) {
    if (!snap.hasCamRelViewProjD ||
        world[3] != 0.0f || world[7] != 0.0f || world[11] != 0.0f || world[15] != 1.0f) {
        mat4FullMult(out, world, snap.viewProj.m);
        return;
    }
    const float* vp = snap.camRelViewProjF;
    const __m128 b0 = _mm_loadu_ps(&vp[0]);
    const __m128 b1 = _mm_loadu_ps(&vp[4]);
    const __m128 b2 = _mm_loadu_ps(&vp[8]);
    const __m128 b3 = _mm_loadu_ps(&vp[12]);

    for (int r = 0; r < 3; ++r) {
        const float* ar = &world[r * 4];
        __m128 res = _mm_mul_ps(_mm_set1_ps(ar[0]), b0);
        res = _mm_add_ps(res, _mm_mul_ps(_mm_set1_ps(ar[1]), b1));
        res = _mm_add_ps(res, _mm_mul_ps(_mm_set1_ps(ar[2]), b2));
        _mm_storeu_ps(&out[r * 4], res);
    }

    const float tx = static_cast<float>(static_cast<double>(world[12]) - snap.dupCamPosD[0]);
    const float ty = static_cast<float>(static_cast<double>(world[13]) - snap.dupCamPosD[1]);
    const float tz = static_cast<float>(static_cast<double>(world[14]) - snap.dupCamPosD[2]);
    __m128 res3 = _mm_add_ps(b3, _mm_mul_ps(_mm_set1_ps(tx), b0));
    res3 = _mm_add_ps(res3, _mm_mul_ps(_mm_set1_ps(ty), b1));
    res3 = _mm_add_ps(res3, _mm_mul_ps(_mm_set1_ps(tz), b2));
    _mm_storeu_ps(&out[12], res3);
}

inline uint32_t fastStaticMatCount(size_t byteSpan) {
    if (byteSpan == kStaticMeshMaterialSize) return 1u;
    if (byteSpan == kStaticMeshMaterialSize * 2u) return 2u;
    if (byteSpan == kStaticMeshMaterialSize * 3u) return 3u;
    return static_cast<uint32_t>(byteSpan / kStaticMeshMaterialSize);
}

inline bool pointInsideActiveWindAffector(const FrameSnapshot& snap, const Mat4* transform) {
    if (snap.tooManyWindAffectors) return true;
    const uint32_t n = snap.activeWindAffectorCount;
    if (n == 0 || !transform) return false;
    const float px = transform->m[12];
    const float py = transform->m[13];
    const float pz = transform->m[14];
    for (uint32_t i = 0; i < n; ++i) {
        const WindAffectorSphere& a = snap.windAffectors[i];
        const float dx = a.x - px;
        const float dy = a.y - py;
        const float dz = a.z - pz;
        if (dx * dx + dy * dy + dz * dz < a.radiusSq) {
            return true;
        }
    }
    return false;
}

inline bool sphereIntersectsAnyDynamicLight(const FrameSnapshot& snap,
                                            const Vec3& pos, float radius) {
    if (snap.forceAllDynamicLights) return true;
    const uint32_t n = snap.dynLightCount;
    if (n == 0u) return false;
    for (uint32_t i = 0; i < n; ++i) {
        const DynamicLightSphere& l = snap.dynLights[i];
        const float sumR = l.radius + radius + 0.05f;
        const float dx = pos.x - l.x;
        const float dy = pos.y - l.y;
        const float dz = pos.z - l.z;
        if (dx * dx + dy * dy + dz * dz <= sumR * sumR) {
            return true;
        }
    }
    return false;
}

inline bool geometryIntersectsDynamicLight(const FrameSnapshot& snap, void* geom,
                                           const Mat4* knownTransform = nullptr) {
    if (snap.forceAllDynamicLights) return true;
    if (snap.dynLightCount == 0u) return false;
    if (!geom) return true;
    using FnGetMat4Ptr = const Mat4* (__attribute__((thiscall)) *)(void*);
    using FnGetFloat   = float (__attribute__((thiscall)) *)(void*);
    void** gVt = vtblOf(geom);
    const Mat4* m = knownTransform ? knownTransform
                                   : reinterpret_cast<FnGetMat4Ptr>(gVt[0x48 / 4])(geom);
    if (!m) return true;
    const float rad = reinterpret_cast<FnGetFloat>(gVt[0x44 / 4])(geom);
    const Vec3 pos{m->m[12], m->m[13], m->m[14]};
    return sphereIntersectsAnyDynamicLight(snap, pos, rad);
}

inline bool isStaticMeshEligibleForFastPath(uint8_t* sm,
                                            const FrameSnapshot& snap,
                                            bool allowVirtualOwnerCheck,
                                            uint32_t* outDynKept = nullptr,
                                            uint32_t* outDynFb = nullptr,
                                            bool* outWindOk = nullptr,
                                            bool* outLmOk = nullptr) {
    using FnGetBool = uint8_t (__attribute__((thiscall)) *)(void*);

    const uint8_t* tmpl = cfieldAt<const uint8_t*>(sm, 0x280);
    const auto* matVec = cfieldAt<const VC71Vector<uint8_t>*>(sm, 0x310);
    const Mat4* smTransform = cfieldAt<const Mat4*>(sm, 0x284);
    const bool isVeg = (tmpl != nullptr && cfieldAt<uint8_t>(tmpl, 0x29E) != 0);
    const bool lmOk = (cfieldAt<uintptr_t>(sm, 0x26C) != 0 || cfieldAt<uint8_t>(sm, 0x35A) != 0 || isVeg);
    const bool windOk = (!isVeg || !pointInsideActiveWindAffector(snap, smTransform));
    if (outWindOk) *outWindOk = windOk;
    if (outLmOk) *outLmOk = lmOk;

    bool canFast = snap.smrEnabled && tmpl != nullptr &&
                   cfieldAt<void*>(tmpl, 0x154) != nullptr &&
                   cfieldAt<uint8_t>(tmpl, 0x29C) == 0 && // !isRoad
                   cfieldAt<uint8_t>(tmpl, 0x2A4) == 0 && // !isWater
                   windOk &&
                   cfieldAt<uint32_t>(sm, 0x308) == 0xBF800000u && // fov == -1.0f
                   cfieldAt<uint8_t>(sm, 0x356) == 0 && // !materialOverride
                   lmOk &&
                   smTransform != nullptr &&
                   matVec != nullptr && !matVec->empty() &&
                   snap.qualityMasksFirst != nullptr;

    if (canFast && !snap.allowOvergrowth) {
        void* owner = cfieldAt<void*>(sm, 0x330);
        if (owner) {
            if (!allowVirtualOwnerCheck) {
                canFast = false;
            } else if (reinterpret_cast<FnGetBool>(vtblOf(owner)[0x12C / 4])(owner)) {
                canFast = false;
            }
        }
    }

    if (canFast && (snap.forceAllDynamicLights || snap.dynLightCount > 0u)) {
        // Read StaticMeshLod bounds directly without calling virtual getBoundingRadius (+0x44),
        // which lazily calls LocalBoundingBox::finalize() on shared lod records when +0x24 != 0
        // (unsafe from parallel worker threads). Verified against RendDX9+0x0FC4E0.
        bool hitsDynLight = snap.forceAllDynamicLights;
        if (!hitsDynLight) {
            const uint8_t* lod = cfieldAt<const uint8_t*>(sm, 0x30C);
            if (lod && cfieldAt<uint8_t>(lod, 0x24) != 0u) {
                hitsDynLight = true; // defer unfinalized LOD to main thread
            } else {
                const float rad = lod ? cfieldAt<float>(lod, 0x20) : 0.0f;
                const Vec3 pos{smTransform->m[12], smTransform->m[13], smTransform->m[14]};
                hitsDynLight = sphereIntersectsAnyDynamicLight(snap, pos, rad);
            }
        }
        if (hitsDynLight) {
            if (outDynFb) ++(*outDynFb);
            canFast = false;
        } else if (outDynKept) {
            ++(*outDynKept);
        }
    }

    return canFast;
}

// ---------------------------------------------------------------------------
// Cross-TU declarations
// ---------------------------------------------------------------------------

// enqueue_snapshot.cpp
void snapshotDynamicLights(FrameSnapshot& snap, uint8_t* lightMgr, bool& outNoDynamicLights);
bool captureFrameSnapshot(FrameSnapshot& snap,
                          void* rendererBase,
                          uint8_t* renderer,
                          RenderQueueTableRaw* rqTable,
                          uint8_t* smr,
                          uint8_t* lightMgr,
                          bool& outNoDynamicLights);

// enqueue_static_skinned.cpp
bool dispatchStaticAndSkinnedBatch(FrameSnapshot& snap,
                                   RenderEntryPoolRaw* pool,
                                   uint8_t* smr,
                                   uint32_t staticSlotsPerMesh,
                                   uint32_t staticCount,
                                   uint32_t skinnedCount,
                                   uint32_t numSlots,
                                   uint32_t minParallelJobs,
                                   uint32_t staticGrain,
                                   uint32_t staticGrainDiv,
                                   bool capSkinnedGrain,
                                   uint64_t* outMergedEntries,
                                   int64_t* outAfterParallelQpc,
                                   int64_t* outAfterMergeQpc);

// enqueue_bundled.cpp
bool tryFastBundledMeshDraw(uint8_t* bm, const FrameSnapshot& snap, RenderEntryPoolRaw* pool,
                            uint32_t& probesThisFrame);
void resetBundledMeshShaderCache();

// enqueue_opt.cpp
bool shouldRunHeightProbe(void* mesh, uint32_t frame, double nowSec, float x, float y, float z,
                          bool isBrandNew, uint32_t& probesThisFrame);

} // namespace propti::enq
