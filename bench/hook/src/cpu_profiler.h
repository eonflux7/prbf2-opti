#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace prbench {

enum CpuScopeId : int {
    // 30Hz Simulation (GameClient::update)
    kCpuGameUpdate = 0,
    kCpuGameReceive,
    kCpuGameStepWorld,
    kCpuEventMgr,
    kCpuTriggerMgr,
    kCpuGameLogic,
    kCpuSampleInput,
    kCpuObjectUpdate,
    kCpuPhysicsNode,
    kCpuPredictRemote,
    kCpuWorldCollision,
    kCpuStepLocalPred,
    kCpuSoundUpdate,
    kCpuGameTransmit,

    // Per-Frame World / Script (BF2Engine::mainLoop)
    kCpuDemoUpdateTicks,
    kCpuUpdateInput,
    kCpuHudInfoUpdate,
    kCpuFrameInterpUpdate,
    kCpuPythonUpdate,
    kCpuFrameEventMgr,
    kCpuObjectGrid,
    kCpuRagDoll,
    kCpuObjectFrameUpdate,
    kCpuPlayersFrameUpdate,
    kCpuFrameInterpApply,
    kCpuDemoVisualUpdate,
    kCpuFrameInterpPost,
    kCpuBF2ConsoleUpdate,
    kCpuHudExecCommands,
    kCpuDemoEndMainLoop,

    // Render Container & Prep (RendDX9.dll, before BeginScene)
    kCpuRendererRenderFrame,
    kCpuObjDrawerCull,
    kCpuSkyDomeUpdate,
    kCpuUndergrowthUpdate,
    kCpuLightMgrUpdate,
    kCpuParticleUpdate,
    kCpuDecalUpdate,
    kCpuHudFramePrep,
    kCpuEnvMapUpdate,

    // Render Draw Submission (RendDX9.dll, inside BeginScene..EndScene)
    kCpuLightPrepareFrame,
    kCpuShadowMaps,
    kCpuClearRT,
    kCpuPsmBracket,
    kCpuObjDrawerEnqueue,
    kCpuTerrainBegin,
    kCpuOverGrowthRender,
    kCpuWorldPassFlush,
    kCpuUndergrowthRender,
    kCpuTerrainEnd,
    kCpuRoadPass,
    kCpuRoadListener,
    kCpuSkyDomeRender,
    kCpuDecalRender,
    kCpuTranspPassFlush,
    kCpuQueueFlushWithArg,
    kCpuParticleDraw,
    kCpuPostProd,
    kCpuHudRender,
    kCpuEndScene,

    // Presentation / Post-Present / DXVK sync
    kCpuBenchPrePresent,
    kCpuPresent,
    kCpuGpuFenceWait,
    kCpuGeomStreamTick,

    kCpuScopeCount
};

struct CpuScopeReport {
    const char* name = "";
    const char* category = "";
    double avgSelfMs = 0.0;
    double avgInclMs = 0.0;
    double maxFrameSelfMs = 0.0;
    double maxFrameInclMs = 0.0;
    double avgMsPerCall = 0.0;
    double callsPerFrame = 0.0;
    uint64_t totalCalls = 0;
};

class CpuProfiler {
public:
    CpuProfiler();
    ~CpuProfiler();

    void configure(bool enabled, const std::string& logPath);
    bool isEnabled() const { return enabled_; }
    int installedHookCount() const { return installedHooks_; }

    // Safe to call repeatedly; installs executable/RendDX9 direct hooks once and
    // lazily attaches singleton vtable hooks once 3D singletons exist.
    void ensureHooksInstalled();
    void uninstallAllHooks();

    // Controls whether QPC timing is accumulated (true only during recorded window).
    void setSamplingActive(bool active);
    void resetRecorded();

    // Called at frame boundary (onPostPresent) to commit frame totals or clear them.
    void onFrameEnd(bool recordThisFrame);

    // Direct C++ scoped timer (e.g. for Present inside proxy_d3d9.cpp).
    static void enterDirect(int scopeId);
    static void exitDirect();

    std::vector<CpuScopeReport> buildReport(int recordedFrames) const;

private:
    struct CodePatch {
        uint8_t* addr = nullptr;
        uint8_t orig[5] = {};
    };
    struct VtablePatch {
        void** slotAddr = nullptr;
        void* origFn = nullptr;
    };

    uint8_t* emitStub(int scopeId, void* origTarget);
    bool patchDirectCall(uint8_t* callSite, uint8_t* expectedTarget, int scopeId, const char* label, bool allowChained = false);
    bool patchVtableSlot(void* objPtr, int slotIndex, void* expectedFnOrNull, int scopeId, const char* label);
    void logLine(const char* fmt, ...) const;

    bool enabled_ = false;
    bool coreInstalled_ = false;
    std::string logPath_;
    int installedHooks_ = 0;

    uint8_t* stubPage_ = nullptr;
    size_t stubUsed_ = 0;
    std::vector<CodePatch> codePatches_;
    std::vector<VtablePatch> vtablePatches_;
    bool hookDone_[96] = {};
};

} // namespace prbench
