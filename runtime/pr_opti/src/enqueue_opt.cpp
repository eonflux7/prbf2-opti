#include "enqueue_opt.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <emmintrin.h>
#include <vector>

#include "overlap_opt.h"
#include "pr_offsets.h"
#include "pr_patch.h"
#include "pr_vc71.h"
#include "timing.h"

namespace propti {

namespace {

// ---------------------------------------------------------------------------
// Retail VC7.1 / RendDX9.dll ABI structs (verified via disassembly)
// ---------------------------------------------------------------------------

struct LocalBoundingBoxRaw {
    Vec3 minPt;              // +0x00
    Vec3 maxPt;              // +0x0C
    float radiusFromOrigin;  // +0x18
    float pad1C;             // +0x1C
    uint8_t derivedDirty;    // +0x20
};

struct FrustumRaw {
    Plane3 planes[6];        // +0x000..+0x05F
};

struct ObjectDrawerRaw {
    void* vptr;                      // +0x00
    void* eventVptr;                 // +0x04
    int32_t refCount;                // +0x08
    uint8_t byte0C;                  // +0x0C
    uint8_t updateVisibleHasRun;     // +0x0D
    uint8_t byte0E;                  // +0x0E
    uint8_t pad0F;                   // +0x0F
    uint8_t trees[24];               // +0x10..+0x27
    void* renderView;                // +0x28
    void* occluder;                  // +0x2C
    VC71Vector<void*> visibleSet;    // +0x30
    VC71Vector<void*> drawSet;       // +0x40
};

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
// Function pointer types & globals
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

uint8_t* g_rendBase = nullptr;
uint8_t* g_exeBase = nullptr;
ThreadPool* g_pool = nullptr;
bool g_mtEnqueue = false;
bool g_logEnabled = false;

FnEnqueueOrig         g_origEnqueue = nullptr;
FnPoolAcquire         g_poolAcquire = nullptr;
FnRenderQueueAdd      g_renderQueueAdd = nullptr;
FnFindShaderBits      g_findShaderBits = nullptr;
FnFindShaderBits      g_skinnedFindShaderBits = nullptr;
FnMat4FullInvert      g_mat4FullInvert = nullptr;
FnMeshBoundsFinalize  g_meshBoundsFinalize = nullptr;
FnSkinnedUpdateHeight g_skinnedUpdateHeight = nullptr;
FnSkinnedUpdateLod    g_skinnedUpdateLod = nullptr;
FnSkinnedUpdateBones  g_skinnedUpdateBones = nullptr;
FnSkinnedMode         g_skinnedMode = nullptr;
FnRendererPostTime    g_rendererPostTime = nullptr;
FnLightMgrFadeSecs    g_lightMgrFadeSecs = nullptr;
FnBmUpdate            g_bmUpdateHeight = nullptr;
FnBmAnimIndex         g_bmAnimIndex = nullptr;
FnBmUpdate            g_bmUpdateLod = nullptr;
FnBmTmplGetShader     g_bmTmplGetShader = nullptr;
FnGetZeroMat          g_fnGetZeroMat = nullptr;
void**                g_bmStateMgrPtr = nullptr;
const VC71Vector<uint32_t>* g_bmQualityMasks = nullptr;
uint8_t**             g_bmEnvTexOwnerPtr = nullptr;
const Mat4*           g_bmZeroMatCached = nullptr;
SRWLOCK               g_shaderLookupLock = SRWLOCK_INIT;

struct BmShaderCacheSlot {
    void* tmpl = nullptr;
    uint32_t mask = 0xFFFFFFFFu;
    void* shader = nullptr;
};
constexpr uint32_t kBmShaderCacheSize = 256u;
BmShaderCacheSlot g_bmShaderCache[kBmShaderCacheSize];

inline void* lookupBmShaderCached(void* tmpl, uint32_t mask) {
    const uint32_t h = (static_cast<uint32_t>(reinterpret_cast<uintptr_t>(tmpl) * 2654435761u) ^
                        (mask * 2246822519u)) & (kBmShaderCacheSize - 1u);
    BmShaderCacheSlot& s = g_bmShaderCache[h];
    if (s.tmpl == tmpl && s.mask == mask) return s.shader;
    void* sh = g_bmTmplGetShader(tmpl, mask);
    s.tmpl = tmpl;
    s.mask = mask;
    s.shader = sh;
    return sh;
}

uint64_t g_statBmFast = 0;
uint64_t g_statBmFallback = 0;

void* g_vtableStaticMesh = nullptr;
void* g_vtableBundledMesh = nullptr;
void* g_vtableSkinnedMesh = nullptr;

void** g_rendererBasePtr = nullptr;
void** g_rendererPtr = nullptr;
RenderEntryPoolRaw** g_renderEntryPoolPtr = nullptr;
RenderQueueTableRaw** g_renderQueuesPtr = nullptr;
uint8_t** g_staticMeshRendererPtr = nullptr;
uint8_t** g_skinnedMeshRendererPtr = nullptr;
uint8_t** g_lightManagerPtr = nullptr;
void** g_playerManagerPtr = nullptr;
void** g_windManagerPtr = nullptr;

const uint32_t* g_shaderComboFlags = nullptr;
VC71Vector<uint32_t>* g_staticMeshQualityMasks = nullptr;
VC71Vector<uint32_t>* g_skinnedMeshQualityMasks = nullptr;

// ---------------------------------------------------------------------------
// Per-frame snapshot & worker scratch buffers (zero alloc after warmup)
// ---------------------------------------------------------------------------

struct WindAffectorSphere {
    float x, y, z;
    float radiusSq;
};

struct DynamicLightSphere {
    float x, y, z;
    float radius;
};

constexpr uint32_t kMaxWindAffectors = 32u;
constexpr uint32_t kMaxDynamicLights = 32u;

struct FrameSnapshot {
    bool valid = false;
    void* mainView = nullptr;
    void* viewDup = nullptr;
    Mat4 camMat;
    Mat4 dupCamMat;
    Mat4 viewProj;
    double dupCamPosD[3] = {0.0, 0.0, 0.0};
    alignas(16) float camRelViewProjF[16] = {};
    bool hasCamRelViewProjD = false;
    FrustumRaw frustum;
    float invZoom = 1.0f;
    uint32_t frameOrdinal = 0;

    float lodScale = 1.0f;
    bool shaderLodEnabled = false;
    float shaderLodThresholds[4] = {};

    uint32_t raPath = 0;
    bool useLodAsQuality = false;
    const uint32_t* qualityMasksFirst = nullptr;
    uint32_t qualityMasksCount = 0;

    bool smrEnabled = true;
    bool smrCullMaterials = true;
    bool smrForceLod0 = false;
    int32_t smrMaxLightmapLod = 9;
    bool allowOvergrowth = true;
    bool qualityUsesLightmaps = true;

    Vec3 staticSunColor{1.0f, 1.0f, 1.0f};
    Vec3 skyLightDir{0.0f, -1.0f, 0.0f};
    Vec3 skyLightColor{1.0f, 1.0f, 1.0f};
    bool hasSkyLight = false;
    Vec3 treeSunColor{1.0f, 1.0f, 1.0f};
    Vec3 treeAmbientColor{0.5f, 0.5f, 0.5f};
    Vec3 staticSkyColor{0.5f, 0.5f, 0.5f};

    // SkinnedMesh full-parallel snapshot fields
    bool skmEnabled = true;
    bool skmLitPath = true;
    bool skmFlag69C = false;
    bool skmExpansionPack = false;
    int skmMode = 0;
    uint32_t skmVideoQuality = 0;
    float skmShaderLodDist = 100.0f;
    float skmShadowSunScalePower = 1.0f;
    Vec2 skmShadowSunHeightFade{0.0f, 1.0f};
    double skmPostTime = 0.0;
    double skmFadeSeconds = 1.0;
    Vec3 skmSunColor{1.0f, 1.0f, 1.0f};
    Vec3 skmSunSpecColor{1.0f, 1.0f, 1.0f};
    Vec3 skmSkyColor{0.5f, 0.5f, 0.5f};
    const uint32_t* skmQualityMasksFirst = nullptr;
    uint32_t skmQualityMasksCount = 0;
    uint8_t* lightMgr = nullptr;
    FnSampleShadowMap fnSampleShadow = nullptr;
    FnSampleShadowMap fnSampleShadowIO = nullptr;
    void* localPlayer1PRoot = nullptr;

    // BundledMesh snapshot fields (Wave 4D)
    bool bmEnabled = false;
    bool bmUseShaderLod = false;
    const uint32_t* bmQualityMasksFirst = nullptr;
    uint32_t bmQualityMasksCount = 0;
    EngineTextureRaw* bmEnvTex = nullptr;

    float globalWindSpeed = 0.0f;
    uint32_t activeWindAffectorCount = 0;
    bool tooManyWindAffectors = false;
    WindAffectorSphere windAffectors[kMaxWindAffectors]{};

    uint32_t dynLightCount = 0;
    bool forceAllDynamicLights = false;
    DynamicLightSphere dynLights[kMaxDynamicLights]{};

    void* transparencyQueue = nullptr;
    uint8_t** poolEntries = nullptr;
};

struct VC71SetNode {
    VC71SetNode* left;    // +0x00
    VC71SetNode* parent;  // +0x04
    VC71SetNode* right;   // +0x08
    void* value;          // +0x0C
    uint8_t color;        // +0x10
    uint8_t isNil;        // +0x11
};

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

struct PendingQueueItem {
    void* queue;
    uint8_t* entry;
    void* desiredLightMap; // IDirect3DBaseTexture9* (COM swap on main thread)
};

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

// Conservative exact retail sphere test matching LightManager::gatherLightsForGeometry (0x100F1EB0):
// returns false immediately when no dynamic lights are visible this frame.
inline bool geometryIntersectsDynamicLight(const FrameSnapshot& snap, void* geom) {
    if (snap.forceAllDynamicLights) return true;
    if (snap.dynLightCount == 0u) return false;
    if (!geom) return true;
    using FnGetMat4Ptr = const Mat4* (__attribute__((thiscall)) *)(void*);
    using FnGetFloat   = float (__attribute__((thiscall)) *)(void*);
    void** gVt = vtblOf(geom);
    const Mat4* m = reinterpret_cast<FnGetMat4Ptr>(gVt[0x48 / 4])(geom);
    if (!m) return true;
    const float rad = reinterpret_cast<FnGetFloat>(gVt[0x44 / 4])(geom);
    const Vec3 pos{m->m[12], m->m[13], m->m[14]};
    return sphereIntersectsAnyDynamicLight(snap, pos, rad);
}

constexpr uint32_t kPoolChunkSize = 32u;
constexpr uint32_t kShaderCacheMask = 255u;

struct ShaderLookupEntry {
    uint32_t key = 0xFFFFFFFFu;
    void* shader = nullptr;
};

struct alignas(64) WorkerScratch {
    std::vector<PendingQueueItem> items;
    std::vector<uint8_t*> fallbackStatic;
    uint32_t culledMaterials = 0;
    uint32_t poolCur = 0;
    uint32_t poolEnd = 0;
    ShaderLookupEntry staticShaderCache[kShaderCacheMask + 1u];
    ShaderLookupEntry skinnedShaderCache[kShaderCacheMask + 1u];

    inline uint32_t claimPoolSlot(std::atomic<uint32_t>& nextPoolSlot) {
        if (poolCur == poolEnd) {
            poolCur = nextPoolSlot.fetch_add(kPoolChunkSize, std::memory_order_relaxed);
            poolEnd = poolCur + kPoolChunkSize;
        }
        return poolCur++;
    }

    inline void* lookupStaticShader(uint32_t key) {
        ShaderLookupEntry& e = staticShaderCache[((key ^ (key >> 16) ^ (key >> 7)) * 2654435761u >> 24) & kShaderCacheMask];
        if (e.key == key) return e.shader;
        AcquireSRWLockExclusive(&g_shaderLookupLock);
        void* s = g_findShaderBits(key);
        ReleaseSRWLockExclusive(&g_shaderLookupLock);
        e.key = key;
        e.shader = s;
        return s;
    }

