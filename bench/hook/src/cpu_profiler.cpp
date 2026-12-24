#include "cpu_profiler.h"
#include "pr_offsets.h"

#include <windows.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <x86intrin.h>

namespace prbench {

namespace {

struct ScopeMeta {
    const char* name;
    const char* category;
};

static const ScopeMeta kScopeMeta[kCpuScopeCount] = {
    // Sim (30Hz)
    {"GameClient::update",         "Sim"},
    {"GameClient::receive",        "Sim"},
    {"GameClient::stepWorld",      "Sim"},
    {"EventMgr::processEvents",    "Sim"},
    {"Game::updateTriggerMgr",     "Sim"},
    {"GameLogic::update",          "Sim"},
    {"GameClient::sampleInput",    "Sim"},
    {"ObjectMgr::updateObjects",   "Sim"},
    {"PhysicsNodeMgr::update",     "Sim"},
    {"GameClient::predictRemote",  "Sim"},
    {"Game::updateWorldCollision", "Sim"},
    {"GameClient::stepLocalPred",  "Sim"},
    {"BF2Sound::update",           "Audio"},
    {"GameClient::transmit",       "Sim"},

    // Per-Frame World / Script
    {"Demo::updateTicks",          "World"},
    {"BF2Engine::updateInput",     "World"},
    {"HudInfoLayer::update",       "World"},
    {"FrameInterp::update",        "World"},
    {"PythonHost::update",         "Script"},
    {"FrameEventMgr::process",     "World"},
    {"ObjectMgr::updateGrid",      "World"},
    {"RagDoll::update",            "World"},
    {"ObjectMgr::frameUpdates",    "World"},
    {"Players::frameUpdate",       "World"},
    {"FrameInterp::interpolate",   "World"},
    {"Demo::visualUpdate",         "World"},
    {"FrameInterp::postRender",    "World"},
    {"BF2Console::update",         "World"},
    {"HudMgr::execCommands",       "World"},
    {"Demo::endMainLoop",          "World"},

    // Render Container & Prep (before BeginScene)
    {"Renderer::renderFrame",      "RenderOther"},
    {"ObjectDrawer::cullPrep",     "RenderPrep"},
    {"SkyDome::update",            "RenderPrep"},
    {"Undergrowth::update",        "RenderPrep"},
    {"LightMgr::update",           "RenderPrep"},
    {"ParticleMgr::update",        "RenderPrep"},
    {"DecalMgr::update",           "RenderPrep"},
    {"HudMgr::framePrep",          "RenderPrep"},
    {"EnvMapMgr::update",          "RenderPrep"},

    // Render Draw (inside BeginScene)
    {"LightMgr::prepareFrame",     "RenderDraw"},
    {"LightMgr::shadowMaps",       "RenderDraw"},
    {"Renderer::clearRT",          "RenderDraw"},
    {"ParticleMgr::bracket",       "RenderDraw"},
    {"ObjectDrawer::enqueue",      "RenderDraw"},
    {"Terrain::worldBegin",        "RenderDraw"},
    {"OverGrowth::render",         "RenderDraw"},
    {"RenderQueues::flushWorld",   "RenderDraw"},
    {"Undergrowth::render",        "RenderDraw"},
    {"Terrain::worldEnd",          "RenderDraw"},
    {"Road::queuePass",            "RenderDraw"},
    {"Road::renderListener",       "RenderDraw"},
    {"SkyDome::render",            "RenderDraw"},
    {"DecalMgr::render",           "RenderDraw"},
    {"RenderQueues::flushTransp",  "RenderDraw"},
    {"RenderQueues::flushWithArg", "RenderDraw"},
    {"ParticleMgr::draw",          "RenderDraw"},
    {"PostProd::pass",             "RenderDraw"},
    {"HudMgr::render",             "RenderDraw"},
    {"D3D9::EndScene",             "RenderDraw"},

    // Present / Post-Present
    {"prbench::prePresent",        "Bench"},
    {"D3D9::Present",              "Present"},
    {"Renderer::gpuFenceWait",     "Present"},
    {"Renderer::geomStreamTick",   "RenderPost"},
};

struct StackEntry {
    uint32_t origRet;
    int32_t scopeId; // -1 if sampling inactive or non-main thread
    int64_t startQpc;
    int64_t childTicks;
};

constexpr int kMaxDepth = 256;

struct ThreadRetStack {
    DWORD tid = 0;
    int depth = 0;
    StackEntry frames[kMaxDepth];
};

// Main-thread fast path + fallback pool for any background threads that
// happen to call a hooked vtable slot (so they always return cleanly).
DWORD g_mainThreadId = 0;
ThreadRetStack g_mainStack{};
constexpr int kMaxAuxThreads = 64;
ThreadRetStack g_auxStacks[kMaxAuxThreads]{};
CRITICAL_SECTION g_auxCs;
bool g_auxCsInit = false;

volatile bool g_samplingActive = false;
int64_t g_qpcFreq = 1;

// Per-frame live accumulators (main thread only)
int64_t g_curSelfTicks[kCpuScopeCount] = {};
int64_t g_curInclTicks[kCpuScopeCount] = {};
uint64_t g_curCalls[kCpuScopeCount] = {};
int32_t g_activeDepth[kCpuScopeCount] = {};

// Recorded run accumulators (main thread only)
int64_t g_recSelfTicks[kCpuScopeCount] = {};
int64_t g_recInclTicks[kCpuScopeCount] = {};
int64_t g_recMaxSelfTicks[kCpuScopeCount] = {};
int64_t g_recMaxInclTicks[kCpuScopeCount] = {};
uint64_t g_recCalls[kCpuScopeCount] = {};

inline int64_t readQpcInt() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

// Pure integer-only __stdcall hooks invoked by generated x86 stubs.
// MUST NOT touch x87 FPU registers so any float/double return in ST(0) is preserved.
extern "C" void __stdcall CpuProf_Enter(uint32_t scopeId, uint32_t origRet) {
    DWORD tid = GetCurrentThreadId();
    if (tid != g_mainThreadId) {
        EnterCriticalSection(&g_auxCs);
        ThreadRetStack* st = nullptr;
        for (int i = 0; i < kMaxAuxThreads; ++i) {
            if (g_auxStacks[i].tid == tid) { st = &g_auxStacks[i]; break; }
        }
        if (!st) {
            for (int i = 0; i < kMaxAuxThreads; ++i) {
                if (g_auxStacks[i].tid == 0) {
                    g_auxStacks[i].tid = tid;
                    g_auxStacks[i].depth = 0;
                    st = &g_auxStacks[i];
                    break;
                }
            }
        }
        if (st && st->depth < kMaxDepth) {
            st->frames[st->depth++] = StackEntry{origRet, -1, 0, 0};
        }
        LeaveCriticalSection(&g_auxCs);
        return;
    }
    int d = g_mainStack.depth;
    if (d >= kMaxDepth) return;
    if (!g_samplingActive || scopeId >= static_cast<uint32_t>(kCpuScopeCount)) {
        g_mainStack.frames[d] = StackEntry{origRet, -1, 0, 0};
        g_mainStack.depth = d + 1;
        return;
    }
    int64_t t0 = readQpcInt();
    g_mainStack.frames[d] = StackEntry{origRet, static_cast<int32_t>(scopeId), t0, 0};
    g_mainStack.depth = d + 1;
    g_activeDepth[scopeId]++;
}

extern "C" uint32_t __stdcall CpuProf_Exit() {
    DWORD tid = GetCurrentThreadId();
    if (tid != g_mainThreadId) {
        EnterCriticalSection(&g_auxCs);
        uint32_t ret = 0;
        for (int i = 0; i < kMaxAuxThreads; ++i) {
            if (g_auxStacks[i].tid == tid) {
                if (g_auxStacks[i].depth > 0) {
                    ret = g_auxStacks[i].frames[--g_auxStacks[i].depth].origRet;
                }
                if (g_auxStacks[i].depth == 0) {
                    g_auxStacks[i].tid = 0; // recycle slot when thread exits hooked scope
                }
                break;
            }
        }
        LeaveCriticalSection(&g_auxCs);
        return ret;
    }
    if (g_mainStack.depth <= 0) return 0;
    StackEntry f = g_mainStack.frames[--g_mainStack.depth];
    if (f.scopeId >= 0 && f.scopeId < kCpuScopeCount) {
        int64_t t1 = readQpcInt();
        int64_t elapsed = (t1 >= f.startQpc) ? (t1 - f.startQpc) : 0;
        int64_t self = (elapsed >= f.childTicks) ? (elapsed - f.childTicks) : 0;

        // Attribute full elapsed time to parent's childTicks if parent is also active
        if (g_mainStack.depth > 0) {
            StackEntry& parent = g_mainStack.frames[g_mainStack.depth - 1];
            if (parent.scopeId >= 0) {
                parent.childTicks += elapsed;
            }
        }

        g_activeDepth[f.scopeId]--;
        g_curSelfTicks[f.scopeId] += self;
        if (g_activeDepth[f.scopeId] <= 0) {
            g_activeDepth[f.scopeId] = 0;
            g_curInclTicks[f.scopeId] += elapsed;
        }
        g_curCalls[f.scopeId]++;
    }
    return f.origRet;
}

bool isReadableRange(const void* ptr, size_t len) {
    if (!ptr) return false;
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(ptr, &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    if (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) return false;
    uintptr_t p = reinterpret_cast<uintptr_t>(ptr);
    uintptr_t end = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
    return (p + len) <= end;
}

// ---------------------------------------------------------------------------
// Opt-in Sim-Tick & Hitch Diagnostic (PRBENCH_SIM_DIAG=1)
// ---------------------------------------------------------------------------
bool g_simDiagEnabled = false;
bool g_simDiagHooked = false;
uintptr_t g_simExeBase = 0;
std::string g_simDiagLogPath;
uint32_t g_simRecFrameIdx = 0;
uint32_t g_simSpikeLogs = 0;

struct Vc71Str {
    uint32_t allocPad;
    union { char buf[16]; const char* ptr; } bx;
    uint32_t size;
    uint32_t capacity;
    const char* c_str() const { return (capacity >= 16u) ? (bx.ptr ? bx.ptr : "") : bx.buf; }
};

struct RbNode {
    RbNode* left;
    RbNode* parent;
    RbNode* right;
    uint32_t key;
    void* value;
    uint8_t color;
    uint8_t isnil;
};

struct SimDiagBucket {
    uint32_t vtbl = 0;
    uint32_t classId = 0;
    char sampleName[48] = {};
    uint64_t callsNear = 0;
    uint64_t tscNear = 0;
    uint64_t callsExemptFar = 0;
    uint64_t tscExemptFar = 0;
    uint64_t callsSweepFar = 0;
    uint64_t tscSweepFar = 0;
};

constexpr int kSimDiagMaxBuckets = 256;
SimDiagBucket g_simBuckets[kSimDiagMaxBuckets]{};
int g_simBucketCount = 0;

struct SimDiagStats {
    uint64_t totalTicks = 0;
    uint64_t normalTicks = 0;
    uint64_t sweepTicks = 0;
    int64_t qpcNormalSum = 0;
    int64_t qpcNormalMax = 0;
    int64_t qpcSweepSum = 0;
    int64_t qpcSweepMax = 0;
    uint64_t tscTotal = 0;
    int64_t qpcTotal = 0;
    uint64_t tscLoopTotal = 0;
    uint64_t tscHandleUpdateTotal = 0;
    uint64_t tscRemoveDef = 0;
    uint64_t tscDestroy = 0;
    uint64_t tscCheckMsg = 0;
    uint64_t sumMapSize = 0;
    uint64_t sumSkipFlag1 = 0;
    uint64_t sumSkipFreq = 0;
    uint64_t sumSkipDist = 0;
    uint64_t sumCallNear = 0;
    uint64_t sumCallExemptFar = 0;
    uint64_t sumCallSweepFar = 0;
    uint64_t sumRespMesh = 0;
    uint64_t sumRespPoint = 0;
    uint64_t sumRespRotPt = 0;
    uint64_t sumRespSoldier = 0;
    uint64_t sumRespChild = 0;
    uint64_t sumPhysNodes = 0;
    float lastRadius = 0.0f;
} g_simStats{};

using FnUpdateObjects = void (__attribute__((thiscall)) *)(void*, float, uint32_t, uint32_t);
FnUpdateObjects g_origUpdateObjects = nullptr;

SimDiagBucket* findOrAddSimBucket(uint32_t vtbl, uint32_t classId, void* tmpl) {
    for (int i = 0; i < g_simBucketCount; ++i) {
        if (g_simBuckets[i].vtbl == vtbl && g_simBuckets[i].classId == classId) {
            return &g_simBuckets[i];
        }
    }
    if (g_simBucketCount >= kSimDiagMaxBuckets) return nullptr;
    SimDiagBucket& b = g_simBuckets[g_simBucketCount++];
    b = SimDiagBucket{};
    b.vtbl = vtbl;
    b.classId = classId;
    if (tmpl && isReadableRange(reinterpret_cast<const uint8_t*>(tmpl) + 0x0C, sizeof(Vc71Str))) {
        const auto* ns = reinterpret_cast<const Vc71Str*>(reinterpret_cast<const uint8_t*>(tmpl) + 0x0C);
        if (ns->size > 0 && ns->size < 256) {
            const char* cs = ns->c_str();
            if (cs && isReadableRange(cs, 1)) {
                std::strncpy(b.sampleName, cs, sizeof(b.sampleName) - 1);
                b.sampleName[sizeof(b.sampleName) - 1] = '\0';
            }
        }
    }
    return &b;
}

uint32_t countRespList(void* rpm, uintptr_t off) {
    if (!rpm) return 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(rpm) + off;
    void* head = *reinterpret_cast<void* const*>(p);
    void* tail = *reinterpret_cast<void* const*>(p + 4);
    if (!head) return 0;
    void* end = tail ? *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(tail) + 8) : nullptr;
    uint32_t n = 0;
    for (void* cur = head; cur != end && n < 10000; cur = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(cur) + 8)) {
        ++n;
    }
    return n;
}

void __attribute__((thiscall)) hookSimDiagUpdateObjects(void* thisPtr, float dt, uint32_t type, uint32_t flags) {
    if (!g_samplingActive || !g_origUpdateObjects || !g_simExeBase) {
        if (g_origUpdateObjects) g_origUpdateObjects(thisPtr, dt, type, flags);
        return;
    }

    // Check server mode
    void* gameLogic = *reinterpret_cast<void**>(g_simExeBase + proffsets::exe::kGlobal_GameLogic);
    if (gameLogic) {
        using FnIsServer = uint8_t (__attribute__((thiscall)) *)(void*);
        void** glVt = *reinterpret_cast<void***>(gameLogic);
        if (reinterpret_cast<FnIsServer>(glVt[0x13C / 4])(gameLogic)) {
            g_origUpdateObjects(thisPtr, dt, type, flags);
            return;
        }
    }

    int64_t q0 = readQpcInt();
    uint64_t t0 = __rdtsc();

    uint8_t* objMgr = reinterpret_cast<uint8_t*>(thisPtr);
    objMgr[0x30] = 1; // m_isUpdatingObjects = true

    using FnGetTick = uint32_t (__cdecl *)();
    uint32_t tick = reinterpret_cast<FnGetTick>(g_simExeBase + 0x0C4420)();

    float camMat[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
    float viewDist = 0.0f;
    void** omVt = *reinterpret_cast<void***>(thisPtr);
    using FnGetCam = void (__attribute__((thiscall)) *)(void*, float*, void*, float*);
    reinterpret_cast<FnGetCam>(omVt[0x10C / 4])(thisPtr, camMat, nullptr, &viewDist);

    float* cullFactorPtr = *reinterpret_cast<float**>(g_simExeBase + 0x60F754);
    float radius = (cullFactorPtr ? (*cullFactorPtr * viewDist) : (0.5f * viewDist));
    if (radius < 200.0f) radius = 200.0f;
    if (radius > 2000.0f) radius = 2000.0f;
    float radiusSq = radius * radius;
    g_simStats.lastRadius = radius;

    uint32_t& clientUpdTick = *reinterpret_cast<uint32_t*>(objMgr + 0x13C);
    bool is2HzSweep = (tick >= clientUpdTick);

    const uint32_t cidEngine = *reinterpret_cast<const uint32_t*>(g_simExeBase + 0x51C1EC);
    const uint32_t cidFireArm = *reinterpret_cast<const uint32_t*>(g_simExeBase + 0x51C250);
    const uint32_t cidEff = *reinterpret_cast<const uint32_t*>(g_simExeBase + 0x51C1E4);
    const uint32_t cidAirEff = *reinterpret_cast<const uint32_t*>(g_simExeBase + 0x51C218);
    const uint32_t cidWhlEff = *reinterpret_cast<const uint32_t*>(g_simExeBase + 0x51C214);

    RbNode* head = *reinterpret_cast<RbNode**>(objMgr + 0x4C);
    uint32_t mapSize = *reinterpret_cast<uint32_t*>(objMgr + 0x50);
    g_simStats.sumMapSize += mapSize;

    uint64_t tLoop0 = __rdtsc();
    uint64_t handleUpdTsc = 0;

    using FnGetU32 = uint32_t (__attribute__((thiscall)) *)(void*);
    using FnGetPos = const float* (__attribute__((thiscall)) *)(void*);
    using FnHandleUpd = void (__attribute__((thiscall)) *)(void*, float, uint32_t);

    RbNode* it = head->left;
    while (it != head) {
        void* obj = it->value;
        uint32_t objFlags = *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(obj) + 0x04);
        if (objFlags & 1u) {
            g_simStats.sumSkipFlag1++;
        } else {
            void** oVt = *reinterpret_cast<void***>(obj);
            uint32_t freq = reinterpret_cast<FnGetU32>(oVt[0xBC / 4])(obj);
            if (freq != type) {
                g_simStats.sumSkipFreq++;
            } else {
                void* tmpl = *reinterpret_cast<void* const*>(reinterpret_cast<const uint8_t*>(obj) + 0x14);
                void** tVt = *reinterpret_cast<void***>(tmpl);
                uint32_t cid = reinterpret_cast<FnGetU32>(tVt[0x10 / 4])(tmpl);
                const float* p = reinterpret_cast<FnGetPos>(oVt[0x68 / 4])(obj);
                float dx = camMat[12] - p[0];
                float dy = camMat[13] - p[1];
                float dz = camMat[14] - p[2];
                float d2 = dx * dx + dy * dy + dz * dz;

                int reason = 0; // 1=near, 2=exemptFar, 3=sweepFar
                if (radiusSq > d2) {
                    reason = 1;
                } else if (cid == cidEngine || cid == cidFireArm || cid == cidEff || cid == cidAirEff || cid == cidWhlEff) {
                    reason = 2;
                } else if (is2HzSweep) {
                    reason = 3;
                }

                if (reason != 0) {
                    uint64_t ht0 = __rdtsc();
                    reinterpret_cast<FnHandleUpd>(oVt[0xAC / 4])(obj, dt, flags);
                    uint64_t dtTsc = __rdtsc() - ht0;
                    handleUpdTsc += dtTsc;
                    SimDiagBucket* b = findOrAddSimBucket(reinterpret_cast<uint32_t>(oVt), cid, tmpl);
                    if (reason == 1) {
                        g_simStats.sumCallNear++;
                        if (b) { b->callsNear++; b->tscNear += dtTsc; }
                    } else if (reason == 2) {
                        g_simStats.sumCallExemptFar++;
                        if (b) { b->callsExemptFar++; b->tscExemptFar += dtTsc; }
                    } else {
                        g_simStats.sumCallSweepFar++;
                        if (b) { b->callsSweepFar++; b->tscSweepFar += dtTsc; }
                    }
                } else {
                    g_simStats.sumSkipDist++;
                }
            }
        }

        // VC7.1 RB-tree successor
        if (!it->isnil) {
            if (!it->right->isnil) {
                it = it->right;
                while (!it->left->isnil) it = it->left;
            } else {
                RbNode* par = it->parent;
                while (!par->isnil && it == par->right) {
                    it = par;
                    par = it->parent;
                }
                it = par;
            }
        }
    }
    if (is2HzSweep) {
        clientUpdTick = tick + 15;
    }
    uint64_t tLoop1 = __rdtsc();
    g_simStats.tscLoopTotal += (tLoop1 - tLoop0);
    g_simStats.tscHandleUpdateTotal += handleUpdTsc;

    // Drain m_removeFromUpdateList (+0x34 VC7.1 vector: +0x38 first, +0x3C last)
    uint64_t tRem0 = __rdtsc();
    objMgr[0x30] = 0; // m_isUpdatingObjects = false
    void** remFirst = *reinterpret_cast<void***>(objMgr + 0x38);
    void** remLast  = *reinterpret_cast<void***>(objMgr + 0x3C);
    using FnRemove = void (__attribute__((thiscall)) *)(void*, void*);
    for (void** p = remFirst; p != remLast; ++p) {
        reinterpret_cast<FnRemove>(omVt[0xF4 / 4])(thisPtr, *p);
    }
    using FnVecResize = void (__attribute__((thiscall)) *)(void*, uint32_t, uint32_t);
    reinterpret_cast<FnVecResize>(g_simExeBase + proffsets::exe::kFn_PtrVec_Resize)(objMgr + 0x34, 0, 0);
    uint64_t tRem1 = __rdtsc();
    g_simStats.tscRemoveDef += (tRem1 - tRem0);

    // destroyObjects() (+0x98)
    using FnVoid = void (__attribute__((thiscall)) *)(void*);
    reinterpret_cast<FnVoid>(omVt[0x98 / 4])(thisPtr);
    uint64_t tDes1 = __rdtsc();
    g_simStats.tscDestroy += (tDes1 - tRem1);

    // checkMessages(dt) (0x00725C40)
    using FnFloat = void (__attribute__((thiscall)) *)(void*, float);
    reinterpret_cast<FnFloat>(g_simExeBase + 0x325C40)(thisPtr, dt);
    uint64_t tMsg1 = __rdtsc();
    g_simStats.tscCheckMsg += (tMsg1 - tDes1);

    int64_t q1 = readQpcInt();
    int64_t dq = (q1 >= q0) ? (q1 - q0) : 0;
    g_simStats.totalTicks++;
    g_simStats.qpcTotal += dq;
    g_simStats.tscTotal += (tMsg1 - t0);
    if (is2HzSweep) {
        g_simStats.sweepTicks++;
        g_simStats.qpcSweepSum += dq;
        if (dq > g_simStats.qpcSweepMax) g_simStats.qpcSweepMax = dq;
    } else {
        g_simStats.normalTicks++;
        g_simStats.qpcNormalSum += dq;
        if (dq > g_simStats.qpcNormalMax) g_simStats.qpcNormalMax = dq;
    }

    // Sample ResponsePhysicsManager and PhysicsNodeManager list sizes
    void* rpm = *reinterpret_cast<void**>(g_simExeBase + 0x605F98);
    if (rpm) {
        g_simStats.sumRespMesh    += countRespList(rpm, 0x08);
        g_simStats.sumRespPoint   += countRespList(rpm, 0x10);
        g_simStats.sumRespRotPt   += countRespList(rpm, 0x18);
        g_simStats.sumRespSoldier += countRespList(rpm, 0x20);
        g_simStats.sumRespChild   += countRespList(rpm, 0x28);
    }
    void* pnm = *reinterpret_cast<void**>(g_simExeBase + proffsets::exe::kGlobal_PhysicsNodeManager);
    if (pnm && isReadableRange(reinterpret_cast<const uint8_t*>(pnm) + 0x10, 4)) {
        g_simStats.sumPhysNodes += *reinterpret_cast<const uint32_t*>(reinterpret_cast<const uint8_t*>(pnm) + 0x10);
    }
}

} // namespace

