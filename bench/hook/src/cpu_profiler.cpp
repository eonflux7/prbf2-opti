#include "cpu_profiler.h"
#include "pr_offsets.h"

#include <windows.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>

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
    g_mainThreadId = GetCurrentThreadId();
    resetRecorded();
    if (enabled_) {
        logLine("cpu_profiler enabled (mainTid=%lu)", static_cast<unsigned long>(g_mainThreadId));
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

bool CpuProfiler::patchDirectCall(uint8_t* callSite, uint8_t* expectedTarget, int scopeId, const char* label) {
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
        logLine("skip direct %s @ %p: target %p != expected %p", label, callSite, actualTarget, expectedTarget);
        return false;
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
            rendCall(R::kCallSite_GeomStreamTick,    R::kFn_GeomStreamTick,    kCpuGeomStreamTick,    "Renderer::geomStreamTick");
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
}

void CpuProfiler::onFrameEnd(bool recordThisFrame) {
    if (!enabled_) return;
    if (recordThisFrame) {
        for (int i = 0; i < kCpuScopeCount; ++i) {
            g_recSelfTicks[i] += g_curSelfTicks[i];
            g_recInclTicks[i] += g_curInclTicks[i];
            if (g_curSelfTicks[i] > g_recMaxSelfTicks[i]) g_recMaxSelfTicks[i] = g_curSelfTicks[i];
            if (g_curInclTicks[i] > g_recMaxInclTicks[i]) g_recMaxInclTicks[i] = g_curInclTicks[i];
            g_recCalls[i] += g_curCalls[i];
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
    return out;
}

} // namespace prbench