    inline void* lookupSkinnedShader(uint32_t key) {
        ShaderLookupEntry& e = skinnedShaderCache[(key * 2654435761u >> 24) & kShaderCacheMask];
        if (e.key == key) return e.shader;
        AcquireSRWLockExclusive(&g_shaderLookupLock);
        void* s = g_skinnedFindShaderBits(key);
        ReleaseSRWLockExclusive(&g_shaderLookupLock);
        e.key = key;
        e.shader = s;
        return s;
    }
};

struct SkinnedWorkItem {
    uint8_t* skm;
    uint8_t isCaster;
};

FrameSnapshot g_cachedSnap{};
WorkerScratch g_workerScratch[kMaxWorkers];
std::vector<uint8_t*> g_staticBatch;
std::vector<SkinnedWorkItem> g_skinnedBatch;
std::vector<void*> g_mainFallback;
std::vector<uint8_t> g_mainFallbackKind; // 0=other, 1=staticFb, 2=bundled, 3=skinned

struct EnqueueWorkCtx {
    const FrameSnapshot* snap;
    uint8_t* const* staticMeshes;
    uint32_t staticCount;
    const SkinnedWorkItem* skinnedMeshes;
    uint32_t skinnedCount;
    std::atomic<uint32_t> nextPoolSlot{0};
};

// ---------------------------------------------------------------------------
// Telemetry (QPC breakdown)
// ---------------------------------------------------------------------------

uint64_t g_statCalls = 0;
uint64_t g_statStaticFast = 0;
uint64_t g_statStaticEntries = 0;
uint64_t g_statStaticFallback = 0;
uint64_t g_statSkinnedPrepped = 0;
uint64_t g_statBundledCount = 0;
uint64_t g_statSkinnedCount = 0;
uint64_t g_statOtherCount = 0;
uint64_t g_statHeightProbesRun = 0;
uint64_t g_statHeightProbesSkipped = 0;
uint64_t g_statHpNew = 0;
uint64_t g_statHpMiss = 0;
uint64_t g_statHpUrgent = 0;
uint64_t g_statHpAged = 0;
uint64_t g_statExtFast = 0;
uint64_t g_statExtFallback = 0;
uint64_t g_statExtFbWind = 0;
uint64_t g_statExtFbLm = 0;
uint64_t g_statExtFbLod = 0;
uint64_t g_statDynLightFrames = 0;
uint64_t g_statDynLightKeptFast = 0;
uint64_t g_statDynLightHitFb = 0;

// ---------------------------------------------------------------------------
// Spatial-temporal height-probe cache for SkinnedMesh & BundledMesh
// ---------------------------------------------------------------------------
// Retail SkinnedMesh::draw calls updateHeightOverTerrain() unconditionally EVERY frame
// (3 ObjectManager::intersectLine collision raycasts per soldier per frame -> ~160-300
// raycasts/frame!), and BundledMesh::draw runs it every 2 frames even for parked vehicles.
// The probe ONLY writes client-side ambient/hemi lighting fade fields (heightOverTerrain,
// sunHeight, underRoof) which are already exponentially smoothed over ~0.5s in draw().
// We cache (ptr, lastFrame, lastPos) and skip redundant probes while refreshing immediately
// on first draw (lastDrawnFrame==0), teleport/fast motion (>0.8m), every ~4 frames while
// moving, and every ~16 frames while stationary.

struct HeightProbeSlot {
    void* ptr = nullptr;
    uint32_t lastSeenFrame = 0;
    double lastTime = -10.0;
    float x = 0.0f;
    float y = 0.0f;
    float z = 0.0f;
};

constexpr uint32_t kHeightSetMask = 1023u; // 1024 sets x 4 ways = 4096 slots (~128 KB), zero active thrashing
constexpr uint32_t kHeightWays = 4u;
HeightProbeSlot g_heightCache[(kHeightSetMask + 1u) * kHeightWays];

bool shouldRunHeightProbe(void* mesh, uint32_t frame, double nowSec, float x, float y, float z,
                          bool isBrandNew, uint32_t& probesThisFrame) {
    const uintptr_t h = (reinterpret_cast<uintptr_t>(mesh) * 2654435761u) >> 16;
    HeightProbeSlot* setBase = &g_heightCache[(h & kHeightSetMask) * kHeightWays];

    HeightProbeSlot* found = nullptr;
    HeightProbeSlot* lru = &setBase[0];
    for (uint32_t w = 0; w < kHeightWays; ++w) {
        if (setBase[w].ptr == mesh) {
            found = &setBase[w];
            break;
        }
        if (setBase[w].ptr == nullptr) {
            lru = &setBase[w];
        } else if (lru->ptr != nullptr && setBase[w].lastSeenFrame < lru->lastSeenFrame) {
            lru = &setBase[w];
        }
    }

    if (!found || isBrandNew || nowSec < found->lastTime) {
        // Amortize bursts of newly visible meshes (e.g. camera snap / spawn wave) to <= 6/frame
        // so collision raycasts never cause 1.5-2.0ms spikes; deferred meshes run on the next frame (~5ms).
        if (!found && probesThisFrame >= 6u) {
            ++g_statHeightProbesSkipped;
            return false;
        }
        HeightProbeSlot& s = found ? *found : *lru;
        s.ptr = mesh;
        s.lastSeenFrame = frame;
        s.lastTime = nowSec;
        s.x = x;
        s.y = y;
        s.z = z;
        ++g_statHeightProbesRun;
        if (isBrandNew) ++g_statHpNew;
        else ++g_statHpMiss;
        ++probesThisFrame;
        return true;
    }

    HeightProbeSlot& s = *found;
    s.lastSeenFrame = frame;

    const double ageSec = nowSec - s.lastTime;
    const float dx = x - s.x;
    const float dy = y - s.y;
    const float dz = z - s.z;
    const float distSq = dx * dx + dy * dy + dz * dz;
    const double stagger = static_cast<double>((reinterpret_cast<uintptr_t>(mesh) >> 6) & 7u) * 0.02;

    const bool teleport = (distSq >= 100.0f); // >= 10m teleport: immediate
    const bool urgent = teleport || ((probesThisFrame < 4u) &&
                        ((distSq >= 25.0f) || (distSq >= 4.0f && ageSec >= 0.08)));
    bool need = urgent;
    if (!need) {
        // Amortize non-urgent refreshes to <= 2 per frame so no frame spikes when many soldiers appear.
        if (probesThisFrame < 2u) {
            if (distSq >= 0.09f) {
                need = (ageSec >= 0.16 + stagger); // moving >= 30cm: ~5-6 Hz (still 3x faster than 0.5s fade)
            } else {
                need = (ageSec >= 0.50 + stagger * 2.0); // stationary (< 30cm): ~1.5-2 Hz
            }
        }
    }

    if (need) {
        s.lastTime = nowSec;
        s.x = x;
        s.y = y;
        s.z = z;
        ++g_statHeightProbesRun;
        if (urgent) ++g_statHpUrgent;
        else ++g_statHpAged;
        ++probesThisFrame;
        return true;
    }

    ++g_statHeightProbesSkipped;
    return false;
}

int64_t g_ticksTotal = 0;
int64_t g_ticksClassify = 0;
int64_t g_ticksHeightProbe = 0;
int64_t g_ticksParallel = 0;
int64_t g_ticksMerge = 0;
int64_t g_ticksFallbackStatic = 0;
int64_t g_ticksFallbackLoop = 0;

// ---------------------------------------------------------------------------
// Helper inline accessors
// ---------------------------------------------------------------------------

template <typename T>
inline T& fieldAt(void* base, uintptr_t off) {
    return *reinterpret_cast<T*>(static_cast<uint8_t*>(base) + off);
}

template <typename T>
inline const T& cfieldAt(const void* base, uintptr_t off) {
    return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(base) + off);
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

inline void computeCamRelViewProjD(const Mat4& camMat, const Mat4& projMat,
                                   double outCamPos[3], double outCamRelVp[16]) {
    outCamPos[0] = static_cast<double>(camMat.m[12]);
    outCamPos[1] = static_cast<double>(camMat.m[13]);
    outCamPos[2] = static_cast<double>(camMat.m[14]);

    double invRot[16] = {
        static_cast<double>(camMat.m[0]), static_cast<double>(camMat.m[4]), static_cast<double>(camMat.m[8]),  0.0,
        static_cast<double>(camMat.m[1]), static_cast<double>(camMat.m[5]), static_cast<double>(camMat.m[9]),  0.0,
        static_cast<double>(camMat.m[2]), static_cast<double>(camMat.m[6]), static_cast<double>(camMat.m[10]), 0.0,
        0.0,                              0.0,                              0.0,                               1.0
    };
    for (int r = 0; r < 4; ++r) {
        const double a0 = invRot[r * 4 + 0];
        const double a1 = invRot[r * 4 + 1];
        const double a2 = invRot[r * 4 + 2];
        const double a3 = invRot[r * 4 + 3];
        for (int c = 0; c < 4; ++c) {
            outCamRelVp[r * 4 + c] =
                a0 * static_cast<double>(projMat.m[0 + c]) +
                a1 * static_cast<double>(projMat.m[4 + c]) +
                a2 * static_cast<double>(projMat.m[8 + c]) +
                a3 * static_cast<double>(projMat.m[12 + c]);
        }
    }
}

inline uint32_t fastStaticMatCount(size_t byteSpan) {
    if (byteSpan == kStaticMeshMaterialSize) return 1u;
    if (byteSpan == kStaticMeshMaterialSize * 2u) return 2u;
    if (byteSpan == kStaticMeshMaterialSize * 3u) return 3u;
    return static_cast<uint32_t>(byteSpan / kStaticMeshMaterialSize);
}

// O(1) exact OBB-vs-frustum test equivalent to BoxCorners(bounds, world).outside(frustum).
// Retail considers a box outside a plane iff all 8 world corners satisfy dot(c, n) + d > 0.
inline bool obbOutsideFrustum(const LocalBoundingBoxRaw& bounds, const Mat4& world, const FrustumRaw& frustum) {
    const float* m = world.m;
    const float minX = bounds.minPt.x, minY = bounds.minPt.y, minZ = bounds.minPt.z;
    const float maxX = bounds.maxPt.x, maxY = bounds.maxPt.y, maxZ = bounds.maxPt.z;

    for (int p = 0; p < 6; ++p) {
        const Plane3& pl = frustum.planes[p];
        const float nx = pl.nx;
        const float ny = pl.ny;
        const float nz = pl.nz;

        const float lx = m[0] * nx + m[1] * ny + m[2]  * nz;
        const float ly = m[4] * nx + m[5] * ny + m[6]  * nz;
        const float lz = m[8] * nx + m[9] * ny + m[10] * nz;
        const float ld = m[12] * nx + m[13] * ny + m[14] * nz + pl.d;

        const float px = (lx >= 0.0f) ? minX : maxX;
        const float py = (ly >= 0.0f) ? minY : maxY;
        const float pz = (lz >= 0.0f) ? minZ : maxZ;

        if (px * lx + py * ly + pz * lz + ld > 0.0f) {
            return true;
        }
    }
    return false;
}

inline void swapD3DTextureMainThread(void*& slot, void* incoming) {
    if (slot == incoming) return;
    if (slot) {
        reinterpret_cast<FnComRelease>(vtblOf(slot)[2])(slot);
    }
    slot = incoming;
    if (incoming) {
        reinterpret_cast<FnComAddRef>(vtblOf(incoming)[1])(incoming);
    }
}

// ---------------------------------------------------------------------------
// Parallel worker implementation for StaticMesh + SkinnedMesh bone prep
// ---------------------------------------------------------------------------

void processStaticMeshOnWorker(uint8_t* sm, const FrameSnapshot& snap, WorkerScratch& scratch,
                               std::atomic<uint32_t>& nextPoolSlot) {
    const float transparency = cfieldAt<float>(sm, 0x1E8);
    if (transparency < 0.0000099999997f) return;

    uint8_t* tmpl = fieldAt<uint8_t*>(sm, 0x280);
    if (!tmpl || !cfieldAt<void*>(tmpl, 0x154)) return;

    const Mat4* transform = cfieldAt<const Mat4*>(sm, 0x284);
    if (!transform) return;

    // 1. Camera distance
    const float dx = snap.camMat.m[12] - transform->m[12];
    const float dy = snap.camMat.m[13] - transform->m[13];
    const float dz = snap.camMat.m[14] - transform->m[14];
    const float distance = static_cast<float>(std::sqrt(
        static_cast<double>(dz) * dz + static_cast<double>(dy) * dy + static_cast<double>(dx) * dx));
    fieldAt<float>(sm, 0x288) = distance;
    fieldAt<float>(sm, 0x258) = distance; // op.tail220 (+0x38 + 0x220)

    // 2. LOD selection (identical math to StaticMesh::drawVanilla)
    const uint32_t geomIdx = cfieldAt<uint32_t>(sm, 0x314);
    const uint32_t curLod  = cfieldAt<uint32_t>(sm, 0x318);
    const uint8_t lodExplicit = cfieldAt<uint8_t>(sm, 0x357);

    if (!lodExplicit) {
        const float* radii = cfieldAt<const float*>(sm, 0x360);
        const float radius = radii[geomIdx];
        const float lodDistance = snap.invZoom * distance - radius;

        int selected = 0;
        const uint32_t* lodCounts = cfieldAt<const uint32_t*>(sm, 0x370);
        int i = static_cast<int>(lodCounts[geomIdx]) - 1;
        if (i >= 0) {
            const StaticMeshGeomRaw* geoms = cfieldAt<const StaticMeshGeomRaw*>(tmpl, 0xE0);
            const float* switchDistances = geoms[geomIdx].lodDistances.first;
            const float scale = snap.lodScale;
            for (; i >= 0; --i) {
                if (scale * switchDistances[i] < lodDistance) {
                    selected = i + 1;
                    break;
                }
            }
        }

        uint32_t shaderLod = 0;
        if (snap.shaderLodEnabled) {
            for (int b = 3; b >= 0; --b) {
                if (lodDistance > snap.shaderLodThresholds[b]) {
                    shaderLod = static_cast<uint32_t>(b + 1);
                    break;
                }
            }
        }
        fieldAt<uint32_t>(sm, 0x320) = shaderLod;

        if (selected != static_cast<int>(curLod) || (snap.smrForceLod0 && curLod != 0)) {
            // Rare LOD change: defer to main thread where setLod() can safely touch m_map260 / loadLightmap.
            scratch.fallbackStatic.push_back(sm);
            return;
        }
    }

    // 3. Inverse transform (rare dirty refresh)
    if (cfieldAt<uint8_t>(sm, 0x358)) {
        g_mat4FullInvert(transform, reinterpret_cast<Mat4*>(sm + 0x290));
        fieldAt<uint8_t>(sm, 0x358) = 0;
    }

    // 4. Update RaObjectParameters (pure per-instance writes, camera-relative double WVP for 4km/8km precision)
    float* wvp = reinterpret_cast<float*>(sm + 0xCC);
    mat4CamRelWvpD(wvp, transform->m, snap);
    std::memcpy(sm + 0x44, transform->m, 64);

    const float* invM = reinterpret_cast<const float*>(sm + 0x290);
    const double cx = snap.dupCamPosD[0];
    const double cy = snap.dupCamPosD[1];
    const double cz = snap.dupCamPosD[2];
    fieldAt<float>(sm, 0x1F0) = static_cast<float>((static_cast<double>(invM[8]) * cz + static_cast<double>(invM[4]) * cy + cx * static_cast<double>(invM[0])) + static_cast<double>(invM[12]));
    fieldAt<float>(sm, 0x1F4) = static_cast<float>((static_cast<double>(invM[1]) * cx + static_cast<double>(invM[9]) * cz + static_cast<double>(invM[5]) * cy) + static_cast<double>(invM[13]));
    fieldAt<float>(sm, 0x1F8) = static_cast<float>((static_cast<double>(invM[2]) * cx + static_cast<double>(invM[10]) * cz + static_cast<double>(invM[6]) * cy) + static_cast<double>(invM[14]));
    fieldAt<float>(sm, 0x1FC) = 1.0f;

    fieldAt<float>(sm, 0x24C) = invM[4];
    fieldAt<float>(sm, 0x250) = invM[5];
    fieldAt<float>(sm, 0x254) = invM[6];

    bool casterThisFrame = false;
    const uint8_t* casterRec = cfieldAt<const uint8_t*>(sm, 0x34C);
    if (casterRec) {
        const uint32_t stamped = cfieldAt<uint32_t>(sm, 0x350);
        if (stamped == snap.frameOrdinal) {
            casterThisFrame = true;
        }
    }
    fieldAt<uint8_t>(sm, 0x355) = casterThisFrame ? 1u : 0u;
    if (casterThisFrame) {
        mat4FullMult(reinterpret_cast<float*>(sm + 0x110), transform->m,
                     reinterpret_cast<const float*>(casterRec + 0x2F8));
        mat4FullMult(reinterpret_cast<float*>(sm + 0x198), transform->m,
                     reinterpret_cast<const float*>(casterRec + 0x3B8));
    }

    // 5. Clear point-light vector (visibleLights guaranteed empty for fast path)
    auto& lightVec = fieldAt<VC71Vector<void*>>(sm, 0x2D0);
    lightVec.last = lightVec.first;
    fieldAt<uint8_t>(sm, 0x354) = 0;

    // 6. Sun direction in object space
    float sunDir[3] = {0.0f, 0.0f, 0.0f};
    if (snap.hasSkyLight) {
        const Vec3& d = snap.skyLightDir;
        sunDir[0] = (invM[4] * d.y + invM[8]  * d.z) + d.x * invM[0];
        sunDir[1] = (invM[1] * d.x + invM[5]  * d.y) + invM[9]  * d.z;
        sunDir[2] = (invM[2] * d.x + invM[6]  * d.y) + invM[10] * d.z;
    }

    // 7. Quality mask & material loop
    const uint32_t maxMaskIdx = (snap.qualityMasksCount > 0u) ? (snap.qualityMasksCount - 1u) : 0u;
    uint32_t maskIndex = snap.raPath;
    if (snap.useLodAsQuality) {
        maskIndex = (curLod > maxMaskIdx) ? maxMaskIdx : curLod;
    } else if (snap.shaderLodEnabled && cfieldAt<uint32_t>(sm, 0x320) > maskIndex) {
        maskIndex = cfieldAt<uint32_t>(sm, 0x320);
    }
    if (maskIndex > maxMaskIdx) maskIndex = maxMaskIdx;
    const uint32_t qualityMask = (snap.qualityMasksFirst && snap.qualityMasksCount > 0u)
        ? snap.qualityMasksFirst[maskIndex]
        : 0u;

    const auto* matVec = cfieldAt<const VC71Vector<uint8_t>*>(sm, 0x310);
    if (!matVec || !matVec->first || matVec->last <= matVec->first) {
        fieldAt<uint32_t>(sm, 0x20) = snap.frameOrdinal;
        return;
    }

    const size_t byteSpan = static_cast<size_t>(matVec->last - matVec->first);
    const uint32_t matCount = fastStaticMatCount(byteSpan);

    const bool transparent = transparency < 1.0f;
    const bool isVegetation = cfieldAt<uint8_t>(tmpl, 0x29E) != 0;
    const bool noLightmap = cfieldAt<uint8_t>(sm, 0x35A) != 0;
    const EngineTextureRaw* lightmapTex = cfieldAt<const EngineTextureRaw*>(sm, 0x26C);
    const bool tmplFinished = cfieldAt<uint8_t>(tmpl, 0x185) != 0;
    const bool canUseLightmap = !noLightmap && tmplFinished && snap.qualityUsesLightmaps &&
                                lightmapTex != nullptr &&
                                static_cast<int32_t>(curLod) <= snap.smrMaxLightmapLod;

    // StaticMesh::getFlags (+0xC4, verified RendDX9.dll 0x10104130) reads m_dword32C directly.
    const uint32_t geomFlags = cfieldAt<uint32_t>(sm, 0x32C);
    const bool clearBit8 = (geomFlags & 1u) != 0;

    for (uint32_t i = 0; i < matCount; ++i) {
        fieldAt<uint32_t>(sm, 0x31C) = i;
        uint8_t* mat = matVec->first + i * kStaticMeshMaterialSize;

        if (snap.smrCullMaterials) {
            const auto& bounds = cfieldAt<LocalBoundingBoxRaw>(mat, 0x198);
            if (obbOutsideFrustum(bounds, *transform, snap.frustum)) {
                ++scratch.culledMaterials;
                continue;
            }
        }

        // Claim pre-constructed entry from worker-local chunk of g_renderEntryPool
        const uint32_t slot = scratch.claimPoolSlot(nextPoolSlot);
        uint8_t* entry = snap.poolEntries[slot];
        fieldAt<uint32_t>(entry, 0x114) = 0; // lighting.tail10C
        fieldAt<uint32_t>(entry, 0x13C) = 0; // techniqueKey
        fieldAt<void*>(entry, 0x000) = mat;
        fieldAt<void*>(entry, 0x004) = mat + 0x2C;
        fieldAt<void*>(entry, 0x118) = sm + 0x38;

        auto* sun = fieldAt<RaLightRecordRaw*>(entry, 0x128);
        sun->color[0] = snap.staticSunColor.x;
        sun->color[1] = snap.staticSunColor.y;
        sun->color[2] = snap.staticSunColor.z;
        sun->scaled24 = 0.0f;
        sun->direction[0] = sunDir[0];
        sun->direction[1] = sunDir[1];
        sun->direction[2] = sunDir[2];

        // materialShaderBits (read-only)
        const uint8_t* shaderMat = cfieldAt<const uint8_t*>(mat, 0x28);
        const uint32_t combo = cfieldAt<uint32_t>(shaderMat, 0x24);
        uint32_t bits = g_shaderComboFlags[combo];
        if (clearBit8) bits &= ~8u;
        if (canUseLightmap) bits |= 1u;
        if (casterThisFrame) bits |= 0x200u;
        if (cfieldAt<uint32_t>(mat, 0x17C) == 2u) bits |= 0x800u;

        void* shader = nullptr;
        if (!isVegetation) {
            shader = scratch.lookupStaticShader(qualityMask & bits);
        } else if (cfieldAt<uint8_t>(mat, 0x1EC) != 0) {
            const float f = cfieldAt<float>(sm, 0x25C);
            sun->color[0] = (f * snap.treeSunColor.x) * f;
            sun->color[1] = (f * snap.treeSunColor.y) * f;
            sun->color[2] = (f * snap.treeSunColor.z) * f;
            shader = scratch.lookupStaticShader(qualityMask & (casterThisFrame ? 0xF0000200u : 0xF0000000u));

            float* ogAmb = reinterpret_cast<float*>(entry + 0x58);
            ogAmb[0] = f * snap.treeAmbientColor.x;
            ogAmb[1] = f * snap.treeAmbientColor.y;
            ogAmb[2] = f * snap.treeAmbientColor.z;
            ogAmb[3] = 1.0f;

            fieldAt<float>(sm, 0x204) = snap.globalWindSpeed;
        } else {
            uint32_t key = casterThisFrame ? 0x200u : 0u;
            key |= (bits & 4u) ? 0xF9000000u : 0xFA000000u;
            shader = scratch.lookupStaticShader(qualityMask & key);

            const float f = cfieldAt<float>(sm, 0x25C);
            const float f2 = f * f;
            sun->color[0] *= f2;
            sun->color[1] *= f2;
            sun->color[2] *= f2;
            sun->scaled24 *= f2;

            float* ogAmb = reinterpret_cast<float*>(entry + 0x58);
            ogAmb[0] = f * snap.staticSkyColor.x;
            ogAmb[1] = f * snap.staticSkyColor.y;
            ogAmb[2] = f * snap.staticSkyColor.z;
            ogAmb[3] = 1.0f;
        }

        // Lightmap offset + deferred main-thread COM swap
        void* desiredLm = nullptr;
        if (lightmapTex && (bits & 1u) != 0) {
            desiredLm = lightmapTex->baseTexture;
            float* lmOff = reinterpret_cast<float*>(entry + 0x38);
            lmOff[0] = cfieldAt<float>(sm, 0x270);
            lmOff[1] = cfieldAt<float>(sm, 0x274);
            lmOff[2] = cfieldAt<float>(sm, 0x278);
            lmOff[3] = cfieldAt<float>(sm, 0x27C);
        }

        fieldAt<void*>(entry, 0x138) = shader;
        void* queue = transparent ? snap.transparencyQueue : (shader ? cfieldAt<void*>(shader, 0x04) : nullptr);
        if (queue) {
            scratch.items.push_back(PendingQueueItem{queue, entry, desiredLm});
        }
    }

    fieldAt<uint32_t>(sm, 0x20) = snap.frameOrdinal;
}

void processSkinnedMeshFullOnWorker(const SkinnedWorkItem& job, const FrameSnapshot& snap,
                                    WorkerScratch& scratch, std::atomic<uint32_t>& nextPoolSlot) {
    uint8_t* skm = job.skm;
    const float transparency = cfieldAt<float>(skm, 0x510);
    if (transparency < 0.0000099999997f) return;

    const Mat4* transform = cfieldAt<const Mat4*>(skm, 0x5C);
    if (!transform) return;

    // 1. Camera distance
    const float dx = snap.dupCamMat.m[12] - transform->m[12];
    const float dy = snap.dupCamMat.m[13] - transform->m[13];
    const float dz = snap.dupCamMat.m[14] - transform->m[14];
    const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
    fieldAt<float>(skm, 0x344) = distance;
    fieldAt<float>(skm, 0x580) = distance;

    // 2. LOD selection + bone palette assembly
    g_skinnedUpdateLod(skm);
    g_skinnedUpdateBones(skm);

    const auto* matVec = cfieldAt<const VC71Vector<uint8_t>*>(skm, 0x38);
    if (!matVec || !matVec->first || matVec->last <= matVec->first) {
        fieldAt<uint32_t>(skm, 0x20) = snap.frameOrdinal;
        return;
    }
    const uint32_t matCount = static_cast<uint32_t>(
        static_cast<size_t>(matVec->last - matVec->first) / kSkinnedMeshMaterialSize);
    if (matCount == 0) {
        fieldAt<uint32_t>(skm, 0x20) = snap.frameOrdinal;
        return;
    }
    if (matCount > 4u) {
        scratch.fallbackStatic.push_back(skm);
        return;
    }

    // 3. Cheap lighting flag
    fieldAt<uint8_t>(skm, 0x348) = (snap.skmShaderLodDist <= distance || snap.skmMode == 2) ? 1u : 0u;

    // 4. Inverse world transform (m_matrix60; m_matrixA0/E0/120 are unused on the lit path)
    g_mat4FullInvert(transform, reinterpret_cast<Mat4*>(skm + 0x60));

    // 5. Hemi / simple shadow map factor (read-only immutable map tables)
    const float px = transform->m[12];
    const float pz = transform->m[14];
    const float hemiA = snap.fnSampleShadow(snap.lightMgr, px, pz);
    const bool below = snap.fnSampleShadowIO(snap.lightMgr, px, pz) < 0.5f;
    const uint8_t underRoof = cfieldAt<uint8_t>(skm, 0x50);
    double factor = 1.0;
    if (underRoof) {
        factor = below ? static_cast<double>(hemiA) : 1.0;
    } else if (!below) {
        const float height = cfieldAt<float>(skm, 0x4C);
        const float denom = snap.skmShadowSunHeightFade.y - snap.skmShadowSunHeightFade.x;
        float c = (denom != 0.0f) ? ((height - snap.skmShadowSunHeightFade.x) / denom) : 1.0f;
        if (c >= 1.0f) c = 1.0f;
        if (c <= 0.0f) c = 0.0f;
        factor = static_cast<double>(c) + (1.0 - static_cast<double>(c)) * static_cast<double>(hemiA);
    }
    const float hemiFactor = static_cast<float>(
        std::pow(factor, static_cast<double>(snap.skmShadowSunScalePower)));

    // 6. Ease m_float354 toward 1.0f
    const double elapsed = snap.skmPostTime - cfieldAt<double>(skm, 0x358);
    fieldAt<double>(skm, 0x358) = snap.skmPostTime;
    double t = (snap.skmFadeSeconds > 0.0) ? (elapsed / snap.skmFadeSeconds) : 1.0;
    if (!(t >= 0.0)) t = 0.0;
    if (t > 1.0) t = 1.0;
    const float cur354 = cfieldAt<float>(skm, 0x354);
    fieldAt<float>(skm, 0x354) = static_cast<float>(cur354 + t * (1.0 - static_cast<double>(cur354)));

    // 7. Clear point-light vectors (visibleLights guaranteed empty for fast path)
    auto& lightVec = fieldAt<VC71Vector<void*>>(skm, 0x164);
    lightVec.last = lightVec.first;
    auto& lightRecVec = fieldAt<VC71Vector<uint8_t>>(skm, 0x584);
    lightRecVec.last = lightRecVec.first;

    // 8. Populate RaObjectParameters at skm + 0x360 (camera-relative double WVP for 4km/8km precision)
    mat4CamRelWvpD(reinterpret_cast<float*>(skm + 0x3F4), transform->m, snap);
    std::memcpy(skm + 0x36C, transform->m, 64);

    const float* invM = reinterpret_cast<const float*>(skm + 0x60);
    const double cx = snap.dupCamPosD[0];
    const double cy = snap.dupCamPosD[1];
    const double cz = snap.dupCamPosD[2];
    fieldAt<float>(skm, 0x518) = static_cast<float>((static_cast<double>(invM[8]) * cz + static_cast<double>(invM[4]) * cy + static_cast<double>(invM[0]) * cx) + static_cast<double>(invM[12]));
    fieldAt<float>(skm, 0x51C) = static_cast<float>((static_cast<double>(invM[9]) * cz + static_cast<double>(invM[5]) * cy + static_cast<double>(invM[1]) * cx) + static_cast<double>(invM[13]));
    fieldAt<float>(skm, 0x520) = static_cast<float>((static_cast<double>(invM[10]) * cz + static_cast<double>(invM[6]) * cy + static_cast<double>(invM[2]) * cx) + static_cast<double>(invM[14]));
    fieldAt<float>(skm, 0x524) = 1.0f;

    fieldAt<float>(skm, 0x574) = invM[4];
    fieldAt<float>(skm, 0x578) = invM[5];
    fieldAt<float>(skm, 0x57C) = invM[6];

    fieldAt<uint32_t>(skm, 0x558) = cfieldAt<uint32_t>(skm, 0x48); // heightOverTerrain
    fieldAt<float>(skm, 0x560) = snap.skmSkyColor.x;
    fieldAt<float>(skm, 0x564) = snap.skmSkyColor.y;
    fieldAt<float>(skm, 0x568) = snap.skmSkyColor.z;

    const bool casterThisFrame = (job.isCaster != 0);
    if (casterThisFrame) {
        const uint8_t* casterRec = cfieldAt<const uint8_t*>(skm, 0x33C);
        if (casterRec) {
            std::memcpy(skm + 0x438, casterRec + 0x2F8, 64);
            std::memcpy(skm + 0x4C0, casterRec + 0x3B8, 64);
            std::memcpy(skm + 0x47C, casterRec + 0x338, 64);
        }
    }

    // 9. Object-space sky light direction
    float skyDir[3] = {0.0f, 0.0f, 0.0f};
    if (snap.hasSkyLight) {
        const Vec3& d = snap.skyLightDir;
        skyDir[0] = invM[0] * d.x + invM[4] * d.y + invM[8]  * d.z;
        skyDir[1] = invM[1] * d.x + invM[5] * d.y + invM[9]  * d.z;
        skyDir[2] = invM[2] * d.x + invM[6] * d.y + invM[10] * d.z;
    }

    const Vec3 baseSun = snap.hasSkyLight ? snap.skyLightColor : snap.skmSunColor;
    const float sunR = hemiFactor * baseSun.x;
    const float sunG = hemiFactor * baseSun.y;
    const float sunB = hemiFactor * baseSun.z;
    const float specR = hemiFactor * snap.skmSunSpecColor.x;
    const float specG = hemiFactor * snap.skmSunSpecColor.y;
    const float specB = hemiFactor * snap.skmSunSpecColor.z;

    const bool translucent = (transparency < 1.0f);
    const uint32_t maxQIdx = (snap.skmQualityMasksCount > 0u) ? (snap.skmQualityMasksCount - 1u) : 0u;
    uint32_t qIdx = snap.raPath;
    if (snap.useLodAsQuality) {
        const uint32_t curLod = cfieldAt<uint32_t>(skm, 0x40);
        qIdx = (curLod > maxQIdx) ? maxQIdx : curLod;
    }
    if (qIdx > maxQIdx) qIdx = maxQIdx;
    const uint32_t qualityMask = (snap.skmQualityMasksFirst && snap.skmQualityMasksCount > 0u)
        ? snap.skmQualityMasksFirst[qIdx]
        : 0u;

    // 10. Emit one RenderQueueEntry per material (do NOT write shared material->shaderSlot +0x184!)
    for (uint32_t i = 0; i < matCount; ++i) {
        uint8_t* mat = matVec->first + i * kSkinnedMeshMaterialSize;

        uint32_t mask = 0x10u; // usehemimap
        if (cfieldAt<uint8_t>(mat, 0x188)) mask |= 2u; // hasNormalMap
        if (cfieldAt<uint8_t>(mat, 0x189)) mask |= 4u; // objSpaceNormalMap
        if (cfieldAt<uint8_t>(mat, 0x18B)) mask |= 8u; // hasEnvMap
        if (casterThisFrame) {
            mask |= 0x40u;
            if (snap.skmVideoQuality >= 3u && !snap.skmExpansionPack) {
                mask |= 0x100u;
            }
        }
        uint32_t bits = qualityMask & mask;
        if ((bits & 0x1Bu) == 0u) bits |= 1u;

        void* shader = scratch.lookupSkinnedShader(bits);
        if (!shader) continue;

        const uint32_t slot = scratch.claimPoolSlot(nextPoolSlot);
        uint8_t* entry = snap.poolEntries[slot];
        fieldAt<uint32_t>(entry, 0x114) = 0;
        fieldAt<uint32_t>(entry, 0x13C) = 0;
        fieldAt<void*>(entry, 0x000) = mat;
        fieldAt<void*>(entry, 0x004) = mat + 0x38;
        fieldAt<void*>(entry, 0x118) = skm + 0x360;
        fieldAt<void*>(entry, 0x138) = shader;
        fieldAt<void*>(entry, 0x04C) = skm + 0x180 + i * 0x68; // &m_bonePalettes[i][0]
        fieldAt<uint32_t>(entry, 0x050) = cfieldAt<uint32_t>(skm, 0x320 + i * 4); // m_boneCounts[i]

        auto* sun = fieldAt<RaLightRecordRaw*>(entry, 0x128);
        sun->color[0] = sunR;
        sun->color[1] = sunG;
        sun->color[2] = sunB;
        sun->specularColor[0] = specR;
        sun->specularColor[1] = specG;
        sun->specularColor[2] = specB;
        if (snap.hasSkyLight) {
            sun->direction[0] = skyDir[0];
            sun->direction[1] = skyDir[1];
            sun->direction[2] = skyDir[2];
        }

        void* queue = translucent ? snap.transparencyQueue : cfieldAt<void*>(shader, 0x04);
        scratch.items.push_back(PendingQueueItem{queue, entry, nullptr});
    }

    fieldAt<uint32_t>(skm, 0x20) = snap.frameOrdinal;
}

void enqueueWorkerSlice(uint32_t begin, uint32_t end, uint32_t workerIdx, void* rawCtx) {
    auto* ctx = static_cast<EnqueueWorkCtx*>(rawCtx);
    const FrameSnapshot& snap = *ctx->snap;
    const uint32_t wIdx = (workerIdx < kMaxWorkers) ? workerIdx : 0u;
    WorkerScratch& scratch = g_workerScratch[wIdx];

    // Process SkinnedMeshes first so heavier skeletal jobs are spread evenly across all workers!
    const uint32_t skCount = ctx->skinnedCount;
    for (uint32_t i = begin; i < end; ++i) {
        if (i < skCount) {
            processSkinnedMeshFullOnWorker(ctx->skinnedMeshes[i], snap, scratch, ctx->nextPoolSlot);
        } else {
            processStaticMeshOnWorker(ctx->staticMeshes[i - skCount], snap, scratch, ctx->nextPoolSlot);
        }
    }
}

// ---------------------------------------------------------------------------
// Hooked ObjectDrawer::slot_0x18 (enqueue)
// ---------------------------------------------------------------------------

bool captureFrameSnapshot(FrameSnapshot& snap,
                          void* rendererBase,
                          uint8_t* renderer,
                          RenderQueueTableRaw* rqTable,
                          uint8_t* smr,
                          uint8_t* lightMgr,
                          bool& outNoDynamicLights) {
    using FnGetBool   = uint8_t (__attribute__((thiscall)) *)(void*);
    using FnGetPtr    = void* (__attribute__((thiscall)) *)(void*);
    using FnGetFloat  = float (__attribute__((thiscall)) *)(void*);
    using FnGetUint   = uint32_t (__attribute__((thiscall)) *)(void*);
    using FnGetVec3   = const Vec3& (__attribute__((thiscall)) *)(void*);
    using FnGetQual   = int (__attribute__((thiscall)) *)(void*, int);

    snap = FrameSnapshot{};

    if (reinterpret_cast<FnGetBool>(vtblOf(rendererBase)[0xAC / 4])(rendererBase)) {
        return false; // Expansion pack mode
    }

    void* mainView = reinterpret_cast<FnGetPtr>(vtblOf(rendererBase)[0x48 / 4])(rendererBase);
    void* viewDup  = reinterpret_cast<FnGetPtr>(vtblOf(rendererBase)[0x50 / 4])(rendererBase);
    if (!mainView || !viewDup) return false;

    snap.mainView  = mainView;
    snap.viewDup   = viewDup;
    snap.camMat    = *static_cast<const Mat4*>(reinterpret_cast<FnGetPtr>(vtblOf(mainView)[0x64 / 4])(mainView));
    snap.dupCamMat = *static_cast<const Mat4*>(reinterpret_cast<FnGetPtr>(vtblOf(viewDup)[0x64 / 4])(viewDup));
    snap.viewProj  = *static_cast<const Mat4*>(reinterpret_cast<FnGetPtr>(vtblOf(viewDup)[0x84 / 4])(viewDup));
    const Mat4* dupProj = static_cast<const Mat4*>(reinterpret_cast<FnGetPtr>(vtblOf(viewDup)[0x6C / 4])(viewDup));
    if (dupProj) {
        double camRelViewProjD[16] = {};
        computeCamRelViewProjD(snap.dupCamMat, *dupProj, snap.dupCamPosD, camRelViewProjD);
        for (int i = 0; i < 16; ++i) {
            snap.camRelViewProjF[i] = static_cast<float>(camRelViewProjD[i]);
        }
        snap.hasCamRelViewProjD = true;
    } else {
        snap.dupCamPosD[0] = static_cast<double>(snap.dupCamMat.m[12]);
        snap.dupCamPosD[1] = static_cast<double>(snap.dupCamMat.m[13]);
        snap.dupCamPosD[2] = static_cast<double>(snap.dupCamMat.m[14]);
        snap.hasCamRelViewProjD = false;
    }
    snap.frustum   = *static_cast<const FrustumRaw*>(reinterpret_cast<FnGetPtr>(vtblOf(viewDup)[0x74 / 4])(viewDup));
    snap.invZoom   = reinterpret_cast<FnGetFloat>(vtblOf(mainView)[0x2C / 4])(mainView);
    snap.frameOrdinal = reinterpret_cast<FnGetUint>(vtblOf(rendererBase)[0x54 / 4])(rendererBase);

    snap.lodScale = cfieldAt<float>(renderer, 0x8B0) * cfieldAt<float>(renderer, 0x84C);
    snap.shaderLodEnabled = cfieldAt<uint8_t>(renderer, 0x708) != 0;
    if (snap.shaderLodEnabled) {
        for (int i = 0; i < 4; ++i) {
            snap.shaderLodThresholds[i] = cfieldAt<float>(renderer, 0x70C + 4u * static_cast<uint32_t>(i));
        }
    }

    snap.raPath = cfieldAt<uint32_t>(renderer, 0x6CC);
    snap.useLodAsQuality = cfieldAt<uint8_t>(renderer, 0x6D0) != 0;
    snap.qualityMasksFirst = g_staticMeshQualityMasks ? g_staticMeshQualityMasks->first : nullptr;
    snap.qualityMasksCount = g_staticMeshQualityMasks ? static_cast<uint32_t>(g_staticMeshQualityMasks->size()) : 0u;

    snap.smrEnabled = cfieldAt<uint8_t>(smr, 0x04) != 0;
    snap.smrCullMaterials = cfieldAt<uint8_t>(smr, 0x60) != 0;
    snap.smrForceLod0 = cfieldAt<uint8_t>(smr, 0x94) != 0;
    snap.smrMaxLightmapLod = cfieldAt<int32_t>(smr, 0x98);
    snap.allowOvergrowth = cfieldAt<uint8_t>(renderer, 0x6A7) != 0;

    void* videoOpts = reinterpret_cast<FnGetPtr>(vtblOf(rendererBase)[0x74 / 4])(rendererBase);
    snap.qualityUsesLightmaps = videoOpts ? (reinterpret_cast<FnGetQual>(vtblOf(videoOpts)[0x04 / 4])(videoOpts, 2) > 1) : false;

    snap.staticSunColor   = reinterpret_cast<FnGetVec3>(vtblOf(lightMgr)[0x1D8 / 4])(lightMgr);
    snap.treeSunColor     = reinterpret_cast<FnGetVec3>(vtblOf(lightMgr)[0x1C8 / 4])(lightMgr);
    snap.treeAmbientColor = reinterpret_cast<FnGetVec3>(vtblOf(lightMgr)[0x40 / 4])(lightMgr);
    snap.staticSkyColor   = reinterpret_cast<FnGetVec3>(vtblOf(lightMgr)[0x1E8 / 4])(lightMgr);

    void* skyLight = reinterpret_cast<FnGetPtr>(vtblOf(lightMgr)[0x28 / 4])(lightMgr);
    if (skyLight) {
        snap.hasSkyLight = true;
        snap.skyLightDir = reinterpret_cast<FnGetVec3>(vtblOf(skyLight)[0x17C / 4])(skyLight);
        snap.skyLightColor = reinterpret_cast<FnGetVec3>(vtblOf(skyLight)[0x198 / 4])(skyLight);
    }

    // SkinnedMesh snapshot fields
    using FnGetVec2    = const Vec2& (__attribute__((thiscall)) *)(void*);
    using FnGetVec3Out = Vec3* (__attribute__((thiscall)) *)(void*, Vec3*);
    snap.skmEnabled = cfieldAt<uint8_t>(renderer, 0x6A3) != 0;
    snap.skmLitPath = cfieldAt<uint8_t>(renderer, 0x6AB) != 0;
    snap.skmFlag69C = cfieldAt<uint8_t>(renderer, 0x69C) != 0;
    snap.skmExpansionPack = reinterpret_cast<FnGetBool>(vtblOf(renderer)[0xAC / 4])(renderer) != 0;
    void* skmRend = g_skinnedMeshRendererPtr ? *g_skinnedMeshRendererPtr : nullptr;
    snap.skmMode = (skmRend && g_skinnedMode) ? g_skinnedMode(skmRend) : 0;
    snap.skmVideoQuality = videoOpts ? static_cast<uint32_t>(reinterpret_cast<FnGetQual>(vtblOf(videoOpts)[0x04 / 4])(videoOpts, 4)) : 0u;
    snap.skmShaderLodDist = reinterpret_cast<FnGetFloat>(vtblOf(lightMgr)[0x80 / 4])(lightMgr);
    snap.skmShadowSunScalePower = reinterpret_cast<FnGetFloat>(vtblOf(lightMgr)[0x2A8 / 4])(lightMgr);
    snap.skmShadowSunHeightFade = reinterpret_cast<FnGetVec2>(vtblOf(lightMgr)[0x2C0 / 4])(lightMgr);
    snap.skmPostTime = g_rendererPostTime ? g_rendererPostTime(renderer) : 0.0;
    snap.skmFadeSeconds = g_lightMgrFadeSecs ? g_lightMgrFadeSecs(lightMgr) : 1.0;
    reinterpret_cast<FnGetVec3Out>(vtblOf(lightMgr)[0x1AC / 4])(lightMgr, &snap.skmSunColor);
    reinterpret_cast<FnGetVec3Out>(vtblOf(lightMgr)[0x1B4 / 4])(lightMgr, &snap.skmSunSpecColor);
    snap.skmSkyColor = reinterpret_cast<FnGetVec3>(vtblOf(lightMgr)[0x30 / 4])(lightMgr);
    snap.skmQualityMasksFirst = g_skinnedMeshQualityMasks ? g_skinnedMeshQualityMasks->first : nullptr;
    snap.skmQualityMasksCount = g_skinnedMeshQualityMasks ? static_cast<uint32_t>(g_skinnedMeshQualityMasks->size()) : 0u;
    snap.lightMgr = lightMgr;
    snap.fnSampleShadow = reinterpret_cast<FnSampleShadowMap>(vtblOf(lightMgr)[0x2C4 / 4]);
    snap.fnSampleShadowIO = reinterpret_cast<FnSampleShadowMap>(vtblOf(lightMgr)[0x2C8 / 4]);

    // Resolve local player's 1P vehicle root once per frame so 3P SkinnedMeshes skip per-object PlayerManager queries
    snap.localPlayer1PRoot = nullptr;
    void* pm = g_playerManagerPtr ? *g_playerManagerPtr : nullptr;
    if (pm) {
        void* player = reinterpret_cast<FnGetPtr>(vtblOf(pm)[0x30 / 4])(pm);
        if (player && reinterpret_cast<FnGetBool>(vtblOf(player)[0x184 / 4])(player)) {
            void* veh = reinterpret_cast<FnGetPtr>(vtblOf(player)[0x44 / 4])(player);
            while (veh) {
                void* parent = cfieldAt<void*>(veh, 0x28);
                if (!parent) break;
                veh = parent;
            }
            snap.localPlayer1PRoot = veh;
        }
    }

    void* windMgr = g_windManagerPtr ? *g_windManagerPtr : nullptr;
    if (windMgr) {
        const Vec3& gw = reinterpret_cast<FnGetVec3>(vtblOf(windMgr)[0x2C / 4])(windMgr);
        snap.globalWindSpeed = std::sqrt(gw.x * gw.x + gw.y * gw.y + gw.z * gw.z);

        // Snapshot active WindAffector spheres from WindManager::m_windAffectors (VC7.1 std::set at +0x08).
        const uint32_t affectorCount = cfieldAt<uint32_t>(windMgr, 0x10);
        if (affectorCount > 0) {
            const auto* head = cfieldAt<const VC71SetNode*>(windMgr, 0x0C);
            if (!head || affectorCount > 256) {
                snap.tooManyWindAffectors = true;
            } else {
                const VC71SetNode* cur = head->left; // begin()
                uint32_t visited = 0;
                while (cur && cur != head && !cur->isNil && visited < affectorCount) {
                    ++visited;
                    void* aff = cur->value;
                    if (aff) {
                        // IWindAffector slots: +0x3C getIsActive, +0x44 getBoundingRadius, +0x48 getAbsolutePosition
                        if (reinterpret_cast<FnGetBool>(vtblOf(aff)[0x3C / 4])(aff) != 0) {
                            if (snap.activeWindAffectorCount >= kMaxWindAffectors) {
                                snap.tooManyWindAffectors = true;
                                break;
                            }
                            const float r = reinterpret_cast<FnGetFloat>(vtblOf(aff)[0x44 / 4])(aff);
                            const Vec3& pos = reinterpret_cast<FnGetVec3>(vtblOf(aff)[0x48 / 4])(aff);
                            if (r > 0.0f) {
                                snap.windAffectors[snap.activeWindAffectorCount++] =
                                    WindAffectorSphere{pos.x, pos.y, pos.z, r * r};
                            }
                        }
                    }
                    // Standard RB-tree in-order successor
                    if (cur->right && !cur->right->isNil) {
                        cur = cur->right;
                        while (cur->left && !cur->left->isNil) cur = cur->left;
                    } else {
                        const VC71SetNode* p = cur->parent;
                        while (p && !p->isNil && cur == p->right) {
                            cur = p;
                            p = p->parent;
                        }
                        cur = p;
                    }
                }
            }
        }
    }

    snap.transparencyQueue = rqTable->slots[1];
    const auto& visibleLights = cfieldAt<VC71Vector<void*>>(lightMgr, 0x1D0);
    snap.dynLightCount = 0u;
    snap.forceAllDynamicLights = false;
    if (!visibleLights.empty()) {
        const size_t nLights = visibleLights.size();
        if (nLights > kMaxDynamicLights) {
            snap.forceAllDynamicLights = true;
        } else {
            using FnGetFloat   = float (__attribute__((thiscall)) *)(void*);
            using FnGetVec3Ptr = const Vec3* (__attribute__((thiscall)) *)(void*);
            for (size_t i = 0; i < nLights; ++i) {
                void* light = visibleLights.first[i];
                if (!light) {
                    snap.forceAllDynamicLights = true;
                    break;
                }
                void** lVt = vtblOf(light);
                const float r = reinterpret_cast<FnGetFloat>(lVt[0x90 / 4])(light);
                const Vec3* p = reinterpret_cast<FnGetVec3Ptr>(lVt[0x68 / 4])(light);
                if (!p) {
                    snap.forceAllDynamicLights = true;
                    break;
                }
                snap.dynLights[snap.dynLightCount++] = DynamicLightSphere{p->x, p->y, p->z, r};
            }
            if (snap.forceAllDynamicLights) {
                snap.dynLightCount = 0u;
            }
        }
    }
    outNoDynamicLights = !snap.forceAllDynamicLights && (snap.dynLightCount == 0u);

    // BundledMesh snapshot fields (Wave 4D)
    void* bmStateMgr = g_bmStateMgrPtr ? *g_bmStateMgrPtr : nullptr;
    snap.bmEnabled = bmStateMgr && (reinterpret_cast<FnGetBool>(vtblOf(bmStateMgr)[0x14 / 4])(bmStateMgr) != 0);
    snap.bmUseShaderLod = cfieldAt<uint8_t>(renderer, 0x708) != 0;
    if (g_bmQualityMasks && g_bmQualityMasks->first && g_bmQualityMasks->last > g_bmQualityMasks->first) {
        snap.bmQualityMasksFirst = g_bmQualityMasks->first;
        snap.bmQualityMasksCount = static_cast<uint32_t>(g_bmQualityMasks->last - g_bmQualityMasks->first);
    } else {
        snap.bmQualityMasksFirst = nullptr;
        snap.bmQualityMasksCount = 0u;
    }
    uint8_t* envOwner = g_bmEnvTexOwnerPtr ? *g_bmEnvTexOwnerPtr : nullptr;
    snap.bmEnvTex = envOwner ? cfieldAt<EngineTextureRaw*>(envOwner, 0x64) : nullptr;
    snap.valid = true;
    return true;
}

inline bool isStaticMeshEligibleForFastPath(uint8_t* sm,
                                            const FrameSnapshot& snap,
                                            uint32_t& outMatCount,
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
        if (owner && reinterpret_cast<FnGetBool>(vtblOf(owner)[0x12C / 4])(owner)) {
            canFast = false;
        }
    }