CpuProfiler::CpuProfiler() {
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    g_qpcFreq = (freq.QuadPart > 0) ? freq.QuadPart : 1;
    if (!g_auxCsInit) {
        InitializeCriticalSection(&g_auxCs);
        g_auxCsInit = true;
    }
}

CpuProfiler::~CpuProfiler() {
    uninstallAllHooks();
    if (stubPage_) {
        VirtualFree(stubPage_, 0, MEM_RELEASE);
        stubPage_ = nullptr;
    }
}

void CpuProfiler::configure(bool enabled, const std::string& logPath) {
    enabled_ = enabled;
    logPath_ = logPath;
    g_simDiagLogPath = logPath;
    const char* simDiagEnv = std::getenv("PRBENCH_SIM_DIAG");
    g_simDiagEnabled = enabled && simDiagEnv && (simDiagEnv[0] == '1' || simDiagEnv[0] == 'y' || simDiagEnv[0] == 't');
    g_mainThreadId = GetCurrentThreadId();
    resetRecorded();
    if (enabled_) {
        logLine("cpu_profiler enabled (mainTid=%lu simDiag=%d)", static_cast<unsigned long>(g_mainThreadId), g_simDiagEnabled ? 1 : 0);
    }
}

void CpuProfiler::logLine(const char* fmt, ...) const {
    if (logPath_.empty()) return;
    std::FILE* fp = std::fopen(logPath_.c_str(), "ab");
    if (!fp) return;
    std::fprintf(fp, "[prbench][cpuprof] ");
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(fp, fmt, ap);
    va_end(ap);
    std::fprintf(fp, "\n");
    std::fclose(fp);
}

