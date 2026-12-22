#pragma once

#include <d3d9.h>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "cpu_profiler.h"

namespace prbench {

struct Config {
    bool overlayEnabled = true;
    bool autoRecord = true;
    bool cpuProfile = false;   // Opt-in per-subsystem CPU hook profiler (PRBENCH_CPU_PROFILE=1)
    int warmupFrames = 30;
    int skipRenderFrames = 0;  // Fast-forward 3D frames (skipping GPU draws/Present) before warmup
    int maxFrames = 0;         // 0 = unlimited
    int min3dDrawCalls = 40;   // Skip 2D loading screens before counting 3D frames
    std::string outDir = "prbench_out";
    std::string runLabel = "run";
    std::string baselinePath;
    std::string videoOutPath;  // Optional raw BGRX output file/FIFO for frame-locked video capture
    std::vector<int> screenshotFrames;
};

struct PassStats {
    uintptr_t rtPtr = 0;
    bool isBackBuffer = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t drawCalls = 0;
    uint32_t triangles = 0;
};

struct ShaderPairKey {
    uintptr_t vs = 0;
    uintptr_t ps = 0;
    bool operator==(const ShaderPairKey& o) const { return vs == o.vs && ps == o.ps; }
};

struct ShaderPairHash {
    size_t operator()(const ShaderPairKey& k) const {
        return std::hash<uintptr_t>{}(k.vs) ^ (std::hash<uintptr_t>{}(k.ps) << 1);
    }
};

struct ShaderStats {
    uintptr_t vs = 0;
    uintptr_t ps = 0;
    uint64_t vsHash = 0;
    uint64_t psHash = 0;
    uint32_t drawCalls = 0;
    uint32_t triangles = 0;
};

struct ShaderHashPairKey {
    uint64_t vsHash = 0;
    uint64_t psHash = 0;
    bool operator==(const ShaderHashPairKey& o) const { return vsHash == o.vsHash && psHash == o.psHash; }
};

struct ShaderHashPairHash {
    size_t operator()(const ShaderHashPairKey& k) const {
        return std::hash<uint64_t>{}(k.vsHash) ^ (std::hash<uint64_t>{}(k.psHash) * 0x9e3779b97f4a7c15ULL);
    }
};

struct ShaderMeta {
    uint64_t hash = 0;
    std::string tag;   // Auto-classified BF2/PR subsystem tag from D3D9 CTAB
    std::string hint;  // Compact comma-separated sampler/constant names for diagnostics
};

struct ShaderAccum {
    uint64_t vsHash = 0;
    uint64_t psHash = 0;
    std::string subsystem;
    std::string hint;
    uint64_t drawCalls = 0;
    uint64_t triangles = 0;
};

struct PassClassKey {
    bool isBackBuffer = false;
    uint32_t width = 0;
    uint32_t height = 0;
    bool operator==(const PassClassKey& o) const {
        return isBackBuffer == o.isBackBuffer && width == o.width && height == o.height;
    }
};

struct PassClassHash {
    size_t operator()(const PassClassKey& k) const {
        return (static_cast<size_t>(k.isBackBuffer) << 31) ^ (static_cast<size_t>(k.width) << 16) ^ k.height;
    }
};

struct PassAccum {
    bool isBackBuffer = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t drawCalls = 0;
    uint64_t triangles = 0;
};

struct FrameRecord {
    int frameIndex = 0;
    double elapsedSec = 0.0;
    double frameMs = 0.0;
    double fps = 0.0;
    double cpuSubmitMs = 0.0;
    double gpuMs = -1.0;

    uint32_t drawCalls = 0;
    uint32_t dipCalls = 0;
    uint32_t dpCalls = 0;
    uint32_t triangles = 0;
    uint32_t vertices = 0;
    float trisPerDc = 0.0f;

    uint32_t vsSwitches = 0;
    uint32_t psSwitches = 0;
    uint32_t rtSwitches = 0;
    uint32_t texBinds = 0;
    uint32_t uniqueTextures = 0;
    uint32_t rsChanges = 0;
    uint32_t vbBinds = 0;
    uint32_t ibBinds = 0;
    uint32_t vdeclBinds = 0;

    uint32_t offscreenPasses = 0;
    uint32_t offscreenDcs = 0;
    uint32_t backbufferDcs = 0;