    if (canFast && (snap.forceAllDynamicLights || snap.dynLightCount > 0u)) {
        if (geometryIntersectsDynamicLight(snap, sm)) {
            ++g_statDynLightHitFb;
            canFast = false;
        } else {
            ++g_statDynLightKeptFast;
        }
    }

    if (!canFast) return false;
    outMatCount = fastStaticMatCount(static_cast<size_t>(matVec->last - matVec->first));
    return true;
}

bool dispatchStaticAndSkinnedBatch(FrameSnapshot& snap,
                                   RenderEntryPoolRaw* pool,
                                   uint8_t* smr,
                                   uint32_t maxPooledEntries,
                                   uint32_t staticCount,
                                   uint32_t skinnedCount,
                                   uint32_t numSlots,
                                   uint32_t minParallelJobs,
                                   uint32_t staticGrain,
                                   uint32_t staticGrainDiv,
                                   bool capSkinnedGrain,
                                   bool& outPoolReady,
                                   uint64_t* outMergedEntries,
                                   int64_t* outAfterParallelQpc,
                                   int64_t* outAfterMergeQpc) {
    const uint32_t savedPoolNext = pool->next;
    const uint32_t neededEntries = savedPoolNext + maxPooledEntries + numSlots * kPoolChunkSize;
    outPoolReady = true;
    if (pool->entries.size() < neededEntries) {
        while (pool->entries.size() < neededEntries) {
            const size_t prevSize = pool->entries.size();
            pool->next = static_cast<uint32_t>(prevSize);
            g_poolAcquire(pool);
            if (pool->entries.size() <= prevSize) {
                outPoolReady = false;
                break;
            }
        }
        pool->next = savedPoolNext;
    }
    if (!outPoolReady || pool->entries.size() < neededEntries || !pool->entries.first) {
        outPoolReady = false;
        return false;
    }
    snap.poolEntries = pool->entries.first;

    const uint32_t totalJobs = staticCount + skinnedCount;
    for (uint32_t w = 0; w < numSlots; ++w) {
        g_workerScratch[w].items.clear();
        g_workerScratch[w].fallbackStatic.clear();
        g_workerScratch[w].culledMaterials = 0;
        g_workerScratch[w].poolCur = 0;
        g_workerScratch[w].poolEnd = 0;
    }

    EnqueueWorkCtx workCtx{};
    workCtx.snap = &snap;
    workCtx.staticMeshes = g_staticBatch.data();
    workCtx.staticCount = staticCount;
    workCtx.skinnedMeshes = (skinnedCount > 0u) ? g_skinnedBatch.data() : nullptr;
    workCtx.skinnedCount = skinnedCount;
    workCtx.nextPoolSlot.store(savedPoolNext, std::memory_order_relaxed);

    if (totalJobs > 0u) {
        if (g_mtEnqueue && g_pool && g_pool->active() &&
            (totalJobs >= minParallelJobs || skinnedCount >= 12u)) {
            uint32_t grain = std::max<uint32_t>(staticGrain, totalJobs / (numSlots * staticGrainDiv));
            if (capSkinnedGrain && skinnedCount >= 12u && grain > 16u) grain = 16u;
            g_pool->parallelFor(totalJobs, grain, &enqueueWorkerSlice, &workCtx);
        } else {
            enqueueWorkerSlice(0u, totalJobs, 0u, &workCtx);
        }
    }

    pool->next = workCtx.nextPoolSlot.load(std::memory_order_relaxed);
    if (outAfterParallelQpc && g_logEnabled) *outAfterParallelQpc = qpcNow();

    uint32_t totalCulled = 0;
    uint64_t mergedEntries = 0;
    for (uint32_t w = 0; w < numSlots; ++w) {
        totalCulled += g_workerScratch[w].culledMaterials;
        const auto& items = g_workerScratch[w].items;
        mergedEntries += items.size();
        for (const PendingQueueItem& it : items) {
            if (it.desiredLightMap) {
                swapD3DTextureMainThread(fieldAt<void*>(it.entry, 0x30), it.desiredLightMap);
            }
            if (it.queue) {
                g_renderQueueAdd(it.queue, it.entry);
            }
        }
    }
    fieldAt<uint32_t>(smr, 0x5C) += totalCulled;
    if (outMergedEntries) *outMergedEntries = mergedEntries;
    if (outAfterMergeQpc && g_logEnabled) *outAfterMergeQpc = qpcNow();
    return true;
}

// Fast main-thread BundledMesh::draw for standard 3P meshes (Wave 4D).
// Eliminates per-mesh PlayerManager/vehicle/root walks, 8-corner AABB worldHeight transforms,
// redundant m_lights/m_lightRecords clears & memsets, duplicate configureAlpha, std::pow when
// factor==1.0, and BundledMeshTemplate shader map lookups. Returns false to fall back to retail.
bool tryFastBundledMeshDraw(uint8_t* bm, const FrameSnapshot& snap, RenderEntryPoolRaw* pool,
                            uint32_t& probesThisFrame) {
    if (!snap.bmEnabled || snap.skmExpansionPack || snap.skmFlag69C ||
        !snap.bmQualityMasksFirst || snap.bmQualityMasksCount == 0u ||
        !g_bmUpdateLod || !g_bmUpdateHeight || !g_bmTmplGetShader ||
        !snap.fnSampleShadow || !snap.fnSampleShadowIO) {
        return false;
    }
    if (snap.forceAllDynamicLights || snap.dynLightCount > 0u) {
        if (geometryIntersectsDynamicLight(snap, bm)) {
            ++g_statDynLightHitFb;
            return false;
        }
        ++g_statDynLightKeptFast;
    }

    uint8_t* tmpl = cfieldAt<uint8_t*>(bm, 0x258);
    if (!tmpl || cfieldAt<uint8_t>(tmpl, 0x4C) == 0) return true; // unloaded -> retail returns immediately

    const Mat4** parts = cfieldAt<const Mat4**>(bm, 0x25C);
    if (!parts || !parts[0]) return true;

    const float transparency = cfieldAt<float>(bm, 0x1E4);
    if (transparency < 1.0e-5f) return true;
    const bool meshTransparent = (transparency < 1.0f);

    if (cfieldAt<uint32_t>(bm, 0x268) != 0xBF800000u) return false; // 1P custom FOV -> retail

    // Check owner root for 1P vehicle exclusion and dynamic shadow-caster status (matches 0x101045E0)
    void* owner = cfieldAt<void*>(bm, 0x2AC);
    void* root = nullptr;
    if (owner) {
        if ((cfieldAt<uint8_t>(owner, 0x07) & 1u) != 0) {
            fieldAt<void*>(owner, 0x0C) = owner;
            root = owner;
        } else {
            root = cfieldAt<void*>(owner, 0x0C);
            if (!root) {
                root = owner;
                while (root) {
                    void* parent = cfieldAt<void*>(root, 0x28);
                    if (!parent) break;
                    root = parent;
                }
                fieldAt<void*>(owner, 0x0C) = root;
            }
        }
    }
    if (snap.localPlayer1PRoot && root == snap.localPlayer1PRoot) return false;

    // Check if root casts dynamic shadow this frame (ObjectTemplate::getFlags is vtable slot +0x44!)
    if (root) {
        void* rootTmpl = cfieldAt<void*>(root, 0x14);
        if (rootTmpl) {
            using FnGetU32 = uint32_t (__attribute__((thiscall)) *)(void*);
            const uint32_t tFlags = reinterpret_cast<FnGetU32>(vtblOf(rootTmpl)[0x44 / 4])(rootTmpl);
            if ((tFlags & 0x800u) != 0) {
                fieldAt<uint8_t>(bm, 0x2DC) = 1u;
                uint32_t casterFrame = cfieldAt<uint32_t>(bm, 0x2B0);
                if (root != owner) {
                    void* rootGeom = cfieldAt<void*>(root, 0x38);
                    if (rootGeom) {
                        casterFrame = reinterpret_cast<FnGetU32>(vtblOf(rootGeom)[0xB0 / 4])(rootGeom);
                    }
                }
                if (casterFrame == snap.frameOrdinal) return false; // active shadow caster -> retail
            } else {
                fieldAt<uint8_t>(bm, 0x2DC) = 0u;
            }
        } else {
            fieldAt<uint8_t>(bm, 0x2DC) = 0u;
        }
    } else {
        fieldAt<uint8_t>(bm, 0x2DC) = 0u;
    }

    // Distance to camera
    const Mat4* rootMat = parts[0];
    const float px = rootMat->m[12];
    const float py = rootMat->m[13];
    const float pz = rootMat->m[14];
    const float dx = snap.dupCamMat.m[12] - px;
    const float dy = snap.dupCamMat.m[13] - py;
    const float dz = snap.dupCamMat.m[14] - pz;
    const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
    fieldAt<float>(bm, 0x264) = dist;
    fieldAt<float>(bm, 0x254) = dist;

    // LOD selection (updates m_lodIndex, m_lodMaterials, m_lodRecord, m_shaderLod)
    g_bmUpdateLod(bm);

    const uint32_t maxParts = cfieldAt<uint32_t>(tmpl, 0x120);
    if (maxParts > 1u) {
        if (!g_bmZeroMatCached && g_fnGetZeroMat) g_bmZeroMatCached = g_fnGetZeroMat();
        if (parts[1] == g_bmZeroMatCached) {
            for (uint32_t i = 1u; i < maxParts; ++i) parts[i] = rootMat;
        }
    }

    const auto* matVec = cfieldAt<const VC71Vector<uint8_t*>*>(bm, 0x288);
    const uint8_t* lodRec = cfieldAt<const uint8_t*>(bm, 0x284);
    if (!matVec || !lodRec) return false;
    const size_t matCount = matVec->size();
    if (matCount == 0) {
        fieldAt<uint32_t>(bm, 0x20) = snap.frameOrdinal;
        return true;
    }

    // Pre-verify all materials are standard 3P non-animated non-additive non-cockpit
    uint8_t* const* mats = matVec->first;
    bool hasKind1 = false;
    for (size_t i = 0; i < matCount; ++i) {
        uint8_t* mat = mats[i];
        uint8_t* st = cfieldAt<uint8_t*>(mat, 0x0C);
        const uint32_t kind = cfieldAt<uint32_t>(mat, 0x160);
        if (!st || st[0x34] != 0 || st[0x3B] != 0 || st[0x3C] != 0) {
            return false;
        }
        if (st[0x37]) {
            EngineTextureRaw* desired = snap.bmEnvTex;
            EngineTextureRaw* old = cfieldAt<EngineTextureRaw*>(mat, 0x130);
            if (old != desired && old) {
                int32_t needed = 1;
                for (size_t j = 0; j < i; ++j) {
                    const uint8_t* prevMat = mats[j];
                    if (prevMat == mat) continue;
                    const uint8_t* prevSt = cfieldAt<const uint8_t*>(prevMat, 0x0C);
                    if (prevSt && prevSt[0x37] && cfieldAt<EngineTextureRaw*>(prevMat, 0x130) == old) {
                        ++needed;
                    }
                }
                if (old->refCount <= needed) {
                    return false;
                }
            }
        }
        if (kind == 1u) hasKind1 = true;
    }

    // Throttled height probe (only run when due)
    const bool isNew = (cfieldAt<uint32_t>(bm, 0x20) == 0);
    if (shouldRunHeightProbe(bm, snap.frameOrdinal, snap.skmPostTime, px, py, pz, isNew, probesThisFrame)) {
        fieldAt<uint32_t>(bm, 0x2E4) = snap.frameOrdinal;
        g_bmUpdateHeight(bm);
    } else {
        fieldAt<uint32_t>(bm, 0x2E4) = snap.frameOrdinal;
    }

    // Hemi / simple shadow map factor
    const float sample = snap.fnSampleShadow(snap.lightMgr, px, pz);
    const float io = snap.fnSampleShadowIO(snap.lightMgr, px, pz);
    const bool inside = (io < 0.5f);
    float factor = 1.0f;
    if (cfieldAt<uint8_t>(bm, 0x274) != 0) {
        if (inside) factor = sample;
    } else if (!inside) {
        const float rangeX = snap.skmShadowSunHeightFade.x;
        const float denom = snap.skmShadowSunHeightFade.y - rangeX;
        float u = (denom != 0.0f) ? ((cfieldAt<float>(bm, 0x270) - rangeX) / denom) : 1.0f;
        if (u >= 1.0f) u = 1.0f;
        if (!(u >= 0.0f)) u = 0.0f;
        factor = u + (1.0f - u) * sample;
    }
    const float hemiFactor = (factor == 1.0f) ? 1.0f :
        static_cast<float>(std::pow(static_cast<double>(factor),
                                    static_cast<double>(snap.skmShadowSunScalePower)));

    // Shadow fade ease toward 1.0f
    const double elapsed = snap.skmPostTime - cfieldAt<double>(bm, 0x2F0);
    fieldAt<double>(bm, 0x2F0) = snap.skmPostTime;
    double frac = (snap.skmFadeSeconds > 0.0) ? (elapsed / snap.skmFadeSeconds) : 1.0;
    if (!(frac >= 0.0)) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    const float curFade = cfieldAt<float>(bm, 0x2E8);
    fieldAt<float>(bm, 0x2E8) = static_cast<float>(curFade + frac * (1.0 - static_cast<double>(curFade)));

    // Clear m_lights (+0x2BC) without realloc/memset
    auto& lightsVec = fieldAt<VC71Vector<void*>>(bm, 0x2BC);
    lightsVec.last = lightsVec.first;

    const Vec3 animCamPos{snap.dupCamMat.m[12], snap.dupCamMat.m[13], snap.dupCamMat.m[14]};
    const uint32_t animIdx = (hasKind1 && g_bmAnimIndex) ? g_bmAnimIndex(bm, &animCamPos) : 0u;
    const uint32_t primType = hasKind1 ? cfieldAt<uint32_t>(tmpl, 0xAC) : 0u;

    // O(1) worldHeight from template LocalBoundingBox (+0x19C)
    const auto& tb = cfieldAt<LocalBoundingBoxRaw>(tmpl, 0x19C);
    const float bx = tb.maxPt.x - tb.minPt.x;
    const float by = tb.maxPt.y - tb.minPt.y;
    const float bz = tb.maxPt.z - tb.minPt.z;
    const float wy = std::fabs(rootMat->m[1]) * bx + std::fabs(rootMat->m[5]) * by + std::fabs(rootMat->m[9]) * bz;
    const float heightScale = (wy != 0.0f) ? (2.0f / wy) : 0.0f;

    // Populate BundledMesh RaObjectParameters (+0x34) once across all materials
    fieldAt<float>(bm, 0x22C) = cfieldAt<float>(bm, 0x26C); // heightOverTerrain
    fieldAt<uintptr_t>(bm, 0x1D8) = reinterpret_cast<uintptr_t>(parts);
    fieldAt<uint32_t>(bm, 0x1DC) = cfieldAt<uint32_t>(lodRec, 0x00);
    std::memcpy(bm + 0x84, snap.viewProj.m, 64);
    fieldAt<float>(bm, 0x234) = snap.skmSkyColor.x;
    fieldAt<float>(bm, 0x238) = snap.skmSkyColor.y;
    fieldAt<float>(bm, 0x23C) = snap.skmSkyColor.z;

    const uint32_t maxBmQIdx = (snap.bmQualityMasksCount > 0u) ? (snap.bmQualityMasksCount - 1u) : 0u;
    uint32_t quality = snap.raPath;
    if (snap.bmUseShaderLod) {
        const uint32_t slod = cfieldAt<uint32_t>(bm, 0x298);
        if (slod > quality) quality = slod;
    }
    if (quality > maxBmQIdx) quality = maxBmQIdx;
    const uint32_t qualityMask = (snap.bmQualityMasksFirst && snap.bmQualityMasksCount > 0u)
        ? snap.bmQualityMasksFirst[quality]
        : 0u;
    const uint32_t geomIdx = cfieldAt<uint32_t>(bm, 0x28C);
    const uint32_t lodIdx  = cfieldAt<uint32_t>(bm, 0x290);

    const float sunR = snap.skmSunColor.x * hemiFactor;
    const float sunG = snap.skmSunColor.y * hemiFactor;
    const float sunB = snap.skmSunColor.z * hemiFactor;
    const float specR = snap.skmSunSpecColor.x * hemiFactor;
    const float specG = snap.skmSunSpecColor.y * hemiFactor;
    const float specB = snap.skmSunSpecColor.z * hemiFactor;

    using FnGetSpecPow = int (__attribute__((thiscall)) *)(void*, uint32_t, uint32_t, uint32_t);
    using FnGetFloat3  = float (__attribute__((thiscall)) *)(void*, uint32_t, uint32_t, uint32_t);
    void** tmplVt = vtblOf(tmpl);

    for (size_t i = 0; i < matCount; ++i) {
        uint8_t* mat = mats[i];
        const uint8_t* st = cfieldAt<const uint8_t*>(mat, 0x0C);
        const uint32_t kind = cfieldAt<uint32_t>(mat, 0x160);

        uint32_t mask = 0u;
        if (st[0x35]) mask |= 0x004u; // normalMap
        if (st[0x36]) mask |= 0x008u; // extraMap
        if (st[0x37]) mask |= 0x010u; // envMap
        if (!st[0x3D]) mask |= 0x040u; // !noHemiLight
        if (mask == 0u) mask |= 0x001u;
        if (st[0x38]) mask |= 0x100u; // colorMapGloss
        if (st[0x39]) mask |= 0x200u; // feature39
        if (st[0x3A]) mask |= 0x400u; // alphaTest
        if (inside) mask = (mask & ~0x100u) | 0x200u;
        mask &= qualityMask;
        if ((mask & 0x5Fu) == 0u) mask |= 0x001u;

        void* shader = lookupBmShaderCached(tmpl, mask);
        const bool transparent = (kind == 1u) || meshTransparent;
        void* queue = transparent ? snap.transparencyQueue : (shader ? cfieldAt<void*>(shader, 0x04) : nullptr);
        if (!shader || !queue) continue;

        uint8_t* entry = g_poolAcquire(pool);
        auto* sun = cfieldAt<RaLightRecordRaw*>(entry, 0x128);
        sun->color[0] = sunR;
        sun->color[1] = sunG;
        sun->color[2] = sunB;
        sun->scaled24 = 0.7f;
        sun->specularColor[0] = specR;
        sun->specularColor[1] = specG;
        sun->specularColor[2] = specB;
        if (snap.hasSkyLight) {
            sun->direction[0] = snap.skyLightDir.x;
            sun->direction[1] = snap.skyLightDir.y;
            sun->direction[2] = snap.skyLightDir.z;
        }

        if (kind == 2u) {
            if (st[0x3A]) {
                if (mask & 0x400u) {
                    fieldAt<uint8_t>(mat, 0x2C) = 1u;
                    fieldAt<uint32_t>(mat, 0xB4) = 15u;
                } else {
                    fieldAt<uint8_t>(mat, 0x2C) = 0u;
                }
            } else {
                fieldAt<uint8_t>(mat, 0x2C) = 1u;
                fieldAt<uint32_t>(mat, 0xB4) = 127u;
            }
        } else if (kind == 1u) {
            fieldAt<uint8_t>(mat, 0x2C) = 1u;
            fieldAt<uint32_t>(mat, 0xB4) = 0u;
            fieldAt<uint8_t>(mat, 0x1C) = 1u;
            fieldAt<uint32_t>(mat, 0xAC) = 1u;
            fieldAt<uint8_t>(mat, 0x24) = 0u;
        }

        fieldAt<void*>(mat, 0x15C) = shader;
        fieldAt<float>(mat, 0x94) = static_cast<float>(
            reinterpret_cast<FnGetSpecPow>(tmplVt[0xFC / 4])(tmpl, geomIdx, lodIdx, static_cast<uint32_t>(i)));

        if (st[0x37]) {
            EngineTextureRaw* desired = snap.bmEnvTex;
            EngineTextureRaw* old = cfieldAt<EngineTextureRaw*>(mat, 0x130);
            if (old != desired) {
                if (old) --old->refCount;
                fieldAt<EngineTextureRaw*>(mat, 0x130) = desired;
                if (desired) {
                    using FnAddRef = void (__attribute__((thiscall)) *)(void*);
                    reinterpret_cast<FnAddRef>(vtblOf(desired)[0x08 / 4])(desired);
                }
            }
            fieldAt<float>(mat, 0xA4) =
                reinterpret_cast<FnGetFloat3>(tmplVt[0x44 / 4])(tmpl, geomIdx, lodIdx, static_cast<uint32_t>(i));
        }
        if (st[0x39]) {
            fieldAt<float>(mat, 0x104) =
                reinterpret_cast<FnGetFloat3>(tmplVt[0xF4 / 4])(tmpl, geomIdx, lodIdx, static_cast<uint32_t>(i));
        }

        fieldAt<float>(mat, 0x114) = heightScale;
        fieldAt<void*>(entry, 0x00) = mat;
        fieldAt<void*>(entry, 0x04) = mat + 0x10;
        fieldAt<void*>(entry, 0x118) = bm + 0x34;
        fieldAt<void*>(entry, 0x138) = shader;

        if (kind == 1u) {
            const uint32_t primCount = cfieldAt<uint32_t>(mat, 0x16C);
            if (primType == 4u) {
                fieldAt<uint32_t>(entry, 0x114) = 3u * animIdx * primCount;
            } else if (primType == 5u) {
                fieldAt<uint32_t>(entry, 0x114) = animIdx * (primCount + 2u);
            }
        }

        g_renderQueueAdd(queue, entry);
    }

    fieldAt<uint32_t>(bm, 0x20) = snap.frameOrdinal;
    return true;
}

void __attribute__((thiscall)) hookObjectDrawerEnqueue(ObjectDrawerRaw* self, float time) {
    // Strictly join async ParticleMgr::update before reading WindManager/LightManager or running
    // SkinnedMesh/BundledMesh height probes (which share ObjectManager+0x60's scratch std::vector).
    onEnqueueBeginOverlapHook();
    if (!self || !self->updateVisibleHasRun || !self->byte0E) {
        g_origEnqueue(self, time);
        onEnqueueEndOverlapHook();
        return;
    }

    const int64_t t0 = g_logEnabled ? qpcNow() : 0;
    ++g_statCalls;

    void* rendererBase = g_rendererBasePtr ? *g_rendererBasePtr : nullptr;
    uint8_t* renderer  = g_rendererPtr ? static_cast<uint8_t*>(*g_rendererPtr) : nullptr;
    RenderEntryPoolRaw* pool = g_renderEntryPoolPtr ? *g_renderEntryPoolPtr : nullptr;
    RenderQueueTableRaw* rqTable = g_renderQueuesPtr ? *g_renderQueuesPtr : nullptr;
    uint8_t* smr = g_staticMeshRendererPtr ? *g_staticMeshRendererPtr : nullptr;
    uint8_t* lightMgr = g_lightManagerPtr ? *g_lightManagerPtr : nullptr;

    if (!rendererBase || !renderer || !pool || !rqTable || !smr || !lightMgr) {
        g_origEnqueue(self, time);
        onEnqueueEndOverlapHook();
        return;
    }

    FrameSnapshot& snap = g_cachedSnap;
    bool noDynamicLights = false;
    if (!captureFrameSnapshot(snap, rendererBase, renderer, rqTable, smr, lightMgr, noDynamicLights)) {
        snap.valid = false;
        g_origEnqueue(self, time);
        onEnqueueEndOverlapHook();
        return;
    }

    // Consume completion flags exactly as retail slot_0x18 does.
    self->updateVisibleHasRun = 0;
    self->byte0E = 0;

    using FnGetBool = uint8_t (__attribute__((thiscall)) *)(void*);
    using FnGetPtr  = void* (__attribute__((thiscall)) *)(void*);
    const uint32_t skmLightDebugMode = *reinterpret_cast<const uint32_t*>(
        g_rendBase + proffsets::renddx9::kGlobal_SkmLightDebugMode);
    if (!noDynamicLights) {
        ++g_statDynLightFrames;
    }
    const bool allowSkinnedFast =
        (snap.frameOrdinal > 5) && snap.skmEnabled && snap.skmLitPath &&
        !snap.skmFlag69C && skmLightDebugMode == 0 &&
        snap.skmQualityMasksFirst != nullptr && g_skinnedFindShaderBits != nullptr &&
        snap.fnSampleShadow != nullptr && snap.fnSampleShadowIO != nullptr;

    // 2. Classify geometries from m_visibleSet and m_drawSet
    g_staticBatch.clear();
    g_skinnedBatch.clear();
    g_mainFallback.clear();
    g_mainFallbackKind.clear();

    uint32_t maxPooledEntries = 0;
    uint32_t probesThisFrame = 0;

    auto classifySet = [&](const VC71Vector<void*>& set) {
        if (set.empty()) return;
        void* const* cur = set.first;
        void* const* end = set.last;
        for (; cur != end; ++cur) {
            if (cur + 8 < end && cur[8]) {
                _mm_prefetch(static_cast<const char*>(cur[8]), _MM_HINT_T0);
            }
            if (cur + 4 < end && cur[4]) {
                void* pgeom = cfieldAt<void*>(cur[4], 0x38);
                if (pgeom) {
                    _mm_prefetch(static_cast<const char*>(pgeom), _MM_HINT_T0);
                    _mm_prefetch(static_cast<const char*>(pgeom) + 0x280, _MM_HINT_T0);
                    _mm_prefetch(static_cast<const char*>(pgeom) + 0x308, _MM_HINT_T0);
                }
            }
            void* obj = *cur;
            if (!obj) continue;
            const uint32_t flags = cfieldAt<uint32_t>(obj, 0x04);
            if ((flags & 1u) != 0 || (flags & 2u) == 0) continue;

            void* geom = cfieldAt<void*>(obj, 0x38);
            while (geom) {
                void* vptr = *reinterpret_cast<void**>(geom);
                // Verified RendDX9.dll +0xCC getNextGeometry: StaticMesh/SkinnedMesh return nullptr
                // (0x100EDC70); BundledMesh reads +0x2B8 (0x101077C0).
                void* nextGeom = nullptr;

                if (vptr == g_vtableStaticMesh) {
                    uint8_t* sm = static_cast<uint8_t*>(geom);
                    uint32_t matCount = 0;
                    if (isStaticMeshEligibleForFastPath(sm, snap, matCount)) {
                        maxPooledEntries += matCount;
                        g_staticBatch.push_back(sm);
                    } else {
                        g_mainFallback.push_back(geom);
                        g_mainFallbackKind.push_back(1);
                    }
                } else if (vptr == g_vtableSkinnedMesh) {
                    uint8_t* skm = static_cast<uint8_t*>(geom);
                    bool queuedFastSkinned = false;
                    if (allowSkinnedFast) {
                        const Mat4* xform = cfieldAt<const Mat4*>(skm, 0x5C);
                        const auto* skMatVec = cfieldAt<const VC71Vector<uint8_t>*>(skm, 0x38);
                        if (cfieldAt<float>(skm, 0x510) >= 0.0000099999997f &&
                            cfieldAt<uint32_t>(skm, 0x340) == 0xBF800000u &&
                            xform != nullptr && skMatVec != nullptr && !skMatVec->empty()) {
                            // Exclude local player's 1P vehicle hierarchy (handled by main-thread retail draw)
                            bool isLocal1P = false;
                            if (snap.localPlayer1PRoot) {
                                void* root = cfieldAt<void*>(skm, 0x330);
                                while (root) {
                                    void* parent = cfieldAt<void*>(root, 0x28);
                                    if (!parent) break;
                                    root = parent;
                                }
                                isLocal1P = (root == snap.localPlayer1PRoot);
                            }
                            if (!isLocal1P) {
                                bool hitDynLight = false;
                                if (snap.forceAllDynamicLights || snap.dynLightCount > 0u) {
                                    if (geometryIntersectsDynamicLight(snap, skm)) {
                                        ++g_statDynLightHitFb;
                                        hitDynLight = true;
                                    } else {
                                        ++g_statDynLightKeptFast;
                                    }
                                }
                                if (!hitDynLight) {
                                    // Finalize template bounds on main thread to avoid any dirty-bit race across shared templates.
                                    uint8_t* skTmpl = cfieldAt<uint8_t*>(skm, 0x58);
                                    if (skTmpl) {
                                        uint32_t gIdx = cfieldAt<uint32_t>(skm, 0x3C);
                                        uint8_t* geomsBase = cfieldAt<uint8_t*>(skTmpl, 0xE0);
                                        if (geomsBase) {
                                            uint8_t* lod0 = cfieldAt<uint8_t*>(geomsBase + (gIdx << 5), 0x04);
                                            if (lod0 && cfieldAt<uint8_t>(lod0, 0x20) != 0 && g_meshBoundsFinalize) {
                                                g_meshBoundsFinalize(reinterpret_cast<LocalBoundingBoxRaw*>(lod0));
                                            }
                                        }
                                    }
                                    // Run throttled height probe on main thread only when due (time-based + amortized)
                                    const bool isNew = (cfieldAt<uint32_t>(skm, 0x20) == 0);
                                    if (shouldRunHeightProbe(skm, snap.frameOrdinal, snap.skmPostTime,
                                                             xform->m[12], xform->m[13], xform->m[14],
                                                             isNew, probesThisFrame)) {
                                        if (g_skinnedUpdateHeight) {
                                            const int64_t th0 = g_logEnabled ? qpcNow() : 0;
                                            g_skinnedUpdateHeight(skm);
                                            if (g_logEnabled) g_ticksHeightProbe += (qpcNow() - th0);
                                        }
                                    }
                                    // Check dynamic shadow-caster status on main thread (safe owner/parent deref)
                                    uint8_t isCaster = 0;
                                    if (reinterpret_cast<FnGetBool>(vtblOf(skm)[0xA8 / 4])(skm) != 0) {
                                        const uint32_t casterFrame = static_cast<uint32_t>(
                                            reinterpret_cast<uintptr_t>(reinterpret_cast<FnGetPtr>(vtblOf(skm)[0xB0 / 4])(skm)));
                                        if (casterFrame == snap.frameOrdinal) {
                                            isCaster = 1;
                                        }
                                    }
                                    maxPooledEntries += 4u; // kSkinnedMeshPalettes == 4 max materials per LOD
                                    g_skinnedBatch.push_back(SkinnedWorkItem{skm, isCaster});
                                    queuedFastSkinned = true;
                                }
                            }
                        }
                    }
                    if (!queuedFastSkinned) {
                        g_mainFallback.push_back(geom);
                        g_mainFallbackKind.push_back(3);
                    }
                } else if (vptr == g_vtableBundledMesh) {
                    nextGeom = cfieldAt<void*>(geom, 0x2B8);
                    g_mainFallback.push_back(geom);
                    g_mainFallbackKind.push_back(2);
                } else {
                    nextGeom = reinterpret_cast<FnGeomNext>(vtblOf(geom)[0xCC / 4])(geom);
                    g_mainFallback.push_back(geom);
                    g_mainFallbackKind.push_back(0);
                }

                geom = nextGeom;
            }
        }
    };

    classifySet(self->visibleSet);
    classifySet(self->drawSet);

    const int64_t tClassify = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksClassify += (tClassify - t0);

    // 3-5. Pre-grow pool, run parallel workers over SkinnedMesh[] + StaticMesh[], and merge on main thread
    const uint32_t numSlots = std::min<uint32_t>(kMaxWorkers, (g_pool ? g_pool->workerCount() : 0) + 1u);
    uint32_t staticCount = static_cast<uint32_t>(g_staticBatch.size());
    uint32_t skinnedCount = static_cast<uint32_t>(g_skinnedBatch.size());
    bool poolReady = true;
    uint64_t mergedEntries = 0;
    int64_t tParallel = tClassify;
    int64_t tMerge = tClassify;

    if (!dispatchStaticAndSkinnedBatch(snap, pool, smr, maxPooledEntries,
                                       staticCount, skinnedCount, numSlots,
                                       /*minParallelJobs=*/64u, /*staticGrain=*/16u, /*staticGrainDiv=*/6u,
                                       /*capSkinnedGrain=*/true,
                                       poolReady, &mergedEntries, &tParallel, &tMerge)) {
        for (uint8_t* sm : g_staticBatch) {
            g_mainFallback.push_back(sm);
            g_mainFallbackKind.push_back(1);
        }
        for (const SkinnedWorkItem& job : g_skinnedBatch) {
            g_mainFallback.push_back(job.skm);
            g_mainFallbackKind.push_back(3);
        }
        g_staticBatch.clear();
        g_skinnedBatch.clear();
        staticCount = 0;
        skinnedCount = 0;
        if (g_logEnabled) {
            tParallel = qpcNow();
            tMerge = tParallel;
        }
    }

    if (g_logEnabled) g_ticksParallel += (tParallel - tClassify);
    g_statStaticFast += staticCount;
    g_statSkinnedPrepped += skinnedCount;
    g_statStaticEntries += mergedEntries;
    if (g_logEnabled) g_ticksMerge += (tMerge - tParallel);

    // 6. Main-thread fallback for rare LOD-changed StaticMeshes, plus BundledMesh / SkinnedMesh / Other
    void* renderView = self->renderView;
    void* occluder = self->occluder;

    const int64_t tFb0 = tMerge;
    for (uint32_t w = 0; w < numSlots; ++w) {
        for (uint8_t* fb : g_workerScratch[w].fallbackStatic) {
            reinterpret_cast<FnGeomDraw>(vtblOf(fb)[0x18 / 4])(fb, renderView, occluder, 1);
            ++g_statStaticFallback;
        }
    }
    const int64_t tFb1 = g_logEnabled ? qpcNow() : 0;
    if (g_logEnabled) g_ticksFallbackStatic += (tFb1 - tFb0);

    const size_t fbCount = g_mainFallback.size();
    for (size_t i = 0; i < fbCount; ++i) {
        void* geom = g_mainFallback[i];
        const uint8_t kind = g_mainFallbackKind[i];
        if (kind == 2) {
            // BundledMesh: fast main-thread enqueue (Wave 4D), falling back cleanly to retail draw.
            auto* bm = static_cast<uint8_t*>(geom);
            if (tryFastBundledMeshDraw(bm, snap, pool, probesThisFrame)) {
                ++g_statBmFast;
            } else {
                const Mat4* const* parts = cfieldAt<const Mat4* const*>(bm, 0x25C);
                if (parts && parts[0]) {
                    const bool isNew = (cfieldAt<uint32_t>(bm, 0x20) == 0);
                    const float x = parts[0]->m[12];
                    const float y = parts[0]->m[13];
                    const float z = parts[0]->m[14];
                    if (shouldRunHeightProbe(bm, snap.frameOrdinal, snap.skmPostTime, x, y, z, isNew, probesThisFrame)) {
                        fieldAt<uint32_t>(bm, 0x2E4) = (snap.frameOrdinal >= 2u) ? (snap.frameOrdinal - 2u) : 0u;
                    } else {
                        fieldAt<uint32_t>(bm, 0x2E4) = snap.frameOrdinal;
                    }
                }
                reinterpret_cast<FnGeomDraw>(vtblOf(geom)[0x18 / 4])(geom, renderView, occluder, 1);
                ++g_statBmFallback;
            }
            ++g_statBundledCount;
        } else if (kind == 3) {
            // SkinnedMesh fallback (1P / dynamic lights / rare cases)
            auto* skm = static_cast<uint8_t*>(geom);
            const Mat4* xform = cfieldAt<const Mat4*>(skm, 0x5C);
            const bool isFirstPerson = (cfieldAt<uint32_t>(skm, 0x340) != 0xBF800000u);
            if (xform && !isFirstPerson) {
                const bool isNew = (cfieldAt<uint32_t>(skm, 0x20) == 0);
                if (!shouldRunHeightProbe(skm, snap.frameOrdinal, snap.skmPostTime,
                                          xform->m[12], xform->m[13], xform->m[14],
                                          isNew, probesThisFrame)) {
                    void* savedCluster = fieldAt<void*>(skm, 0x54);
                    fieldAt<void*>(skm, 0x54) = nullptr;
                    reinterpret_cast<FnGeomDraw>(vtblOf(geom)[0x18 / 4])(geom, renderView, occluder, 1);
                    fieldAt<void*>(skm, 0x54) = savedCluster;
                } else {
                    reinterpret_cast<FnGeomDraw>(vtblOf(geom)[0x18 / 4])(geom, renderView, occluder, 1);
                }
            } else {
                reinterpret_cast<FnGeomDraw>(vtblOf(geom)[0x18 / 4])(geom, renderView, occluder, 1);
            }
            ++g_statSkinnedCount;
        } else {
            reinterpret_cast<FnGeomDraw>(vtblOf(geom)[0x18 / 4])(geom, renderView, occluder, 1);
            if (kind == 1) {
                ++g_statStaticFallback;
            } else {
                ++g_statOtherCount;
            }
        }
    }
    if (g_logEnabled) {
        const int64_t tEnd = qpcNow();
        g_ticksFallbackLoop += (tEnd - tFb1);
        g_ticksTotal += (tEnd - t0);
    }

    // Trigger Phase 2C Stage 1 join + Stage 2 (BfSound::update) async launch right before Terrain::worldBegin / flushWorld.
    onEnqueueEndOverlapHook();
}

bool patchVtableSlotRva(uint8_t* base, uintptr_t vtableRva, int slotIdx, uintptr_t expectedFnRva,
                        void* replacement, void** outOrig, const char* label, LogFn logFn) {
    return patchVtableSlot(reinterpret_cast<void**>(base + vtableRva),
                           static_cast<size_t>(slotIdx),
                           reinterpret_cast<uintptr_t>(base + expectedFnRva),
                           replacement, outOrig, logFn, label);
}

} // namespace