uint8_t* CpuProfiler::emitStub(int scopeId, void* origTarget) {
    if (!stubPage_) {
        stubPage_ = reinterpret_cast<uint8_t*>(
            VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        stubUsed_ = 0;
    }
    if (!stubPage_ || stubUsed_ + 48 > 4096) return nullptr;

    uint8_t* s = stubPage_ + stubUsed_;
    uint8_t* p = s;

    auto emitRel32 = [](uint8_t*& cur, void* target) {
        uintptr_t nextIp = reinterpret_cast<uintptr_t>(cur) + 4;
        int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(target) - nextIp);
        std::memcpy(cur, &rel, 4);
        cur += 4;
    };

    // 0x00: pop eax                  ; origRet
    *p++ = 0x58;
    // 0x01: push ecx                 ; save ECX (this)
    *p++ = 0x51;
    // 0x02: push edx                 ; save EDX
    *p++ = 0x52;
    // 0x03: push eax                 ; arg2: origRet
    *p++ = 0x50;
    // 0x04: push imm32               ; arg1: scopeId
    *p++ = 0x68;
    uint32_t sid = static_cast<uint32_t>(scopeId);
    std::memcpy(p, &sid, 4);
    p += 4;
    // 0x09: call CpuProf_Enter       ; __stdcall (cleans 8 bytes)
    *p++ = 0xE8;
    emitRel32(p, reinterpret_cast<void*>(&CpuProf_Enter));
    // 0x0E: pop edx
    *p++ = 0x5A;
    // 0x0F: pop ecx
    *p++ = 0x59;
    // 0x10: call origTarget
    *p++ = 0xE8;
    emitRel32(p, origTarget);
    // 0x15: push eax                 ; save return EAX
    *p++ = 0x50;
    // 0x16: push edx                 ; save return EDX
    *p++ = 0x52;
    // 0x17: call CpuProf_Exit        ; returns origRet in EAX
    *p++ = 0xE8;
    emitRel32(p, reinterpret_cast<void*>(&CpuProf_Exit));
    // 0x1C: mov ecx, eax
    *p++ = 0x89;
    *p++ = 0xC1;
    // 0x1E: pop edx
    *p++ = 0x5A;
    // 0x1F: pop eax
    *p++ = 0x58;
    // 0x20: jmp ecx
    *p++ = 0xFF;
    *p++ = 0xE1;

    // Pad to 16-byte boundary
    size_t len = static_cast<size_t>(p - s);
    stubUsed_ += (len + 15u) & ~15u;
    FlushInstructionCache(GetCurrentProcess(), s, len);
    return s;
}

