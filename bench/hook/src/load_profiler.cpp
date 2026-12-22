#include "load_profiler.h"

#include <windows.h>
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace prbench {

namespace {

struct LoadScopeMeta {
    const char* name;
    bool logMilestone; // Log chronological entry/exit for top-level load phases
};

static const LoadScopeMeta kMeta[kLoadScopeCount] = {
    {"Ra::raLoadAllShaders(init)",    true},
    {"Ra::raLoadAllShaders(reload)",  true},
    {"TextureMgr::sweep",             true},
    {"HudManager::init",              true},
    {"BF2Setup::initNetwork",         true},
    {"MusicPlayer::ctor",             true},
    {"OldConsole::runFullAccess",     true},
    {"PbServerInitialize",            true},
    {"trimOtherProcessesAndCache",    false},
    {"BF2Engine::playDemo",           true},
    {"Demo::playDemo",                true},
    {"GameClient::load",              true},
    {"GameLogic::load",               true},
    {"GameLogic::beginLoadStats",     true},
    {"GameLogic::loadAllConFiles",    true},
    {"GameLogic::loadInitFile",       true},
    {"GameLogic::loadVoiceMessages",  true},
    {"GameLogic::convertDynamicObjs", true},
    {"ObjTmplMgr::preCacheObjects",   true},
    {"GameLogic::preCacheSpawned",    true},
    {"GameLogic::setCreatedOnLoad",   true},
    {"GameLogic::loadUpdateComps",    true},
    {"FileManager::open",             false},
    {"FileManager::fileExists",       false},
    {"FileManager::readFile",         false},
    {"FileManager::findFiles",        false},
    {"FileManager::mountArchive",     true},
    {"OldConsole::run",               false},
    {"D3D9::CreateVertexShader",      false},
    {"D3D9::CreatePixelShader",       false},
    {"D3D9::CreateTexture",           false},
    {"D3D9::CreateVertexBuffer",      false},
    {"D3D9::CreateIndexBuffer",       false},
    {"ResourceMgr::postLoadLevel",    true},
    {"TextureMgr::sweep(postLoad)",   true},
    {"BfSound::handleEvent",          true},
};

struct StackFrame {
    uint32_t origRet;
    int32_t scopeId;
    int64_t startQpc;
    int64_t childTicks;
};

constexpr int kMaxDepth = 512;

struct DirectPatch {
    uint8_t* callSite = nullptr;
    int32_t origRel32 = 0;
};

struct VtablePatch {
    void** slot = nullptr;
    void* origFn = nullptr;
};

bool g_enabled = false;
volatile bool g_active = false;
bool g_hooksInstalled = false;
DWORD g_mainTid = 0;
int64_t g_qpcFreq = 1;
int64_t g_d3dCreateQpc = 0;
int64_t g_createDevQpc = 0;
double g_preD3dMs = -1.0;
std::string g_logPath;

uint8_t* g_stubPage = nullptr;
size_t g_stubUsed = 0;
std::vector<DirectPatch> g_directPatches;
std::vector<VtablePatch> g_vtablePatches;

StackFrame g_stack[kMaxDepth];
int g_depth = 0;

struct AuxStack {
    DWORD tid = 0;
    int depth = 0;
    uint32_t rets[64];
};
constexpr int kMaxAux = 32;
AuxStack g_aux[kMaxAux]{};
CRITICAL_SECTION g_auxCs;
bool g_auxCsInit = false;

int64_t g_selfTicks[kLoadScopeCount] = {};
int64_t g_inclTicks[kLoadScopeCount] = {};
uint64_t g_calls[kLoadScopeCount] = {};
int32_t g_activeDepth[kLoadScopeCount] = {};

inline int64_t readQpc() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline double ticksToMs(int64_t t) {
    return static_cast<double>(t) * 1000.0 / static_cast<double>(g_qpcFreq);
}

void logLine(const char* fmt, ...) {
    if (g_logPath.empty()) return;
    std::FILE* fp = std::fopen(g_logPath.c_str(), "ab");
    if (!fp) return;
    std::fprintf(fp, "[prbench][load] ");
    va_list ap;
    va_start(ap, fmt);
    std::vfprintf(fp, fmt, ap);
    va_end(ap);
    std::fprintf(fp, "\n");
    std::fclose(fp);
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

extern "C" void __stdcall LoadProf_Enter(uint32_t scopeId, uint32_t origRet) {
    DWORD tid = GetCurrentThreadId();
    if (tid != g_mainTid) {
        EnterCriticalSection(&g_auxCs);
        AuxStack* st = nullptr;
        for (int i = 0; i < kMaxAux; ++i) {
            if (g_aux[i].tid == tid) { st = &g_aux[i]; break; }
        }
        if (!st) {
            for (int i = 0; i < kMaxAux; ++i) {
                if (g_aux[i].tid == 0) {
                    g_aux[i].tid = tid;
                    g_aux[i].depth = 0;
                    st = &g_aux[i];
                    break;
                }
            }
        }
        if (st && st->depth < 64) st->rets[st->depth++] = origRet;
        LeaveCriticalSection(&g_auxCs);
        return;
    }
    if (g_depth >= kMaxDepth) return;
    if (!g_active || scopeId >= static_cast<uint32_t>(kLoadScopeCount)) {
        g_stack[g_depth++] = StackFrame{origRet, -1, 0, 0};
        return;
    }
    int64_t t0 = readQpc();
    g_stack[g_depth++] = StackFrame{origRet, static_cast<int32_t>(scopeId), t0, 0};
    g_activeDepth[scopeId]++;
}

extern "C" uint32_t __stdcall LoadProf_Exit() {
    DWORD tid = GetCurrentThreadId();
    if (tid != g_mainTid) {
        EnterCriticalSection(&g_auxCs);
        uint32_t ret = 0;
        for (int i = 0; i < kMaxAux; ++i) {
            if (g_aux[i].tid == tid) {
                if (g_aux[i].depth > 0) ret = g_aux[i].rets[--g_aux[i].depth];
                if (g_aux[i].depth == 0) g_aux[i].tid = 0;
                break;
            }
        }
        LeaveCriticalSection(&g_auxCs);
        return ret;
    }
    if (g_depth <= 0) return 0;
    StackFrame f = g_stack[--g_depth];
    if (f.scopeId >= 0 && f.scopeId < kLoadScopeCount) {
        int64_t t1 = readQpc();
        int64_t elapsed = (t1 >= f.startQpc) ? (t1 - f.startQpc) : 0;
        int64_t self = (elapsed >= f.childTicks) ? (elapsed - f.childTicks) : 0;
        if (g_depth > 0 && g_stack[g_depth - 1].scopeId >= 0) {
            g_stack[g_depth - 1].childTicks += elapsed;
        }
        g_activeDepth[f.scopeId]--;
        g_selfTicks[f.scopeId] += self;
        if (g_activeDepth[f.scopeId] <= 0) {
            g_activeDepth[f.scopeId] = 0;
            g_inclTicks[f.scopeId] += elapsed;
        }
        g_calls[f.scopeId]++;
        double durMs = ticksToMs(elapsed);
        if ((kMeta[f.scopeId].logMilestone && durMs >= 5.0) ||
            (f.scopeId == kLoadConsoleRun && durMs >= 250.0)) {
            logLine("phase %-28s t_start=%7.1fms  t_end=%7.1fms  dur=%8.1fms  self=%8.1fms",
                kMeta[f.scopeId].name,
                ticksToMs(f.startQpc - g_d3dCreateQpc),
                ticksToMs(t1 - g_d3dCreateQpc),
                durMs,
                ticksToMs(self));
        }
    }
    return f.origRet;
}

uint8_t* emitStub(int scopeId, void* origTarget) {
    if (!g_stubPage) {
        g_stubPage = reinterpret_cast<uint8_t*>(
            VirtualAlloc(nullptr, 8192, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        g_stubUsed = 0;
    }
    if (!g_stubPage || g_stubUsed + 48 > 8192) return nullptr;

    uint8_t* s = g_stubPage + g_stubUsed;
    uint8_t* p = s;

    auto emitRel32 = [](uint8_t*& cur, void* target) {
        uintptr_t nextIp = reinterpret_cast<uintptr_t>(cur) + 4;
        int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(target) - nextIp);
        std::memcpy(cur, &rel, 4);
        cur += 4;
    };

    *p++ = 0x58; // pop eax (origRet)
    *p++ = 0x51; // push ecx
    *p++ = 0x52; // push edx
    *p++ = 0x50; // push eax (arg2: origRet)
    *p++ = 0x68; // push imm32 (arg1: scopeId)
    uint32_t sid = static_cast<uint32_t>(scopeId);
    std::memcpy(p, &sid, 4);
    p += 4;
    *p++ = 0xE8; // call LoadProf_Enter
    emitRel32(p, reinterpret_cast<void*>(&LoadProf_Enter));
    *p++ = 0x5A; // pop edx
    *p++ = 0x59; // pop ecx
    *p++ = 0xE8; // call origTarget
    emitRel32(p, origTarget);
    *p++ = 0x50; // push eax
    *p++ = 0x52; // push edx
    *p++ = 0xE8; // call LoadProf_Exit -> EAX = origRet
    emitRel32(p, reinterpret_cast<void*>(&LoadProf_Exit));
    *p++ = 0x89; *p++ = 0xC1; // mov ecx, eax
    *p++ = 0x5A; // pop edx
    *p++ = 0x58; // pop eax
    *p++ = 0xFF; *p++ = 0xE1; // jmp ecx

    size_t len = static_cast<size_t>(p - s);
    g_stubUsed += (len + 15) & ~static_cast<size_t>(15);
    return s;
}

bool patchDirectCall(uintptr_t modBase, uintptr_t callSiteRva, uintptr_t expectedTargetRva, LoadScopeId scope) {
    uint8_t* site = reinterpret_cast<uint8_t*>(modBase + callSiteRva);
    if (!isReadableRange(site, 5) || site[0] != 0xE8) return false;
    int32_t origRel = 0;
    std::memcpy(&origRel, site + 1, 4);
    uintptr_t actualTarget = reinterpret_cast<uintptr_t>(site) + 5 + static_cast<intptr_t>(origRel);
    uintptr_t expectedTarget = modBase + expectedTargetRva;
    if (actualTarget != expectedTarget) return false;

    uint8_t* stub = emitStub(scope, reinterpret_cast<void*>(actualTarget));
    if (!stub) return false;

    DWORD oldProt = 0;
    if (!VirtualProtect(site, 5, PAGE_EXECUTE_READWRITE, &oldProt)) return false;
    int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(stub) - (reinterpret_cast<uintptr_t>(site) + 5));
    std::memcpy(site + 1, &newRel, 4);
    VirtualProtect(site, 5, oldProt, &oldProt);
    FlushInstructionCache(GetCurrentProcess(), site, 5);
    g_directPatches.push_back(DirectPatch{site, origRel});
    return true;
}

bool patchVtableSlot(void** vtable, int slotIdx, LoadScopeId scope) {
    if (!vtable || !isReadableRange(&vtable[slotIdx], sizeof(void*))) return false;
    void* orig = vtable[slotIdx];
    if (!orig) return false;
    for (const auto& vp : g_vtablePatches) {
        if (vp.slot == &vtable[slotIdx]) return false;
    }
    uint8_t* stub = emitStub(scope, orig);
    if (!stub) return false;

    DWORD oldProt = 0;
    if (!VirtualProtect(&vtable[slotIdx], sizeof(void*), PAGE_READWRITE, &oldProt)) return false;
    vtable[slotIdx] = stub;
    VirtualProtect(&vtable[slotIdx], sizeof(void*), oldProt, &oldProt);
    g_vtablePatches.push_back(VtablePatch{&vtable[slotIdx], orig});
    return true;
}

bool patchSingletonSlot(uintptr_t modBase, uintptr_t globalPtrRva, int slotIdx, LoadScopeId scope) {
    void** globalSlot = reinterpret_cast<void**>(modBase + globalPtrRva);
    if (!isReadableRange(globalSlot, sizeof(void*))) return false;
    void* obj = *globalSlot;
    if (!obj || !isReadableRange(obj, sizeof(void*))) return false;
    void** vtable = *reinterpret_cast<void***>(obj);
    return patchVtableSlot(vtable, slotIdx, scope);
}

void installLoadHooks() {
    if (g_hooksInstalled) return;
    g_hooksInstalled = true;

    uintptr_t exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    uintptr_t rendBase = reinterpret_cast<uintptr_t>(GetModuleHandleA("RendDX9.dll"));
    int count = 0;

    if (rendBase) {
        if (patchDirectCall(rendBase, 0x02D45C, 0x042F10, kLoadRaLoadAllShadersInit)) ++count;
        if (patchDirectCall(rendBase, 0x0287FC, 0x042F10, kLoadRaLoadAllShadersReload)) ++count;
        if (patchDirectCall(rendBase, 0x02D476, 0x0191A0, kLoadTextureSweep)) ++count;
        if (patchDirectCall(rendBase, 0x00E28F, 0x00DA60, kLoadResourcePostLoad)) ++count;
        if (patchDirectCall(rendBase, 0x00DAEF, 0x0191A0, kLoadTextureSweepPostLoad)) ++count;
    }

    if (exeBase) {
        // Post-initRenderer startup milestones
        if (patchSingletonSlot(exeBase, 0x610890, 0x0C / 4, kLoadHudMgrInit)) ++count;
        if (patchDirectCall(exeBase, 0x00975E, 0x046D00, kLoadInitNetwork)) ++count;
        if (patchDirectCall(exeBase, 0x009785, 0x3E1B40, kLoadMusicPlayerCtor)) ++count;
        if (patchDirectCall(exeBase, 0x00C9EB, 0x037160, kLoadPbServerInit)) ++count;
        if (patchDirectCall(exeBase, 0x0029C7, 0x006450, kLoadPlayDemo)) ++count;
        if (patchDirectCall(exeBase, 0x0064D7, 0x045310, kLoadDemoPlayDemo)) ++count;

        // trimOtherProcessesAndFileCache (BF2::init + loadCallback)
        if (patchDirectCall(exeBase, 0x001EA5, 0x001350, kLoadTrimProcesses)) ++count;
        if (patchDirectCall(exeBase, 0x0EBF0F, 0x0013E0, kLoadTrimProcesses)) ++count;

        // GameLogic::load internal direct calls
        if (patchDirectCall(exeBase, 0x0F39AF, 0x0EC030, kLoadBeginLoadStats)) ++count;
        if (patchDirectCall(exeBase, 0x0F4902, 0x0F21D0, kLoadConvertDynamic)) ++count;

        // GameClient vtable (0x8AA178 = exeBase + 0x4AA178)
        void** gcVt = reinterpret_cast<void**>(exeBase + 0x4AA178);
        if (patchVtableSlot(gcVt, 0x1C / 4, kLoadGameClientLoad)) ++count;

        // ClientGameLogic vtable (0x8AAD20 = exeBase + 0x4AAD20)
        void** cglVt = reinterpret_cast<void**>(exeBase + 0x4AAD20);
        if (patchVtableSlot(cglVt, 0x14 / 4, kLoadGameLogicLoad)) ++count;
        if (patchVtableSlot(cglVt, 0x2E4 / 4, kLoadAllConFiles)) ++count;
        if (patchVtableSlot(cglVt, 0x2E0 / 4, kLoadInitFile)) ++count;
        if (patchVtableSlot(cglVt, 0x2E8 / 4, kLoadVoiceMessages)) ++count;
        if (patchVtableSlot(cglVt, 0x2D4 / 4, kLoadPreCacheSpawned)) ++count;
        if (patchVtableSlot(cglVt, 0x2EC / 4, kLoadSetCreatedFlag)) ++count;
        if (patchVtableSlot(cglVt, 0x2DC / 4, kLoadUpdateComponents)) ++count;

        // ObjectTemplateManager (ds:0xA08F5C = exeBase + 0x608F5C), preCacheObjects = +0x74
        if (patchSingletonSlot(exeBase, 0x608F5C, 0x74 / 4, kLoadPreCacheObjects)) ++count;

        // FileManager (ds:0x9FFCA8 = exeBase + 0x5FFCA8)
        if (patchSingletonSlot(exeBase, 0x5FFCA8, 0x18 / 4, kLoadFileMgrOpen)) ++count;
        if (patchSingletonSlot(exeBase, 0x5FFCA8, 0x1C / 4, kLoadFileMgrExists)) ++count;
        if (patchSingletonSlot(exeBase, 0x5FFCA8, 0x2C / 4, kLoadFileMgrReadFile)) ++count;
        if (patchSingletonSlot(exeBase, 0x5FFCA8, 0x34 / 4, kLoadFileMgrFindFiles)) ++count;
        if (patchSingletonSlot(exeBase, 0x5FFCA8, 0x7C / 4, kLoadFileMgrMountArc)) ++count;

        // OldConsole (ds:0x978F14 = exeBase + 0x578F14), run = +0x24, runFullAccess = +0x28
        if (patchSingletonSlot(exeBase, 0x578F14, 0x24 / 4, kLoadConsoleRun)) ++count;
        if (patchSingletonSlot(exeBase, 0x578F14, 0x28 / 4, kLoadConsoleRunFull)) ++count;

        // BfSound::handleEvent (IEventListener vtable at 0x93C000 = exeBase + 0x53C000, slot 0)
        void** soundEvtVt = reinterpret_cast<void**>(exeBase + 0x53C000);
        if (patchVtableSlot(soundEvtVt, 0, kLoadBfSoundHandleEvent)) ++count;
    }

    logLine("installed %d load-profiler hooks (exe=%p rend=%p)", count,
        reinterpret_cast<void*>(exeBase), reinterpret_cast<void*>(rendBase));
}

void uninstallLoadHooks() {
    for (const auto& dp : g_directPatches) {
        DWORD oldProt = 0;
        if (VirtualProtect(dp.callSite, 5, PAGE_EXECUTE_READWRITE, &oldProt)) {
            std::memcpy(dp.callSite + 1, &dp.origRel32, 4);
            VirtualProtect(dp.callSite, 5, oldProt, &oldProt);
            FlushInstructionCache(GetCurrentProcess(), dp.callSite, 5);
        }
    }
    g_directPatches.clear();

    for (const auto& vp : g_vtablePatches) {
        DWORD oldProt = 0;
        if (VirtualProtect(vp.slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
            *vp.slot = vp.origFn;
            VirtualProtect(vp.slot, sizeof(void*), oldProt, &oldProt);
        }
    }
    g_vtablePatches.clear();
}

} // namespace

void LoadProfiler::initAtDirect3DCreate9() {
    static bool inited = false;
    if (inited) return;
    inited = true;

    const char* env = std::getenv("PRBENCH_LOAD_PROFILE");
    if (!env || std::atoi(env) == 0) return;

    g_enabled = true;
    g_active = true;
    g_mainTid = GetCurrentThreadId();
    if (!g_auxCsInit) {
        InitializeCriticalSection(&g_auxCs);
        g_auxCsInit = true;
    }

    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);
    g_qpcFreq = freq.QuadPart > 0 ? freq.QuadPart : 1;
    g_d3dCreateQpc = readQpc();

    const char* outEnv = std::getenv("PRBENCH_OUT_DIR");
    g_logPath = (outEnv && outEnv[0]) ? (std::string(outEnv) + "\\prbench_load.log") : "prbench_load.log";
    if (std::FILE* fp = std::fopen(g_logPath.c_str(), "wb")) {
        std::fprintf(fp, "[prbench][load] LoadProfiler initialized at Direct3DCreate9 (mainTid=%lu)\n",
            static_cast<unsigned long>(g_mainTid));
        std::fclose(fp);
    }

    const char* launchEnv = std::getenv("PRBENCH_LAUNCH_EPOCH_MS");
    if (launchEnv && launchEnv[0]) {
        int64_t launchMs = std::strtoll(launchEnv, nullptr, 10);
        FILETIME ft{};
        GetSystemTimeAsFileTime(&ft);
        uint64_t ticks100ns = (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
        int64_t nowEpochMs = static_cast<int64_t>((ticks100ns - 116444736000000000ULL) / 10000ULL);
        g_preD3dMs = static_cast<double>(nowEpochMs - launchMs);
        logLine("milestone Direct3DCreate9: pre_d3d9_ms=%.1fms", g_preD3dMs);
    }

    installLoadHooks();
}

void LoadProfiler::onCreateDevice() {
    if (!g_enabled) return;
    g_createDevQpc = readQpc();
    logLine("milestone CreateDevice: t=%.1fms (since Direct3DCreate9)", ticksToMs(g_createDevQpc - g_d3dCreateQpc));
}

void LoadProfiler::onFirstBeginScene() {
    if (!g_enabled) return;
    int64_t now = readQpc();
    logLine("milestone first_BeginScene: t=%.1fms", ticksToMs(now - g_d3dCreateQpc));
}

void LoadProfiler::onFrame0() {
    if (!g_enabled) return;
    int64_t now = readQpc();
    logLine("milestone frame=0_Present: t=%.1fms", ticksToMs(now - g_d3dCreateQpc));
}

void LoadProfiler::onScene3dActive() {
    if (!g_enabled || !g_active) return;
    int64_t now = readQpc();
    g_active = false;
    double totalPostD3dMs = ticksToMs(now - g_d3dCreateQpc);

    uninstallLoadHooks();

    logLine("milestone 3D_scene_active: t=%.1fms (pre_d3d9=%.1fms, total_wall=%.1fms)",
        totalPostD3dMs,
        g_preD3dMs >= 0.0 ? g_preD3dMs : 0.0,
        (g_preD3dMs >= 0.0 ? g_preD3dMs : 0.0) + totalPostD3dMs);

    logLine("=== Load-Time Breakdown (sorted by inclusive ms) ===");
    struct Row {
        int id;
        double inclMs;
        double selfMs;
        uint64_t calls;
    };
    std::vector<Row> rows;
    for (int i = 0; i < kLoadScopeCount; ++i) {
        if (g_calls[i] > 0) {
            rows.push_back(Row{i, ticksToMs(g_inclTicks[i]), ticksToMs(g_selfTicks[i]), g_calls[i]});
        }
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        return a.inclMs > b.inclMs;
    });
    for (const auto& r : rows) {
        double avgUs = r.calls > 0 ? (r.inclMs * 1000.0 / static_cast<double>(r.calls)) : 0.0;
        logLine("  %-28s incl=%8.1fms  self=%8.1fms  calls=%7llu  avg=%7.1fus",
            kMeta[r.id].name, r.inclMs, r.selfMs,
            static_cast<unsigned long long>(r.calls), avgUs);
    }
}

bool LoadProfiler::isActive() {
    return g_active;
}

int64_t LoadProfiler::nowTicks() {
    return readQpc();
}

void LoadProfiler::recordD3DCall(LoadScopeId scope, int64_t ticks) {
    if (!g_active || scope < 0 || scope >= kLoadScopeCount) return;
    uint64_t n = ++g_calls[scope];
    g_inclTicks[scope] += ticks;
    g_selfTicks[scope] += ticks;
    if (scope == kLoadD3DCreateVS && (n == 1 || (n % 500) == 0)) {
        logLine("milestone CreateVertexShader #%llu at t=%.1fms",
            static_cast<unsigned long long>(n),
            ticksToMs(readQpc() - g_d3dCreateQpc));
    }
}

} // namespace prbench