bool installEnqueueHooks(HMODULE exeMod, HMODULE rendMod, const Config& cfg, ThreadPool* pool, LogFn logFn) {
    if (!rendMod || !cfg.mtEnqueue) return false;

    g_logEnabled = cfg.logEnabled;
    g_rendBase = reinterpret_cast<uint8_t*>(rendMod);
    g_exeBase  = reinterpret_cast<uint8_t*>(exeMod);
    g_pool = pool;
    g_mtEnqueue = cfg.mtEnqueue;

    using namespace proffsets::renddx9;
    g_poolAcquire           = reinterpret_cast<FnPoolAcquire>(g_rendBase + kFn_RenderEntryPool_Acquire);
    g_renderQueueAdd        = reinterpret_cast<FnRenderQueueAdd>(g_rendBase + kFn_RenderQueue_Add);
    g_findShaderBits        = reinterpret_cast<FnFindShaderBits>(g_rendBase + kFn_StaticMesh_FindShaderBits);
    g_skinnedFindShaderBits = reinterpret_cast<FnFindShaderBits>(g_rendBase + kFn_SkinnedMesh_FindShaderBits);
    g_mat4FullInvert        = reinterpret_cast<FnMat4FullInvert>(g_rendBase + kFn_Mat4_FullInvert);
    g_meshBoundsFinalize    = reinterpret_cast<FnMeshBoundsFinalize>(g_rendBase + kFn_MeshBoundsFinalize);
    g_skinnedUpdateHeight   = reinterpret_cast<FnSkinnedUpdateHeight>(g_rendBase + kFn_SkinnedMesh_UpdateHeight);
    g_skinnedUpdateLod      = reinterpret_cast<FnSkinnedUpdateLod>(g_rendBase + kFn_SkinnedMesh_UpdateLod);
    g_skinnedUpdateBones    = reinterpret_cast<FnSkinnedUpdateBones>(g_rendBase + kFn_SkinnedMesh_UpdateBones);
    g_skinnedMode           = reinterpret_cast<FnSkinnedMode>(g_rendBase + kFn_SkinnedMeshRenderer_Mode);
    g_rendererPostTime      = reinterpret_cast<FnRendererPostTime>(g_rendBase + kFn_Renderer_PostTime);
    g_lightMgrFadeSecs      = reinterpret_cast<FnLightMgrFadeSecs>(g_rendBase + kFn_LightMgr_FadeSeconds);
    g_bmUpdateHeight        = reinterpret_cast<FnBmUpdate>(g_rendBase + kFn_Bm_UpdateHeight);
    g_bmAnimIndex           = reinterpret_cast<FnBmAnimIndex>(g_rendBase + kFn_Bm_AnimIndex);
    g_bmUpdateLod           = reinterpret_cast<FnBmUpdate>(g_rendBase + kFn_Bm_UpdateLod);
    g_bmTmplGetShader       = reinterpret_cast<FnBmTmplGetShader>(g_rendBase + kFn_BmTmpl_GetShader);
    g_fnGetZeroMat          = reinterpret_cast<FnGetZeroMat>(g_rendBase + kFn_Rend_ZeroMat);
    g_bmStateMgrPtr         = reinterpret_cast<void**>(g_rendBase + kGlobal_BmStateMgr);
    g_bmQualityMasks = reinterpret_cast<const VC71Vector<uint32_t>*>(
        g_rendBase + kGlobal_BmQualityMasksFirst - offsetof(VC71Vector<uint32_t>, first));
    g_bmEnvTexOwnerPtr      = reinterpret_cast<uint8_t**>(g_rendBase + kGlobal_BmEnvTexOwner);

    g_vtableStaticMesh   = g_rendBase + kVtable_StaticMesh;
    g_vtableBundledMesh  = g_rendBase + kVtable_BundledMesh;
    g_vtableSkinnedMesh  = g_rendBase + kVtable_SkinnedMesh;

    g_rendererBasePtr        = reinterpret_cast<void**>(g_rendBase + kGlobal_RendererBase);
    g_rendererPtr            = reinterpret_cast<void**>(g_rendBase + kGlobal_Renderer);
    g_renderEntryPoolPtr     = reinterpret_cast<RenderEntryPoolRaw**>(g_rendBase + kGlobal_RenderEntryPool);
    g_renderQueuesPtr        = reinterpret_cast<RenderQueueTableRaw**>(g_rendBase + kGlobal_RenderQueues);
    g_staticMeshRendererPtr  = reinterpret_cast<uint8_t**>(g_rendBase + kGlobal_StaticMeshRenderer);
    g_skinnedMeshRendererPtr = reinterpret_cast<uint8_t**>(g_rendBase + kGlobal_SkinnedMeshRenderer);
    g_lightManagerPtr        = reinterpret_cast<uint8_t**>(g_rendBase + kGlobal_LightManager);
    g_playerManagerPtr       = reinterpret_cast<void**>(g_rendBase + kGlobal_PlayerManager);
    g_windManagerPtr         = g_exeBase ? reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_WindManager) : nullptr;

    g_shaderComboFlags        = reinterpret_cast<const uint32_t*>(g_rendBase + kGlobal_ShaderComboFlags);
    g_staticMeshQualityMasks  = reinterpret_cast<VC71Vector<uint32_t>*>(g_rendBase + kGlobal_StaticMeshQualityMasks);
    g_skinnedMeshQualityMasks = reinterpret_cast<VC71Vector<uint32_t>*>(g_rendBase + kGlobal_SkinnedMeshQualityMasks);

    g_staticBatch.reserve(4096);
    g_skinnedBatch.reserve(256);
    g_mainFallback.reserve(512);
    g_mainFallbackKind.reserve(512);
    for (uint32_t w = 0; w < kMaxWorkers; ++w) {
        g_workerScratch[w].items.reserve(1024);
        g_workerScratch[w].fallbackStatic.reserve(64);
    }

    void* orig = nullptr;
    bool ok = patchVtableSlotRva(g_rendBase, kVtable_ObjectDrawer, kSlot_ObjectDrawer_Enqueue,
                                 kFn_ObjectDrawer_Enqueue, reinterpret_cast<void*>(&hookObjectDrawerEnqueue),
                                 &orig, "ObjectDrawer::enqueue", logFn);
    if (ok) {
        g_origEnqueue = reinterpret_cast<FnEnqueueOrig>(orig);
        setEnqueueBarrierActive(true);
        logFn("enqueue hooks installed (mt=%d workers=%u)",
              g_mtEnqueue ? 1 : 0, g_pool ? g_pool->workerCount() : 0u);
    }
    return ok;
}