bool CpuProfiler::patchDirectCall(uint8_t* callSite, uint8_t* expectedTarget, int scopeId, const char* label, bool allowChained) {
    if (!isReadableRange(callSite, 5)) {
        logLine("skip direct %s: unreadable site %p", label, callSite);
        return false;
    }
    if (callSite[0] != 0xE8) {
        logLine("skip direct %s @ %p: opcode 0x%02x != 0xE8", label, callSite, callSite[0]);
        return false;
    }
    int32_t origRel = 0;
    std::memcpy(&origRel, callSite + 1, 4);
    uint8_t* actualTarget = callSite + 5 + origRel;
    if (actualTarget != expectedTarget) {
        if (!allowChained) {
            logLine("skip direct %s @ %p: target %p != expected %p", label, callSite, actualTarget, expectedTarget);
            return false;
        }
        logLine("chain direct %s @ %p: target %p (expected %p)", label, callSite, actualTarget, expectedTarget);
    }

    uint8_t* stub = emitStub(scopeId, actualTarget);
    if (!stub) return false;

    DWORD oldProt = 0;
    if (!VirtualProtect(callSite, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
        logLine("skip direct %s @ %p: VirtualProtect failed", label, callSite);
        return false;
    }

    CodePatch cp;
    cp.addr = callSite;
    std::memcpy(cp.orig, callSite, 5);
    codePatches_.push_back(cp);

    int32_t newRel = static_cast<int32_t>(stub - (callSite + 5));
    callSite[0] = 0xE8;
    std::memcpy(callSite + 1, &newRel, 4);

    VirtualProtect(callSite, 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), callSite, 5);
    installedHooks_++;
    return true;
}