    float availTexMb = 0.0f;
    float createdTexMb = 0.0f;
    float createdGeomMb = 0.0f;
};

struct BaselineMetrics {
    bool loaded = false;
    std::string label;
    double avgFps = 0.0;
    double p1LowFps = 0.0;
    double avgFrameMs = 0.0;
    double avgCpuMs = 0.0;
    double avgGpuMs = -1.0;
    double avgDrawCalls = 0.0;
    double avgTriangles = 0.0;
    double avgTrisPerDc = 0.0;
    double avgUniqueTex = 0.0;
    double avgShaderSwitches = 0.0;
};

struct SummaryStats {
    int frames = 0;
    double totalSec = 0.0;
    double avgFrameMs = 0.0;
    double medianFrameMs = 0.0;
    double p95FrameMs = 0.0;
    double p99FrameMs = 0.0;
    double minFrameMs = 0.0;
    double maxFrameMs = 0.0;
    double avgFps = 0.0;
    double p1LowFps = 0.0;
    double p01LowFps = 0.0;
    double avgCpuSubmitMs = 0.0;
    double avgGpuMs = -1.0;
    double avgDrawCalls = 0.0;
    double maxDrawCalls = 0.0;
    double avgTriangles = 0.0;
    double avgTrisPerDc = 0.0;
    double avgUniqueTex = 0.0;
    double avgTexBinds = 0.0;
    double avgShaderSwitches = 0.0;
    double avgRsChanges = 0.0;
    double avgOffscreenDcs = 0.0;
    double avgBackbufferDcs = 0.0;
    double createdTexMb = 0.0;
    double createdGeomMb = 0.0;
};

class MetricsTracker {
public:
    static constexpr int kHistoryLen = 240;
    static constexpr int kQueryRing = 4;

    MetricsTracker();
    ~MetricsTracker();

    void loadConfigFromEnv();
    const Config& config() const { return cfg_; }
    Config& configMut() { return cfg_; }
    CpuProfiler& cpuProfiler() { return cpuProf_; }
    const CpuProfiler& cpuProfiler() const { return cpuProf_; }

    void initQueries(IDirect3DDevice9* realDev);
    void releaseQueries();

    // Per-call D3D9 hooks
    void onBeginScene(IDirect3DDevice9* realDev);
    void onEndScene();
    void onDraw(bool indexed, D3DPRIMITIVETYPE primType, UINT primCount, UINT numVertices);
    void onSetVertexShader(IDirect3DVertexShader9* vs);
    void onSetPixelShader(IDirect3DPixelShader9* ps);
    void onSetTexture(DWORD stage, IDirect3DBaseTexture9* tex);
    void onSetRenderTarget(DWORD rtIndex, IDirect3DSurface9* rt, IDirect3DSurface9* backBuffer);
    void onSetRenderState(D3DRENDERSTATETYPE state, DWORD value);
    void onSetStreamSource(UINT stream, IDirect3DVertexBuffer9* vb);
    void onSetIndices(IDirect3DIndexBuffer9* ib);
    void onSetVertexDeclaration(IDirect3DVertexDeclaration9* decl);

    // Resource creation tracking
    void onCreateTexture(UINT width, UINT height, UINT levels, D3DFORMAT format);
    void onCreateVertexBuffer(UINT length);
    void onCreateIndexBuffer(UINT length);
    void onCreateVertexShader(const DWORD* bytecode, IDirect3DVertexShader9* vs);
    void onCreatePixelShader(const DWORD* bytecode, IDirect3DPixelShader9* ps);

    // Called right before Present (before ImGui draws) to end GPU timestamp & snapshot frame
    void onPrePresent(IDirect3DDevice9* realDev, IDirect3DSurface9* backBuffer);
    // Called right after Present to measure full wall-clock frametime & commit history
    bool onPostPresent(IDirect3DDevice9* realDev); // returns true if maxFrames reached (should exit)
    // Called by L3 FastForward when Renderer::render is bypassed for a skipped tick
    void onFastForwardSkippedFrame();

    // Recording controls
    void startRecording();
    void stopAndFlush();
    bool isRecording() const { return recording_; }
    bool is3dActive() const { return scene3dActive_; }
    bool isFastForwarding() const { return scene3dActive_ && skipRenderRemaining_ > 0; }
    int recordedCount() const { return static_cast<int>(recorded_.size()); }
    int warmupRemaining() const { return warmupRemaining_; }
    int skipRenderRemaining() const { return skipRenderRemaining_; }