bool enqueueStaticMeshBatch(void* const* geometries, uint32_t count, void* renderView) {
    if (!geometries || count == 0) return true;
    if (!g_rendBase || !g_poolAcquire || !g_renderQueueAdd || !g_findShaderBits || !g_vtableStaticMesh) {
        return false;
    }

    void* rendererBase = g_rendererBasePtr ? *g_rendererBasePtr : nullptr;
    uint8_t* renderer  = g_rendererPtr ? static_cast<uint8_t*>(*g_rendererPtr) : nullptr;
    RenderEntryPoolRaw* pool = g_renderEntryPoolPtr ? *g_renderEntryPoolPtr : nullptr;
    RenderQueueTableRaw* rqTable = g_renderQueuesPtr ? *g_renderQueuesPtr : nullptr;
    uint8_t* smr = g_staticMeshRendererPtr ? *g_staticMeshRendererPtr : nullptr;
    uint8_t* lightMgr = g_lightManagerPtr ? *g_lightManagerPtr : nullptr;
    if (!rendererBase || !renderer || !pool || !rqTable || !smr || !lightMgr) {
        return false;
    }

    using FnGetUint = uint32_t (__attribute__((thiscall)) *)(void*);
    const uint32_t curFrameOrd = reinterpret_cast<FnGetUint>(vtblOf(rendererBase)[0x54 / 4])(rendererBase);

    FrameSnapshot& snap = g_cachedSnap;
    bool noDynamicLights = false;
    if (snap.valid && snap.frameOrdinal == curFrameOrd &&
        snap.lightMgr == lightMgr && snap.transparencyQueue == rqTable->slots[1] &&
        renderView != nullptr && (renderView == snap.mainView || renderView == snap.viewDup)) {
        const auto& visibleLights = cfieldAt<VC71Vector<void*>>(lightMgr, 0x1D0);
        if (visibleLights.empty()) {
            snap.dynLightCount = 0u;
            snap.forceAllDynamicLights = false;
        } else if (snap.dynLightCount == 0u && !snap.forceAllDynamicLights) {
            if (!captureFrameSnapshot(snap, rendererBase, renderer, rqTable, smr, lightMgr, noDynamicLights)) {
                snap.valid = false;
                return false;
            }
        }
    } else {
        if (!captureFrameSnapshot(snap, rendererBase, renderer, rqTable, smr, lightMgr, noDynamicLights)) {
            snap.valid = false;
            return false;
        }
    }

    g_staticBatch.clear();
    g_mainFallback.clear();
    uint32_t maxStaticEntries = 0;

    for (uint32_t i = 0; i < count; ++i) {
        void* geom = geometries[i];
        if (!geom) continue;
        void* vptr = *reinterpret_cast<void**>(geom);
        if (vptr == g_vtableStaticMesh) {
            uint8_t* sm = static_cast<uint8_t*>(geom);
            uint32_t matCount = 0;
            bool windOk = true;
            bool lmOk = true;
            if (isStaticMeshEligibleForFastPath(sm, snap, matCount, &windOk, &lmOk)) {
                maxStaticEntries += matCount;
                g_staticBatch.push_back(sm);
            } else {
                if (!windOk) ++g_statExtFbWind;
                else if (!lmOk) ++g_statExtFbLm;
                g_mainFallback.push_back(geom);
            }
        } else {
            g_mainFallback.push_back(geom);
        }
    }

    const uint32_t staticCount = static_cast<uint32_t>(g_staticBatch.size());
    if (staticCount > 0) {
        const uint32_t numSlots = std::min<uint32_t>(kMaxWorkers, (g_pool ? g_pool->workerCount() : 0) + 1u);
        bool poolReady = true;
        if (!dispatchStaticAndSkinnedBatch(snap, pool, smr, maxStaticEntries,
                                           staticCount, /*skinnedCount=*/0u, numSlots,
                                           /*minParallelJobs=*/64u, /*staticGrain=*/32u, /*staticGrainDiv=*/4u,
                                           /*capSkinnedGrain=*/false,
                                           poolReady, nullptr, nullptr, nullptr)) {
            return false;
        }

        g_statExtFast += staticCount;
        for (uint32_t w = 0; w < numSlots; ++w) {
            for (uint8_t* fb : g_workerScratch[w].fallbackStatic) {
                reinterpret_cast<FnGeomDraw>(vtblOf(fb)[0x18 / 4])(fb, renderView, nullptr, 1);
                ++g_statExtFbLod;
            }
        }
    }

    g_statExtFallback += g_mainFallback.size();
    for (void* geom : g_mainFallback) {
        reinterpret_cast<FnGeomDraw>(vtblOf(geom)[0x18 / 4])(geom, renderView, nullptr, 1);
    }
    return true;
}