bool CpuProfiler::patchVtableSlot(void* objPtr, int slotIndex, void* expectedFnOrNull, int scopeId, const char* label) {
    if (!objPtr || !isReadableRange(objPtr, sizeof(void*))) return false;
    void** vtable = *reinterpret_cast<void***>(objPtr);
    if (!vtable || !isReadableRange(vtable + slotIndex, sizeof(void*))) return false;
    void* origFn = vtable[slotIndex];
    if (!origFn) return false;
    if (expectedFnOrNull && origFn != expectedFnOrNull) {
        logLine("skip vtable %s slot %d: fn %p != expected %p", label, slotIndex, origFn, expectedFnOrNull);
        return false;
    }

    // Guard against double-patching the exact same vtable slot
    void** slotAddr = &vtable[slotIndex];
    for (const auto& vp : vtablePatches_) {
        if (vp.slotAddr == slotAddr) return true;
    }

    uint8_t* stub = emitStub(scopeId, origFn);
    if (!stub) return false;

    DWORD oldProt = 0;
    if (!VirtualProtect(slotAddr, sizeof(void*), PAGE_READWRITE, &oldProt)) {
        logLine("skip vtable %s slot %d: VirtualProtect failed", label, slotIndex);
        return false;
    }

    VtablePatch vp;
    vp.slotAddr = slotAddr;
    vp.origFn = origFn;
    vtablePatches_.push_back(vp);

    *slotAddr = stub;
    VirtualProtect(slotAddr, sizeof(void*), oldProt, &oldProt);
    installedHooks_++;
    return true;
}