    // Accessors for ImGui HUD
    const FrameRecord& lastFrame() const { return lastFrame_; }
    const std::vector<PassStats>& lastPasses() const { return lastPasses_; }
    const std::vector<ShaderStats>& lastTopShaders() const { return lastTopShaders_; }
    const BaselineMetrics& baseline() const { return baseline_; }
    const float* frameMsHistory() const { return histFrameMs_; }
    const float* gpuMsHistory() const { return histGpuMs_; }
    const float* dcHistory() const { return histDcs_; }
    int historyOffset() const { return histPos_; }
    uint32_t totalTexturesCreated() const { return totalTexCount_; }
    uint32_t totalBuffersCreated() const { return totalBufCount_; }
    double createdTexBytesMb() const { return static_cast<double>(totalTexBytes_) / (1024.0 * 1024.0); }
    double createdGeomBytesMb() const { return static_cast<double>(totalGeomBytes_) / (1024.0 * 1024.0); }

    bool shouldAutoScreenshotThisFrame() const;
    bool loadBaselineJson(const std::string& path);
    SummaryStats computeSummary(const std::vector<FrameRecord>& frames) const;
    bool writeSnapshot(const std::string& tag) const;

private:
    static uint32_t primCountToTris(D3DPRIMITIVETYPE type, UINT primCount);
    static uint64_t estimateTextureBytes(UINT w, UINT h, UINT levels, D3DFORMAT fmt);
    void ensureOutDir() const;
    void writeCsv(const std::string& path, const std::vector<FrameRecord>& frames) const;
    void writeSummaryJson(const std::string& path, const SummaryStats& s) const;

    Config cfg_;
    BaselineMetrics baseline_;

    // High-res timer
    int64_t qpcFreq_ = 1;
    int64_t startQpc_ = 0;
    int64_t lastPresentQpc_ = 0;
    int64_t frameFirstDrawQpc_ = 0;
    bool frameTimerStarted_ = false;

    // Async GPU timestamp query ring
    struct QuerySlot {
        IDirect3DQuery9* freq = nullptr;
        IDirect3DQuery9* start = nullptr;
        IDirect3DQuery9* end = nullptr;
        bool pending = false;
    };
    QuerySlot queries_[kQueryRing];
    int queryWriteIdx_ = 0;
    bool queriesSupported_ = false;
    bool gpuFrameStarted_ = false;
    double lastValidGpuMs_ = -1.0;

    // Current frame live accumulators
    FrameRecord cur_;
    uintptr_t curVs_ = 0;
    uintptr_t curPs_ = 0;
    uintptr_t curRt_ = 0;
    uintptr_t backBufferPtr_ = 0;
    uint32_t backBufferWidth_ = 0;
    uint32_t backBufferHeight_ = 0;
    std::unordered_set<uintptr_t> uniqueTex_;
    std::unordered_map<uintptr_t, PassStats> passMap_;
    std::unordered_map<ShaderPairKey, ShaderStats, ShaderPairHash> shaderMap_;

    // Snapshotted previous frame for HUD
    FrameRecord lastFrame_;
    std::vector<PassStats> lastPasses_;
    std::vector<ShaderStats> lastTopShaders_;

    // Rolling graphs
    float histFrameMs_[kHistoryLen] = {};
    float histGpuMs_[kHistoryLen] = {};
    float histDcs_[kHistoryLen] = {};
    int histPos_ = 0;

    // Resource totals
    uint32_t totalTexCount_ = 0;
    uint32_t totalBufCount_ = 0;
    uint64_t totalTexBytes_ = 0;
    uint64_t totalGeomBytes_ = 0;

    // Shader bytecode hash & CTAB metadata registry (ptr -> ShaderMeta)
    std::unordered_map<uintptr_t, ShaderMeta> vsMeta_;
    std::unordered_map<uintptr_t, ShaderMeta> psMeta_;

    // Recorded-run aggregates for prbench_summary.json attribution
    std::unordered_map<ShaderHashPairKey, ShaderAccum, ShaderHashPairHash> recShaderTotals_;
    std::unordered_map<PassClassKey, PassAccum, PassClassHash> recPassTotals_;

    static ShaderMeta analyzeShaderBytecode(const DWORD* fn);
    static std::string classifyShaderPair(const ShaderMeta* vs, const ShaderMeta* ps);
    static std::string combineShaderHints(const ShaderMeta* vs, const ShaderMeta* ps);

    // Recording state
    bool recording_ = false;
    bool flushed_ = false;
    bool scene3dActive_ = false;
    int totalFrames_ = 0;
    int skipRenderRemaining_ = 0;
    int warmupRemaining_ = 0;
    std::vector<FrameRecord> recorded_;
    CpuProfiler cpuProf_;
};

} // namespace prbench