void resetEnqueueCaches() {
    for (auto& slot : g_bmShaderCache) {
        slot = BmShaderCacheSlot{};
    }
    for (uint32_t w = 0; w < kMaxWorkers; ++w) {
        for (auto& e : g_workerScratch[w].staticShaderCache) {
            e = ShaderLookupEntry{};
        }
        for (auto& e : g_workerScratch[w].skinnedShaderCache) {
            e = ShaderLookupEntry{};
        }
    }
    for (auto& s : g_heightCache) {
        s = HeightProbeSlot{};
    }
    g_cachedSnap.valid = false;
}

void logEnqueueStats(LogFn logFn) {
    if (!logFn || g_statCalls == 0) return;
    const double toMs = 1000.0 / static_cast<double>(qpcFreq());
    const double invCalls = 1.0 / static_cast<double>(g_statCalls);
    logFn("enqueue stats: calls=%llu avgTotal=%.3fms (classify=%.3f heightProbe=%.3f par=%.3f merge=%.3f staticFb=%.3f fbLoop=%.3f)",
          static_cast<unsigned long long>(g_statCalls),
          g_ticksTotal * toMs * invCalls,
          g_ticksClassify * toMs * invCalls,
          g_ticksHeightProbe * toMs * invCalls,
          g_ticksParallel * toMs * invCalls,
          g_ticksMerge * toMs * invCalls,
          g_ticksFallbackStatic * toMs * invCalls,
          g_ticksFallbackLoop * toMs * invCalls);
    logFn("enqueue counts/f: staticFast=%.1f (entries=%.1f) staticFb=%.1f bundled=%.1f(fast=%.1f fb=%.1f) skinnedFast=%.1f skinnedFb=%.1f other=%.1f heightProbes(run=%.1f skip=%.1f new=%llu miss=%llu urg=%llu age=%llu)",
          g_statStaticFast * invCalls,
          g_statStaticEntries * invCalls,
          g_statStaticFallback * invCalls,
          g_statBundledCount * invCalls,
          g_statBmFast * invCalls,
          g_statBmFallback * invCalls,
          g_statSkinnedPrepped * invCalls,
          g_statSkinnedCount * invCalls,
          g_statOtherCount * invCalls,
          g_statHeightProbesRun * invCalls,
          g_statHeightProbesSkipped * invCalls,
          static_cast<unsigned long long>(g_statHpNew),
          static_cast<unsigned long long>(g_statHpMiss),
          static_cast<unsigned long long>(g_statHpUrgent),
          static_cast<unsigned long long>(g_statHpAged));
    if (g_statExtFast + g_statExtFallback > 0) {
        logFn("enqueue extBatch: fast=%llu fb=%llu (wind=%llu lm=%llu lod=%llu)",
              static_cast<unsigned long long>(g_statExtFast),
              static_cast<unsigned long long>(g_statExtFallback),
              static_cast<unsigned long long>(g_statExtFbWind),
              static_cast<unsigned long long>(g_statExtFbLm),
              static_cast<unsigned long long>(g_statExtFbLod));
    }
    if (g_statDynLightFrames > 0) {
        logFn("enqueue dynLights: frames=%llu keptFast=%llu hitFb=%llu",
              static_cast<unsigned long long>(g_statDynLightFrames),
              static_cast<unsigned long long>(g_statDynLightKeptFast),
              static_cast<unsigned long long>(g_statDynLightHitFb));
    }
}

} // namespace propti