void CpuProfiler::ensureHooksInstalled() {
    if (!enabled_) return;
    g_mainThreadId = GetCurrentThreadId();

    uint8_t* exeBase = reinterpret_cast<uint8_t*>(GetModuleHandleA(nullptr));
    uint8_t* rendBase = reinterpret_cast<uint8_t*>(GetModuleHandleA("RendDX9.dll"));
    if (!exeBase) return;

    // Direct E8 call sites (installed once)
    if (!coreInstalled_) {
        coreInstalled_ = true;

        // PRBF2.exe (base 0x00400000) direct call sites verified against PRBF2.exe + OpenBF2
        namespace E = proffsets::exe;
        namespace R = proffsets::renddx9;
        auto exeCall = [&](uintptr_t siteRva, uintptr_t targetRva, int scope, const char* name) {
            patchDirectCall(exeBase + siteRva, exeBase + targetRva, scope, name);
        };
        exeCall(E::kCallSite_DemoUpdateTicks,   E::kFn_DemoUpdateTicks,   kCpuDemoUpdateTicks,   "Demo::updateTicks");
        exeCall(E::kCallSite_UpdateInput,       E::kFn_UpdateInput,       kCpuUpdateInput,       "BF2Engine::updateInput");
        exeCall(E::kCallSite_FrameInterpUpdate, E::kFn_FrameInterpUpdate, kCpuFrameInterpUpdate, "FrameInterp::update");
        exeCall(E::kCallSite_PythonUpdate,      E::kFn_PythonUpdate,      kCpuPythonUpdate,      "PythonHost::update");
        exeCall(E::kCallSite_RagDollUpdate,     E::kFn_RagDollUpdate,     kCpuRagDoll,           "RagDoll::update");
        exeCall(E::kCallSite_FrameInterpApply,  E::kFn_FrameInterpApply,  kCpuFrameInterpApply,  "FrameInterp::interpolate");
        exeCall(E::kCallSite_DemoVisualUpdate,  E::kFn_DemoVisualUpdate,  kCpuDemoVisualUpdate,  "Demo::visualUpdate");
        exeCall(E::kCallSite_FrameInterpPost,   E::kFn_FrameInterpPost,   kCpuFrameInterpPost,   "FrameInterp::postRender");
        exeCall(E::kCallSite_BF2ConsoleUpdate,  E::kFn_BF2ConsoleUpdate,  kCpuBF2ConsoleUpdate,  "BF2Console::update");
        exeCall(E::kCallSite_DemoEndMainLoop,   E::kFn_DemoEndMainLoop,   kCpuDemoEndMainLoop,   "Demo::endMainLoop");
        exeCall(E::kCallSite_GameReceive,       E::kFn_GameReceive,       kCpuGameReceive,       "GameClient::receive");
        exeCall(E::kCallSite_GameStepWorld,     E::kFn_GameStepWorld,     kCpuGameStepWorld,     "GameClient::stepWorld");
        exeCall(E::kCallSite_GameTransmit,      E::kFn_GameTransmit,      kCpuGameTransmit,      "GameClient::transmit");
        exeCall(E::kCallSite_TriggerMgr,        E::kFn_TriggerMgr,        kCpuTriggerMgr,        "Game::updateTriggerMgr");
        exeCall(E::kCallSite_SampleInput,       E::kFn_SampleInput,       kCpuSampleInput,       "GameClient::sampleInput");
        exeCall(E::kCallSite_PredictRemote,     E::kFn_PredictRemote,     kCpuPredictRemote,     "GameClient::predictRemote");
        exeCall(E::kCallSite_WorldCollision,    E::kFn_WorldCollision,    kCpuWorldCollision,    "Game::updateWorldCollision");
        exeCall(E::kCallSite_StepLocalPred,     E::kFn_StepLocalPred,     kCpuStepLocalPred,     "GameClient::stepLocalPred");

        if (rendBase) {
            auto rendCall = [&](uintptr_t siteRva, uintptr_t targetRva, int scope, const char* name) {
                patchDirectCall(rendBase + siteRva, rendBase + targetRva, scope, name);
            };
            rendCall(R::kCallSite_HudFramePrep,      R::kFn_HudFramePrep,      kCpuHudFramePrep,      "HudMgr::framePrep");
            rendCall(R::kCallSite_EnvMapUpdate,      R::kFn_EnvMapUpdate,      kCpuEnvMapUpdate,      "EnvMapMgr::update");
            rendCall(R::kCallSite_LightPrepareFrame, R::kFn_LightPrepareFrame, kCpuLightPrepareFrame, "LightMgr::prepareFrame");
            rendCall(R::kCallSite_ClearMainRT,       R::kFn_RendererClearRT,   kCpuClearRT,           "Renderer::clearRT(main)");
            rendCall(R::kCallSite_Clear1PZ,          R::kFn_RendererClearRT,   kCpuClearRT,           "Renderer::clearRT(1p)");
            rendCall(R::kCallSite_PsmBeginFrame,     R::kFn_PsmBeginFrame,     kCpuPsmBracket,        "ParticleMgr::beginFrame");
            rendCall(R::kCallSite_WorldPassFlush,    R::kFn_WorldPassFlush,    kCpuWorldPassFlush,    "RenderQueues::flushWorld");
            rendCall(R::kCallSite_RoadQueuePass,     R::kFn_RoadQueuePass,     kCpuRoadPass,          "Road::queuePass");
            rendCall(R::kCallSite_PostProdPass,      R::kFn_PostProdPass,      kCpuPostProd,          "PostProd::pass");
            rendCall(R::kCallSite_PostProdFinish,    R::kFn_PostProdFinish,    kCpuPostProd,          "PostProd::finish");
            rendCall(R::kCallSite_HudRender,         R::kFn_HudRender,         kCpuHudRender,         "HudMgr::overlayTex");
            rendCall(R::kCallSite_PsmEndFrame,       R::kFn_PsmEndFrame,       kCpuPsmBracket,        "ParticleMgr::endFrame");
            rendCall(R::kCallSite_QueryIssueEnd,     R::kFn_QueryIssueEnd,     kCpuGpuFenceWait,      "Renderer::gpuFenceIssue");
            rendCall(R::kCallSite_QueryWaitDone,     R::kFn_QueryWaitDone,     kCpuGpuFenceWait,      "Renderer::gpuFenceWait");
            patchDirectCall(rendBase + R::kCallSite_GeomStreamTick, rendBase + R::kFn_GeomStreamTick, kCpuGeomStreamTick, "Renderer::geomStreamTick", true);
        }
        logLine("core direct hooks installed: %d", installedHooks_);
    }

    // Singleton vtable slot hooks (checked lazily once singletons exist)
    auto readPtr = [](uint8_t* base, uintptr_t rva) -> void* {
        uint8_t* addr = base + rva;
        if (!isReadableRange(addr, sizeof(void*))) return nullptr;
        return *reinterpret_cast<void**>(addr);
    };

    auto tryVhook = [&](int id, void* obj, int slot, void* expectedFn, int scope, const char* name) {
        if (hookDone_[id] || !obj) return;
        if (patchVtableSlot(obj, slot, expectedFn, scope, name)) {
            hookDone_[id] = true;
        }
    };

    // PRBF2.exe singletons
    namespace E = proffsets::exe;
    namespace R = proffsets::renddx9;

    void* gameObj = readPtr(exeBase, E::kGlobal_GameClient);
    tryVhook(0, gameObj, E::kSlot_GameClient_Update, exeBase + E::kFn_GameClientUpdate, kCpuGameUpdate, "GameClient::update");

    void* eventMgr = readPtr(exeBase, E::kGlobal_EventManager);
    tryVhook(1, eventMgr, E::kSlot_EventMgr_Process, nullptr, kCpuEventMgr, "EventMgr::processEvents");

    void* frameEventMgr = readPtr(exeBase, E::kGlobal_FrameEventManager);
    tryVhook(2, frameEventMgr, E::kSlot_FrameEventMgr_Process, nullptr, kCpuFrameEventMgr, "FrameEventMgr::process");

    void* gameLogic = readPtr(exeBase, E::kGlobal_GameLogic);
    tryVhook(3, gameLogic, E::kSlot_GameLogic_Update, nullptr, kCpuGameLogic, "GameLogic::update");

    void* objMgr = readPtr(exeBase, E::kGlobal_ObjectManager);
    if (g_simDiagEnabled && !g_simDiagHooked && objMgr && isReadableRange(objMgr, sizeof(void*))) {
        g_simExeBase = reinterpret_cast<uintptr_t>(exeBase);
        void** vt = *reinterpret_cast<void***>(objMgr);
        if (vt && isReadableRange(vt + E::kSlot_ObjectMgr_UpdateObjects, sizeof(void*))) {
            void** slotAddr = &vt[E::kSlot_ObjectMgr_UpdateObjects];
            g_origUpdateObjects = reinterpret_cast<FnUpdateObjects>(*slotAddr);
            DWORD oldProt = 0;
            if (VirtualProtect(slotAddr, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                VtablePatch vp{slotAddr, *slotAddr};
                vtablePatches_.push_back(vp);
                *slotAddr = reinterpret_cast<void*>(&hookSimDiagUpdateObjects);
                VirtualProtect(slotAddr, sizeof(void*), oldProt, &oldProt);
                g_simDiagHooked = true;
                logLine("sim_diag installed on ObjectMgr::updateObjects (orig=%p)", reinterpret_cast<void*>(g_origUpdateObjects));
            }
        }
    }
    tryVhook(4, objMgr, E::kSlot_ObjectMgr_UpdateObjects, nullptr, kCpuObjectUpdate,      "ObjectMgr::updateObjects");
    tryVhook(5, objMgr, E::kSlot_ObjectMgr_FrameUpdates,  nullptr, kCpuObjectFrameUpdate, "ObjectMgr::frameUpdates");
    tryVhook(6, objMgr, E::kSlot_ObjectMgr_UpdateGrid,    nullptr, kCpuObjectGrid,        "ObjectMgr::updateGrid");

    void* physNodeMgr = readPtr(exeBase, E::kGlobal_PhysicsNodeManager);
    tryVhook(7, physNodeMgr, E::kSlot_PhysicsNodeMgr_Update, nullptr, kCpuPhysicsNode, "PhysicsNodeMgr::update");

    void* bfSound = readPtr(exeBase, E::kGlobal_BF2Sound);
    tryVhook(8, bfSound, E::kSlot_BF2Sound_UpdateDemo, nullptr, kCpuSoundUpdate, "BF2Sound::update(demo)");
    tryVhook(9, bfSound, E::kSlot_BF2Sound_UpdateLive, nullptr, kCpuSoundUpdate, "BF2Sound::update(live)");

    void* hudInfo = readPtr(exeBase, E::kGlobal_HudInfoLayer);
    tryVhook(23, hudInfo, E::kSlot_HudInfoLayer_Update, nullptr, kCpuHudInfoUpdate, "HudInfoLayer::update");

    void* hudMgr = readPtr(exeBase, E::kGlobal_HudManager);
    tryVhook(24, hudMgr, E::kSlot_HudMgr_Paint,        nullptr, kCpuHudRender,       "HudMgr::paint");
    tryVhook(25, hudMgr, E::kSlot_HudMgr_ExecCommands, nullptr, kCpuHudExecCommands, "HudMgr::execCommands");

    // Hook Player::handleFrameUpdate via first player in PlayerManager::getPlayers()
    if (!hookDone_[26]) {
        void* pm = readPtr(exeBase, E::kGlobal_PlayerManager);
        if (pm && isReadableRange(pm, sizeof(void*))) {
            using FnGetPlayers = void* (__attribute__((thiscall)) *)(void*);
            void** pmVt = *reinterpret_cast<void***>(pm);
            if (pmVt && isReadableRange(pmVt + 0x40 / 4, sizeof(void*))) {
                void* listPtr = reinterpret_cast<FnGetPlayers>(pmVt[0x40 / 4])(pm);
                // VC7.1 std::list: +0x04 = _Myhead sentinel; sentinel->next = [head+0x00]; node->val = [node+0x08]
                if (listPtr && isReadableRange(listPtr, 8)) {
                    void* head = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(listPtr) + 4);
                    if (head && isReadableRange(head, 12)) {
                        void* firstNode = *reinterpret_cast<void**>(head);
                        if (firstNode && firstNode != head && isReadableRange(firstNode, 12)) {
                            void* firstPlayer = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(firstNode) + 8);
                            tryVhook(26, firstPlayer, E::kSlot_Player_FrameUpdate, nullptr, kCpuPlayersFrameUpdate, "Players::frameUpdate");
                        }
                    }
                }
            }
        }
    }

    // RendDX9.dll singletons
    if (rendBase) {
        void* renderer = readPtr(rendBase, R::kGlobal_Renderer);
        tryVhook(27, renderer, R::kSlot_Renderer_RenderFrame, rendBase + R::kFn_Renderer_Render, kCpuRendererRenderFrame, "Renderer::renderFrame");
        if (renderer && isReadableRange(reinterpret_cast<uint8_t*>(renderer) + R::kRenderer_ObjectDrawerOff, sizeof(void*))) {
            void* objDrawer = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(renderer) + R::kRenderer_ObjectDrawerOff);
            tryVhook(10, objDrawer, R::kSlot_ObjectDrawer_Draw,          nullptr, kCpuObjDrawerCull,    "ObjectDrawer::cullPrep(4)");
            tryVhook(11, objDrawer, R::kSlot_ObjectDrawer_UpdateVisible, nullptr, kCpuObjDrawerCull,    "ObjectDrawer::cullPrep(5)");
            tryVhook(12, objDrawer, R::kSlot_ObjectDrawer_Enqueue,       nullptr, kCpuObjDrawerEnqueue, "ObjectDrawer::enqueue(6)");
        }

        void* renderQueues = readPtr(rendBase, R::kGlobal_RenderQueues);
        if (renderQueues && isReadableRange(reinterpret_cast<uint8_t*>(renderQueues) + 0x08, sizeof(void*))) {
            void* transpQueue = *reinterpret_cast<void**>(reinterpret_cast<uint8_t*>(renderQueues) + 0x08);
            tryVhook(28, transpQueue, R::kSlot_RenderQueue_Flush, rendBase + R::kFn_RenderQueue_Flush, kCpuTranspPassFlush, "RenderQueues::flushTransp");
            tryVhook(34, transpQueue, R::kSlot_RenderQueue_FlushWithArg, rendBase + R::kFn_RenderQueue_FlushWithArg, kCpuQueueFlushWithArg, "RenderQueues::flushWithArg");
        }

        void* undergrowth = readPtr(rendBase, R::kGlobal_Undergrowth);
        tryVhook(13, undergrowth, R::kSlot_Undergrowth_Update, nullptr, kCpuUndergrowthUpdate, "Undergrowth::update");
        tryVhook(14, undergrowth, R::kSlot_Undergrowth_Render, nullptr, kCpuUndergrowthRender, "Undergrowth::render");

        void* lightMgr = readPtr(rendBase, R::kGlobal_LightManager);
        tryVhook(15, lightMgr, R::kSlot_LightMgr_Update,     nullptr, kCpuLightMgrUpdate, "LightMgr::update");
        tryVhook(16, lightMgr, R::kSlot_LightMgr_ShadowMaps, nullptr, kCpuShadowMaps,     "LightMgr::shadowMaps");

        void* particleMgr = readPtr(rendBase, R::kGlobal_ParticleManager);
        tryVhook(17, particleMgr, R::kSlot_ParticleMgr_Update, nullptr, kCpuParticleUpdate, "ParticleMgr::update");
        tryVhook(18, particleMgr, R::kSlot_ParticleMgr_Draw,   nullptr, kCpuParticleDraw,   "ParticleMgr::draw");

        void* decalMgr = readPtr(rendBase, R::kGlobal_DecalManager);
        tryVhook(19, decalMgr, R::kSlot_DecalMgr_Update, nullptr, kCpuDecalUpdate, "DecalMgr::update");
        if (decalMgr) {
            tryVhook(29, reinterpret_cast<uint8_t*>(decalMgr) + 0x04, R::kSlot_RenderPath_Notify, nullptr, kCpuDecalRender, "DecalMgr::render");
        }

        void* skyDome = readPtr(rendBase, R::kGlobal_SkyDome);
        if (skyDome) {
            tryVhook(30, skyDome, R::kSlot_SkyDome_Update, nullptr, kCpuSkyDomeUpdate, "SkyDome::update");
            tryVhook(31, reinterpret_cast<uint8_t*>(skyDome) + 0x04, R::kSlot_RenderPath_Notify, nullptr, kCpuSkyDomeRender, "SkyDome::render(0)");
            tryVhook(32, skyDome, R::kSlot_SkyDome_Pass, nullptr, kCpuSkyDomeRender, "SkyDome::render(pass)");
        }

        void* roadCompiled = readPtr(rendBase, R::kGlobal_RoadCompiled);
        if (roadCompiled) {
            tryVhook(33, reinterpret_cast<uint8_t*>(roadCompiled) + 0x24, R::kSlot_RenderPath_Notify, nullptr, kCpuRoadListener, "Road::renderListener");
        }

        void* terrain = readPtr(rendBase, R::kGlobal_Terrain);
        tryVhook(20, terrain, R::kSlot_Terrain_WorldBegin, nullptr, kCpuTerrainBegin, "Terrain::worldBegin");
        tryVhook(21, terrain, R::kSlot_Terrain_WorldEnd,   nullptr, kCpuTerrainEnd,   "Terrain::worldEnd");

        void* overGrowth = readPtr(rendBase, R::kGlobal_OverGrowth);
        tryVhook(22, overGrowth, R::kSlot_OverGrowth_Render, nullptr, kCpuOverGrowthRender, "OverGrowth::render");
    }
}

void CpuProfiler::uninstallAllHooks() {
    g_samplingActive = false;
    for (auto it = vtablePatches_.rbegin(); it != vtablePatches_.rend(); ++it) {
        DWORD oldProt = 0;
        if (VirtualProtect(it->slotAddr, sizeof(void*), PAGE_READWRITE, &oldProt)) {
            *(it->slotAddr) = it->origFn;
            VirtualProtect(it->slotAddr, sizeof(void*), oldProt, &oldProt);
        }
    }
    vtablePatches_.clear();

    for (auto it = codePatches_.rbegin(); it != codePatches_.rend(); ++it) {
        DWORD oldProt = 0;
        if (VirtualProtect(it->addr, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
            std::memcpy(it->addr, it->orig, 5);
            VirtualProtect(it->addr, 5, oldProt, &oldProt);
            FlushInstructionCache(GetCurrentProcess(), it->addr, 5);
        }
    }
    codePatches_.clear();
    installedHooks_ = 0;
    coreInstalled_ = false;
    g_simDiagHooked = false;
    std::memset(hookDone_, 0, sizeof(hookDone_));
}

void CpuProfiler::setSamplingActive(bool active) {
    g_samplingActive = enabled_ && active;
}

void CpuProfiler::resetRecorded() {
    std::memset(g_curSelfTicks, 0, sizeof(g_curSelfTicks));
    std::memset(g_curInclTicks, 0, sizeof(g_curInclTicks));
    std::memset(g_curCalls, 0, sizeof(g_curCalls));
    std::memset(g_recSelfTicks, 0, sizeof(g_recSelfTicks));
    std::memset(g_recInclTicks, 0, sizeof(g_recInclTicks));
    std::memset(g_recMaxSelfTicks, 0, sizeof(g_recMaxSelfTicks));
    std::memset(g_recMaxInclTicks, 0, sizeof(g_recMaxInclTicks));
    std::memset(g_recCalls, 0, sizeof(g_recCalls));
    g_simBucketCount = 0;
    g_simStats = SimDiagStats{};
    g_simRecFrameIdx = 0;
    g_simSpikeLogs = 0;
}

void CpuProfiler::onFrameEnd(bool recordThisFrame) {
    if (!enabled_) return;
    if (recordThisFrame) {
        int64_t frameSumTicks = 0;
        for (int i = 0; i < kCpuScopeCount; ++i) {
            g_recSelfTicks[i] += g_curSelfTicks[i];
            g_recInclTicks[i] += g_curInclTicks[i];
            if (g_curSelfTicks[i] > g_recMaxSelfTicks[i]) g_recMaxSelfTicks[i] = g_curSelfTicks[i];
            if (g_curInclTicks[i] > g_recMaxInclTicks[i]) g_recMaxInclTicks[i] = g_curInclTicks[i];
            g_recCalls[i] += g_curCalls[i];
            frameSumTicks += g_curSelfTicks[i];
        }
        if (g_simDiagEnabled) {
            const double ticksToMs = 1000.0 / static_cast<double>(g_qpcFreq);
            const double frameSumMs = static_cast<double>(frameSumTicks) * ticksToMs;
            if ((frameSumMs >= 9.0 && g_simSpikeLogs < 40) || g_simRecFrameIdx == 24 || g_simRecFrameIdx == 32 || g_simRecFrameIdx == 856) {
                int order[kCpuScopeCount];
                for (int i = 0; i < kCpuScopeCount; ++i) order[i] = i;
                std::sort(order, order + kCpuScopeCount, [](int a, int b) {
                    return g_curSelfTicks[a] > g_curSelfTicks[b];
                });
                char line[512];
                int off = std::snprintf(line, sizeof(line), "spike idx=%u sum=%.2fms simCalls=%llu :",
                                        g_simRecFrameIdx, frameSumMs,
                                        static_cast<unsigned long long>(g_curCalls[kCpuGameUpdate]));
                for (int k = 0; k < 6 && off < 460; ++k) {
                    int s = order[k];
                    double ms = static_cast<double>(g_curSelfTicks[s]) * ticksToMs;
                    if (ms < 0.15) break;
                    off += std::snprintf(line + off, sizeof(line) - off, " %s=%.2f", kScopeMeta[s].name, ms);
                }
                logLine("%s", line);
                g_simSpikeLogs++;
            }
            g_simRecFrameIdx++;
        }
    }
    std::memset(g_curSelfTicks, 0, sizeof(g_curSelfTicks));
    std::memset(g_curInclTicks, 0, sizeof(g_curInclTicks));
    std::memset(g_curCalls, 0, sizeof(g_curCalls));
}

void CpuProfiler::enterDirect(int scopeId) {
    CpuProf_Enter(static_cast<uint32_t>(scopeId), 0);
}

void CpuProfiler::exitDirect() {
    (void)CpuProf_Exit();
}

std::vector<CpuScopeReport> CpuProfiler::buildReport(int recordedFrames) const {
    std::vector<CpuScopeReport> out;
    if (!enabled_ || recordedFrames <= 0) return out;

    const double ticksToMs = 1000.0 / static_cast<double>(g_qpcFreq);
    const double invFrames = 1.0 / static_cast<double>(recordedFrames);

    out.reserve(kCpuScopeCount);
    for (int i = 0; i < kCpuScopeCount; ++i) {
        if (g_recCalls[i] == 0 && g_recSelfTicks[i] == 0 && g_recInclTicks[i] == 0) continue;
        CpuScopeReport r;
        r.name = kScopeMeta[i].name;
        r.category = kScopeMeta[i].category;
        double totalSelfMs = static_cast<double>(g_recSelfTicks[i]) * ticksToMs;
        double totalInclMs = static_cast<double>(g_recInclTicks[i]) * ticksToMs;
        r.avgSelfMs = totalSelfMs * invFrames;
        r.avgInclMs = totalInclMs * invFrames;
        r.maxFrameSelfMs = static_cast<double>(g_recMaxSelfTicks[i]) * ticksToMs;
        r.maxFrameInclMs = static_cast<double>(g_recMaxInclTicks[i]) * ticksToMs;
        r.totalCalls = g_recCalls[i];
        r.callsPerFrame = static_cast<double>(g_recCalls[i]) * invFrames;
        r.avgMsPerCall = (g_recCalls[i] > 0) ? (totalInclMs / static_cast<double>(g_recCalls[i])) : 0.0;
        out.push_back(r);
    }

    std::sort(out.begin(), out.end(), [](const CpuScopeReport& a, const CpuScopeReport& b) {
        return a.avgSelfMs > b.avgSelfMs;
    });

    if (g_simDiagEnabled && g_simStats.totalTicks > 0) {
        const double invT = 1.0 / static_cast<double>(g_simStats.totalTicks);
        const double totalMs = static_cast<double>(g_simStats.qpcTotal) * ticksToMs;
        const double tscToMs = (g_simStats.tscTotal > 0) ? (totalMs / static_cast<double>(g_simStats.tscTotal)) : 0.0;
        const double normAvg = g_simStats.normalTicks ? (static_cast<double>(g_simStats.qpcNormalSum) * ticksToMs / g_simStats.normalTicks) : 0.0;
        const double normMax = static_cast<double>(g_simStats.qpcNormalMax) * ticksToMs;
        const double swpAvg  = g_simStats.sweepTicks ? (static_cast<double>(g_simStats.qpcSweepSum) * ticksToMs / g_simStats.sweepTicks) : 0.0;
        const double swpMax  = static_cast<double>(g_simStats.qpcSweepMax) * ticksToMs;

        logLine("=== SIM_DIAG ObjectManager::updateObjects (ticks=%llu: normal=%llu sweep2Hz=%llu) ===",
                static_cast<unsigned long long>(g_simStats.totalTicks),
                static_cast<unsigned long long>(g_simStats.normalTicks),
                static_cast<unsigned long long>(g_simStats.sweepTicks));
        logLine("  normal tick: avg=%.3fms max=%.3fms | 2Hz sweep tick: avg=%.3fms max=%.3fms | cullRadius=%.1fm",
                normAvg, normMax, swpAvg, swpMax, g_simStats.lastRadius);
        logLine("  avg/tick: mapSize=%.1f skipFlag1=%.1f skipFreq=%.1f skipDist=%.1f | callNear=%.1f callExemptFar=%.1f callSweepFar=%.1f",
                g_simStats.sumMapSize * invT, g_simStats.sumSkipFlag1 * invT,
                g_simStats.sumSkipFreq * invT, g_simStats.sumSkipDist * invT,
                g_simStats.sumCallNear * invT, g_simStats.sumCallExemptFar * invT,
                g_simStats.sumCallSweepFar * invT);
        logLine("  phases/tick: loopTotal=%.3fms (handleUpdate=%.3fms walk+filter=%.3fms) removeDef=%.3fms destroy=%.3fms checkMsg=%.3fms",
                g_simStats.tscLoopTotal * tscToMs * invT,
                g_simStats.tscHandleUpdateTotal * tscToMs * invT,
                (g_simStats.tscLoopTotal - g_simStats.tscHandleUpdateTotal) * tscToMs * invT,
                g_simStats.tscRemoveDef * tscToMs * invT,
                g_simStats.tscDestroy * tscToMs * invT,
                g_simStats.tscCheckMsg * tscToMs * invT);
        logLine("  physics lists/tick: respMesh=%.1f respPoint=%.1f respRotPt=%.1f respSoldier=%.1f respChild=%.1f physNodes=%.1f",
                g_simStats.sumRespMesh * invT, g_simStats.sumRespPoint * invT,
                g_simStats.sumRespRotPt * invT, g_simStats.sumRespSoldier * invT,
                g_simStats.sumRespChild * invT, g_simStats.sumPhysNodes * invT);

        std::vector<int> idx(g_simBucketCount);
        for (int i = 0; i < g_simBucketCount; ++i) idx[i] = i;
        std::sort(idx.begin(), idx.end(), [](int a, int b) {
            uint64_t ta = g_simBuckets[a].tscNear + g_simBuckets[a].tscExemptFar + g_simBuckets[a].tscSweepFar;
            uint64_t tb = g_simBuckets[b].tscNear + g_simBuckets[b].tscExemptFar + g_simBuckets[b].tscSweepFar;
            return ta > tb;
        });
        logLine("  top handleUpdate buckets (ms/tick):");
        for (int k = 0; k < std::min(g_simBucketCount, 25); ++k) {
            const auto& b = g_simBuckets[idx[k]];
            double tot = (b.tscNear + b.tscExemptFar + b.tscSweepFar) * tscToMs * invT;
            if (tot < 0.002) break;
            logLine("    vt=0x%08X cid=%5u tot=%.3fms [near=%.3f(%5.1f) exFar=%.3f(%5.1f) swpFar=%.3f(%5.1f)] sample=%s",
                    b.vtbl, b.classId, tot,
                    b.tscNear * tscToMs * invT, b.callsNear * invT,
                    b.tscExemptFar * tscToMs * invT, b.callsExemptFar * invT,
                    b.tscSweepFar * tscToMs * invT, b.callsSweepFar * invT,
                    b.sampleName[0] ? b.sampleName : "?");
        }
    }

    return out;
}

} // namespace prbench
