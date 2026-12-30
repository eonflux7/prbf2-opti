#include "metrics.h"
#include "fast_forward.h"
#include "load_profiler.h"
#include "win_sandbox.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace prbench {

namespace {

std::string getEnvStr(const char* name, const char* defVal = "") {
    const char* v = std::getenv(name);
    return (v && v[0] != '\0') ? std::string(v) : std::string(defVal);
}

int getEnvInt(const char* name, int defVal) {
    const char* v = std::getenv(name);
    if (!v || v[0] == '\0') return defVal;
    return std::atoi(v);
}

bool getEnvBool(const char* name, bool defVal) {
    const char* v = std::getenv(name);
    if (!v || v[0] == '\0') return defVal;
    return std::atoi(v) != 0;
}

double percentileSorted(const std::vector<double>& sorted, double p) {
    if (sorted.empty()) return 0.0;
    double idx = p * static_cast<double>(sorted.size() - 1);
    size_t lo = static_cast<size_t>(std::floor(idx));
    size_t hi = static_cast<size_t>(std::ceil(idx));
    if (hi >= sorted.size()) hi = sorted.size() - 1;
    double frac = idx - static_cast<double>(lo);
    return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

// Tiny JSON number/string extractor for baseline_summary.json (zero external deps)
bool extractJsonDouble(const std::string& json, const char* key, double& out) {
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\n' || json[pos] == '\r'))
        ++pos;
    char* endPtr = nullptr;
    double v = std::strtod(json.c_str() + pos, &endPtr);
    if (endPtr == json.c_str() + pos) return false;
    out = v;
    return true;
}

bool extractJsonString(const std::string& json, const char* key, std::string& out) {
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = json.find(needle);
    if (pos == std::string::npos) return false;
    pos = json.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    pos = json.find('"', pos + 1);
    if (pos == std::string::npos) return false;
    size_t end = json.find('"', pos + 1);
    if (end == std::string::npos) return false;
    out = json.substr(pos + 1, end - pos - 1);
    return true;
}

void createDirRecursive(const std::string& dir) {
    if (dir.empty()) return;
    std::string path = dir;
    for (char& c : path) {
        if (c == '/') c = '\\';
    }
    for (size_t i = 0; i < path.size(); ++i) {
        if (path[i] == '\\' && i > 0) {
            std::string sub = path.substr(0, i);
            if (!(sub.size() == 2 && sub[1] == ':')) {
                CreateDirectoryA(sub.c_str(), nullptr);
            }
        }
    }
    CreateDirectoryA(path.c_str(), nullptr);
}

} // namespace

MetricsTracker::MetricsTracker() {
    LARGE_INTEGER freq, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    qpcFreq_ = freq.QuadPart > 0 ? freq.QuadPart : 1;
    startQpc_ = now.QuadPart;
    lastPresentQpc_ = now.QuadPart;
}

MetricsTracker::~MetricsTracker() {
    if (recording_ && !flushed_) {
        stopAndFlush();
    }
    releaseQueries();
}

void MetricsTracker::loadConfigFromEnv() {
    cfg_.overlayEnabled = getEnvBool("PRBENCH_OVERLAY", true);
    cfg_.autoRecord = getEnvBool("PRBENCH_AUTO_RECORD", true);
    cfg_.cpuProfile = getEnvBool("PRBENCH_CPU_PROFILE", false);
    cfg_.warmupFrames = getEnvInt("PRBENCH_WARMUP_FRAMES", 30);
    cfg_.skipRenderFrames = getEnvInt("PRBENCH_SKIP_RENDER_FRAMES", 0);
    cfg_.maxFrames = getEnvInt("PRBENCH_MAX_FRAMES", 0);
    cfg_.min3dDrawCalls = getEnvInt("PRBENCH_MIN_3D_DC", 40);
    cfg_.outDir = getEnvStr("PRBENCH_OUT_DIR", "prbench_out");
    cfg_.runLabel = getEnvStr("PRBENCH_LABEL", "run");
    cfg_.baselinePath = getEnvStr("PRBENCH_BASELINE", "");
    cfg_.videoOutPath = getEnvStr("PRBENCH_VIDEO_OUT", "");

    cfg_.screenshotFrames.clear();
    std::string ss = getEnvStr("PRBENCH_SCREENSHOT_FRAMES", "");
    if (!ss.empty()) {
        std::stringstream stream(ss);
        std::string item;
        while (std::getline(stream, item, ',')) {
            int f = std::atoi(item.c_str());
            if (f > 0) cfg_.screenshotFrames.push_back(f);
        }
    }

    if (!cfg_.baselinePath.empty()) {
        loadBaselineJson(cfg_.baselinePath);
    }

    if (cfg_.autoRecord) {
        startRecording();
    }

    ensureOutDir();
    writePhaseHeartbeat(cfg_.outDir, "loading", 0, 0, true);
    std::string logPath = cfg_.outDir + "\\prbench.log";
    if (std::FILE* fp = std::fopen(logPath.c_str(), "wb")) {
        std::fprintf(fp, "[prbench] init label=%s overlay=%d cpuProf=%d skipRender=%d warmup=%d maxFrames=%d min3dDc=%d\n",
            cfg_.runLabel.c_str(), cfg_.overlayEnabled ? 1 : 0, cfg_.cpuProfile ? 1 : 0,
            cfg_.skipRenderFrames, cfg_.warmupFrames, cfg_.maxFrames, cfg_.min3dDrawCalls);
        std::fclose(fp);
    }
    cpuProf_.configure(cfg_.cpuProfile, logPath);
}

void MetricsTracker::initQueries(IDirect3DDevice9* realDev) {
    releaseQueries();
    if (!realDev) return;

    bool ok = true;
    for (int i = 0; i < kQueryRing; ++i) {
        HRESULT h1 = realDev->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ, &queries_[i].freq);
        HRESULT h2 = realDev->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &queries_[i].start);
        HRESULT h3 = realDev->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &queries_[i].end);
        queries_[i].pending = false;
        if (FAILED(h1) || FAILED(h2) || FAILED(h3)) {
            ok = false;
            break;
        }
    }
    if (!ok) {
        releaseQueries();
        queriesSupported_ = false;
    } else {
        queriesSupported_ = true;
    }
    queryWriteIdx_ = 0;
    gpuFrameStarted_ = false;
}

void MetricsTracker::releaseQueries() {
    for (int i = 0; i < kQueryRing; ++i) {
        if (queries_[i].freq) { queries_[i].freq->Release(); queries_[i].freq = nullptr; }
        if (queries_[i].start) { queries_[i].start->Release(); queries_[i].start = nullptr; }
        if (queries_[i].end) { queries_[i].end->Release(); queries_[i].end = nullptr; }
        queries_[i].pending = false;
    }
    queriesSupported_ = false;
    gpuFrameStarted_ = false;
}

void MetricsTracker::onBeginScene(IDirect3DDevice9* realDev) {
    if (!frameTimerStarted_) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        frameFirstDrawQpc_ = now.QuadPart;
        frameTimerStarted_ = true;
    }
    if (queriesSupported_ && !gpuFrameStarted_ && realDev) {
        QuerySlot& q = queries_[queryWriteIdx_];
        if (!q.pending) {
            q.freq->Issue(D3DISSUE_END);
            q.start->Issue(D3DISSUE_END);
            gpuFrameStarted_ = true;
        }
    }
}

void MetricsTracker::onEndScene() {
    // Nothing needed here; GPU end timestamp is issued right before Present
    // so multi-BeginScene/EndScene passes (shadows + main + post) are all covered.
}

uint32_t MetricsTracker::primCountToTris(D3DPRIMITIVETYPE type, UINT primCount) {
    switch (type) {
    case D3DPT_TRIANGLELIST:
    case D3DPT_TRIANGLESTRIP:
    case D3DPT_TRIANGLEFAN:
        return static_cast<uint32_t>(primCount);
    default:
        return 0;
    }
}

void MetricsTracker::onDraw(bool indexed, D3DPRIMITIVETYPE primType, UINT primCount, UINT numVertices) {
    if (!frameTimerStarted_) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        frameFirstDrawQpc_ = now.QuadPart;
        frameTimerStarted_ = true;
    }

    uint32_t tris = primCountToTris(primType, primCount);
    cur_.drawCalls++;
    if (indexed) cur_.dipCalls++;
    else cur_.dpCalls++;
    cur_.triangles += tris;
    cur_.vertices += static_cast<uint32_t>(numVertices);

    // Per-render-target pass breakdown
    uintptr_t rtKey = curRt_ ? curRt_ : backBufferPtr_;
    PassStats& ps = passMap_[rtKey];
    if (ps.rtPtr == 0) {
        ps.rtPtr = rtKey;
        ps.isBackBuffer = (rtKey == backBufferPtr_ || curRt_ == 0);
        if (ps.isBackBuffer) {
            ps.width = backBufferWidth_;
            ps.height = backBufferHeight_;
        }
    }
    ps.drawCalls++;
    ps.triangles += tris;

    // Per-shader-pair breakdown
    ShaderPairKey sk{curVs_, curPs_};
    ShaderStats& ss = shaderMap_[sk];
    ss.vs = curVs_;
    ss.ps = curPs_;
    if (ss.vsHash == 0 && curVs_ != 0) {
        auto it = vsMeta_.find(curVs_);
        if (it != vsMeta_.end()) ss.vsHash = it->second.hash;
    }
    if (ss.psHash == 0 && curPs_ != 0) {
        auto it = psMeta_.find(curPs_);
        if (it != psMeta_.end()) ss.psHash = it->second.hash;
    }
    ss.drawCalls++;
    ss.triangles += tris;
}

void MetricsTracker::onSetVertexShader(IDirect3DVertexShader9* vs) {
    uintptr_t p = reinterpret_cast<uintptr_t>(vs);
    if (p != curVs_) {
        curVs_ = p;
        cur_.vsSwitches++;
    }
}

void MetricsTracker::onSetPixelShader(IDirect3DPixelShader9* ps) {
    uintptr_t p = reinterpret_cast<uintptr_t>(ps);
    if (p != curPs_) {
        curPs_ = p;
        cur_.psSwitches++;
    }
}

void MetricsTracker::onSetTexture(DWORD /*stage*/, IDirect3DBaseTexture9* tex) {
    cur_.texBinds++;
    if (tex) {
        uniqueTex_.insert(reinterpret_cast<uintptr_t>(tex));
    }
}

void MetricsTracker::onSetRenderTarget(DWORD rtIndex, IDirect3DSurface9* rt, IDirect3DSurface9* backBuffer) {
    if (backBuffer) {
        uintptr_t bb = reinterpret_cast<uintptr_t>(backBuffer);
        if (bb != backBufferPtr_ || backBufferWidth_ == 0) {
            backBufferPtr_ = bb;
            D3DSURFACE_DESC bdesc{};
            if (SUCCEEDED(backBuffer->GetDesc(&bdesc))) {
                backBufferWidth_ = bdesc.Width;
                backBufferHeight_ = bdesc.Height;
            }
        }
    }
    if (rtIndex == 0) {
        uintptr_t p = reinterpret_cast<uintptr_t>(rt);
        if (p != curRt_) {
            curRt_ = p;
            cur_.rtSwitches++;
        }
        if (rt) {
            PassStats& ps = passMap_[p];
            if (ps.rtPtr == 0) {
                ps.rtPtr = p;
                ps.isBackBuffer = (p == backBufferPtr_);
                D3DSURFACE_DESC desc{};
                if (SUCCEEDED(rt->GetDesc(&desc))) {
                    ps.width = desc.Width;
                    ps.height = desc.Height;
                }
            }
        }
    }
}

void MetricsTracker::onSetRenderState(D3DRENDERSTATETYPE /*state*/, DWORD /*value*/) {
    cur_.rsChanges++;
}

void MetricsTracker::onSetStreamSource(UINT /*stream*/, IDirect3DVertexBuffer9* /*vb*/) {
    cur_.vbBinds++;
}

void MetricsTracker::onSetIndices(IDirect3DIndexBuffer9* /*ib*/) {
    cur_.ibBinds++;
}

void MetricsTracker::onSetVertexDeclaration(IDirect3DVertexDeclaration9* /*decl*/) {
    cur_.vdeclBinds++;
}

uint64_t MetricsTracker::estimateTextureBytes(UINT w, UINT h, UINT levels, D3DFORMAT fmt) {
    double bpp = 4.0;
    switch (fmt) {
    case D3DFMT_DXT1: bpp = 0.5; break;
    case D3DFMT_DXT2:
    case D3DFMT_DXT3:
    case D3DFMT_DXT4:
    case D3DFMT_DXT5: bpp = 1.0; break;
    case D3DFMT_L8:
    case D3DFMT_A8:   bpp = 1.0; break;
    case D3DFMT_R5G6B5:
    case D3DFMT_A1R5G5B5:
    case D3DFMT_A4R4G4B4:
    case D3DFMT_A8L8:
    case D3DFMT_D16:
    case D3DFMT_R16F: bpp = 2.0; break;
    case D3DFMT_A16B16G16R16F: bpp = 8.0; break;
    case D3DFMT_A32B32G32R32F: bpp = 16.0; break;
    default: bpp = 4.0; break;
    }
    double base = static_cast<double>(w) * static_cast<double>(h) * bpp;
    double mipFactor = (levels == 1) ? 1.0 : 1.3333;
    return static_cast<uint64_t>(base * mipFactor);
}

void MetricsTracker::onCreateTexture(UINT width, UINT height, UINT levels, D3DFORMAT format) {
    totalTexCount_++;
    totalTexBytes_ += estimateTextureBytes(width, height, levels, format);
}

void MetricsTracker::onCreateVertexBuffer(UINT length) {
    totalBufCount_++;
    totalGeomBytes_ += length;
}

void MetricsTracker::onCreateIndexBuffer(UINT length) {
    totalBufCount_++;
    totalGeomBytes_ += length;
}

namespace {

std::string toLowerAscii(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool containsAny(const std::string& hay, const std::initializer_list<const char*>& needles) {
    for (const char* n : needles) {
        if (hay.find(n) != std::string::npos) return true;
    }
    return false;
}

std::string classifyCtabSymbols(const std::string& lowerSymbols) {
    if (lowerSymbols.empty()) return "";
    // Most specific PR/BF2 shader signatures first
    if (containsAny(lowerSymbols, {"samplecrackmap", "parallaxscalebias", "staticgloss", "sampledirtmap", "detailmapscale", "samplelightmap"})) {
        if (containsAny(lowerSymbols, {"roadfade", "fadevalues", "roadlightmap"})) return "Road";
        if (containsAny(lowerSymbols, {"terrain", "lowdetail", "yplane", "componentselector"})) return "Terrain";
        return "StaticMesh";
    }
    if (containsAny(lowerSymbols, {"undergrowth", "grasssway", "ug_", "m_faderange", "_swayoffsets", "_fadeandheightscaleoffset"})) return "Undergrowth";
    if (containsAny(lowerSymbols, {"overgrowth", "leafmap", "sampleleaf", "trunk", "treefade", "sway"})) return "OverGrowth";
    if (containsAny(lowerSymbols, {"roadfade", "roadlightmap", "fadevalues"})) return "Road";
    // Check Particles/SkinnedMesh/BundledMesh BEFORE generic "terrain"/"shadow" because
    // RaShaderSM/BM declare HeightOverTerrain and Particles.fx PS declares _EffectShadowColor.
    if (containsAny(lowerSymbols, {"_hemishadowaltitude", "_effectshadowcolor", "particle", "billboard", "emissive"})) return "Particle/FX";
    if (containsAny(lowerSymbols, {"matbones", "mbonematrices", "bonematrix", "skin"})) return "SkinnedMesh";
    if (containsAny(lowerSymbols, {"geombones", "geombonematrix", "samplewreck", "bundledmesh", "bmlight"})) return "BundledMesh";
    if (containsAny(lowerSymbols, {"lowdetail", "yplane", "xplane", "zplane", "morphdelta", "componentselector", "detailtex", "terrain"})) return "Terrain";
    if (containsAny(lowerSymbols, {"waterheight", "wavedir", "wateranim", "waterfog", "refraction", "foam"})) return "Water";
    if (containsAny(lowerSymbols, {"shadowmap", "lightviewproj", "zbias", "depthbias", "shadow"})) return "ShadowMap";
    if (containsAny(lowerSymbols, {"skydome", "cloud", "flare", "bloom", "postprocess", "nvg", "thermal"})) return "Sky/Post";
    if (containsAny(lowerSymbols, {"sampledetailmap", "samplebasemap", "samplecolormap"})) return "StaticMesh";
    return "";
}

std::string escapeJsonStr(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            out.push_back('\\');
            out.push_back(static_cast<char>(c));
        } else if (c >= 0x20 && c < 0x7F) {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

uint64_t currentUnixEpochMs() {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli{};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    constexpr uint64_t kEpochDiff100ns = 116444736000000000ULL;
    return (uli.QuadPart >= kEpochDiff100ns) ? ((uli.QuadPart - kEpochDiff100ns) / 10000ULL) : 0ULL;
}

} // namespace

ShaderMeta MetricsTracker::analyzeShaderBytecode(const DWORD* fn) {
    ShaderMeta meta;
    if (!fn) return meta;

    // Walk D3D9 shader bytecode properly, respecting D3DSIO_COMMENT length fields so
    // 0x0000FFFF inside comment/CTAB payloads never truncates hashing early.
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&h](uint32_t tok) {
        h ^= tok;
        h *= 1099511628211ULL;
    };

    std::vector<std::string> samplers;
    std::vector<std::string> constants;
    std::string lowerJoined;

    constexpr size_t kMaxDwords = 16384;
    // Word 0 is the shader version token (e.g. vs_3_0 / ps_3_0)
    mix(static_cast<uint32_t>(fn[0]));
    size_t i = 1;
    while (i < kMaxDwords) {
        uint32_t tok = static_cast<uint32_t>(fn[i]);
        mix(tok);
        uint32_t op = tok & 0x0000FFFFu;
        if (op == 0x0000FFFFu) { // D3DSIO_END
            break;
        }
        if (op == 0x0000FFFEu) { // D3DSIO_COMMENT
            uint32_t commentDwords = (tok >> 16) & 0x7FFFu;
            if (i + 1 + commentDwords > kMaxDwords) break;
            for (uint32_t k = 0; k < commentDwords; ++k) {
                mix(static_cast<uint32_t>(fn[i + 1 + k]));
            }
            // Parse D3DX CTAB constant table ('CTAB' = 0x42415443) for sampler/constant names
            if (commentDwords >= 8 && static_cast<uint32_t>(fn[i + 1]) == 0x42415443u) {
                const uint8_t* ctab = reinterpret_cast<const uint8_t*>(&fn[i + 2]);
                const size_t ctabLen = static_cast<size_t>(commentDwords - 1) * 4;
                if (ctabLen >= 28) {
                    uint32_t numConsts = 0;
                    uint32_t constInfoOff = 0;
                    std::memcpy(&numConsts, ctab + 12, 4);
                    std::memcpy(&constInfoOff, ctab + 16, 4);
                    if (numConsts <= 256 && constInfoOff < ctabLen &&
                        constInfoOff + static_cast<size_t>(numConsts) * 20 <= ctabLen) {
                        for (uint32_t ci = 0; ci < numConsts; ++ci) {
                            const uint8_t* entry = ctab + constInfoOff + ci * 20;
                            uint32_t nameOff = 0;
                            uint16_t regSet = 0;
                            std::memcpy(&nameOff, entry + 0, 4);
                            std::memcpy(&regSet, entry + 4, 2);
                            if (nameOff >= ctabLen) continue;
                            size_t maxLen = std::min<size_t>(64, ctabLen - nameOff);
                            const char* sptr = reinterpret_cast<const char*>(ctab + nameOff);
                            size_t slen = 0;
                            while (slen < maxLen && sptr[slen] != '\0') ++slen;
                            if (slen == 0) continue;
                            std::string name(sptr, slen);
                            lowerJoined += toLowerAscii(name);
                            lowerJoined.push_back(',');
                            if (regSet == 3) { // D3DXRS_SAMPLER
                                if (samplers.size() < 4) samplers.push_back(name);
                            } else {
                                if (constants.size() < 4) constants.push_back(name);
                            }
                        }
                    }
                }
            }
            i += 1 + commentDwords;
            continue;
        }
        ++i;
    }

    meta.hash = h;
    meta.tag = classifyCtabSymbols(lowerJoined);
    const auto& pick = !samplers.empty() ? samplers : constants;
    for (size_t k = 0; k < pick.size(); ++k) {
        if (k > 0) meta.hint.push_back(',');
        meta.hint += pick[k];
    }
    return meta;
}

std::string MetricsTracker::classifyShaderPair(const ShaderMeta* vs, const ShaderMeta* ps) {
    if (!vs && !ps) return "FixedFunc/UI";
    if (ps && !ps->tag.empty()) return ps->tag;
    if (vs && !vs->tag.empty()) return vs->tag;
    if (!ps) return "DepthOnly/VS";
    return "Unknown";
}

std::string MetricsTracker::combineShaderHints(const ShaderMeta* vs, const ShaderMeta* ps) {
    if (ps && !ps->hint.empty() && vs && !vs->hint.empty()) {
        return ps->hint + " | " + vs->hint;
    }
    if (ps && !ps->hint.empty()) return ps->hint;
    if (vs && !vs->hint.empty()) return vs->hint;
    return "";
}

void MetricsTracker::onCreateVertexShader(const DWORD* bytecode, IDirect3DVertexShader9* vs) {
    if (!vs || !bytecode) return;
    vsMeta_[reinterpret_cast<uintptr_t>(vs)] = analyzeShaderBytecode(bytecode);
}

void MetricsTracker::onCreatePixelShader(const DWORD* bytecode, IDirect3DPixelShader9* ps) {
    if (!ps || !bytecode) return;
    psMeta_[reinterpret_cast<uintptr_t>(ps)] = analyzeShaderBytecode(bytecode);
}

void MetricsTracker::onPrePresent(IDirect3DDevice9* realDev, IDirect3DSurface9* backBuffer) {
    if (backBuffer) {
        uintptr_t bb = reinterpret_cast<uintptr_t>(backBuffer);
        if (bb != backBufferPtr_ || backBufferWidth_ == 0) {
            backBufferPtr_ = bb;
            D3DSURFACE_DESC bdesc{};
            if (SUCCEEDED(backBuffer->GetDesc(&bdesc))) {
                backBufferWidth_ = bdesc.Width;
                backBufferHeight_ = bdesc.Height;
            }
        }
    }

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (frameTimerStarted_) {
        cur_.cpuSubmitMs = static_cast<double>(now.QuadPart - frameFirstDrawQpc_) * 1000.0 / static_cast<double>(qpcFreq_);
    } else {
        cur_.cpuSubmitMs = 0.0;
    }

    // Issue GPU end timestamp BEFORE ImGui renders
    if (queriesSupported_ && gpuFrameStarted_) {
        QuerySlot& q = queries_[queryWriteIdx_];
        q.end->Issue(D3DISSUE_END);
        q.pending = true;
        queryWriteIdx_ = (queryWriteIdx_ + 1) % kQueryRing;
        gpuFrameStarted_ = false;
    }

    // Non-blocking readback of oldest pending GPU query
    if (queriesSupported_) {
        for (int offset = 0; offset < kQueryRing; ++offset) {
            int idx = (queryWriteIdx_ + offset) % kQueryRing;
            QuerySlot& q = queries_[idx];
            if (!q.pending) continue;
            UINT64 freq = 0, t0 = 0, t1 = 0;
            if (q.freq->GetData(&freq, sizeof(freq), 0) == S_OK &&
                q.start->GetData(&t0, sizeof(t0), 0) == S_OK &&
                q.end->GetData(&t1, sizeof(t1), 0) == S_OK) {
                if (freq > 0 && t1 >= t0) {
                    lastValidGpuMs_ = static_cast<double>(t1 - t0) * 1000.0 / static_cast<double>(freq);
                }
                q.pending = false;
                break;
            }
        }
    }

    cur_.gpuMs = lastValidGpuMs_;
    cur_.uniqueTextures = static_cast<uint32_t>(uniqueTex_.size());
    cur_.trisPerDc = (cur_.drawCalls > 0)
        ? (static_cast<float>(cur_.triangles) / static_cast<float>(cur_.drawCalls))
        : 0.0f;

    // Tally passes
    lastPasses_.clear();
    uint32_t offPasses = 0, offDcs = 0, bbDcs = 0;
    for (const auto& kv : passMap_) {
        const PassStats& p = kv.second;
        lastPasses_.push_back(p);
        if (p.isBackBuffer) {
            bbDcs += p.drawCalls;
        } else {
            offPasses++;
            offDcs += p.drawCalls;
        }
    }
    std::sort(lastPasses_.begin(), lastPasses_.end(), [](const PassStats& a, const PassStats& b) {
        if (a.isBackBuffer != b.isBackBuffer) return a.isBackBuffer;
        return a.drawCalls > b.drawCalls;
    });
    cur_.offscreenPasses = offPasses;
    cur_.offscreenDcs = offDcs;
    cur_.backbufferDcs = bbDcs;

    // Top shaders
    lastTopShaders_.clear();
    lastTopShaders_.reserve(shaderMap_.size());
    for (const auto& kv : shaderMap_) {
        lastTopShaders_.push_back(kv.second);
    }
    std::sort(lastTopShaders_.begin(), lastTopShaders_.end(), [](const ShaderStats& a, const ShaderStats& b) {
        return a.drawCalls > b.drawCalls;
    });
    if (lastTopShaders_.size() > 16) lastTopShaders_.resize(16);

    if (realDev) {
        cur_.availTexMb = static_cast<float>(realDev->GetAvailableTextureMem()) / (1024.0f * 1024.0f);
    }
    cur_.createdTexMb = static_cast<float>(createdTexBytesMb());
    cur_.createdGeomMb = static_cast<float>(createdGeomBytesMb());
}

bool MetricsTracker::onPostPresent(IDirect3DDevice9* /*realDev*/) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double frameMs = static_cast<double>(now.QuadPart - lastPresentQpc_) * 1000.0 / static_cast<double>(qpcFreq_);
    lastPresentQpc_ = now.QuadPart;

    cur_.frameIndex = totalFrames_++;
    if (cur_.frameIndex == 0) {
        LoadProfiler::onFrame0();
    }
    cur_.elapsedSec = static_cast<double>(now.QuadPart - startQpc_) / static_cast<double>(qpcFreq_);
    cur_.frameMs = frameMs;
    cur_.fps = (frameMs > 0.0001) ? (1000.0 / frameMs) : 0.0;

    // Latch 3D active once real scene geometry appears
    if (!scene3dActive_ && static_cast<int>(cur_.drawCalls) >= cfg_.min3dDrawCalls) {
        scene3dActive_ = true;
        LoadProfiler::onScene3dActive();
        std::string logPath = cfg_.outDir + "\\prbench.log";
        if (std::FILE* fp = std::fopen(logPath.c_str(), "ab")) {
            std::fprintf(fp, "[prbench] 3D scene active at frame=%d dc=%u tris=%u fps=%.1f\n",
                cur_.frameIndex, cur_.drawCalls, cur_.triangles, cur_.fps);
            std::fclose(fp);
        }
        if (recording_ && skipRenderRemaining_ > 0) {
            writePhaseHeartbeat(cfg_.outDir, "fast_forward", 0, cfg_.skipRenderFrames, true);
            FastForward::activate(this);
        } else if (cfg_.cpuProfile && skipRenderRemaining_ == 0) {
            writePhaseHeartbeat(cfg_.outDir, warmupRemaining_ > 0 ? "warmup" : "recording", 0, cfg_.maxFrames, true);
            cpuProf_.ensureHooksInstalled();
            if (recording_ && warmupRemaining_ == 0) {
                cpuProf_.setSamplingActive(true);
            }
        } else {
            writePhaseHeartbeat(cfg_.outDir, warmupRemaining_ > 0 ? "warmup" : "recording", 0, cfg_.maxFrames, true);
        }
    }

    if (!scene3dActive_ && (cur_.frameIndex % 60) == 0) {
        writePhaseHeartbeat(cfg_.outDir, "loading", cur_.frameIndex, 0, false);
    }

    const bool ffActive = (scene3dActive_ && skipRenderRemaining_ > 0);
    if (cur_.frameIndex == 0 || (!ffActive && (cur_.frameIndex % 120) == 0) || (ffActive && (cur_.frameIndex % 2400) == 0)) {
        std::string logPath = cfg_.outDir + "\\prbench.log";
        if (std::FILE* fp = std::fopen(logPath.c_str(), "ab")) {
            std::fprintf(fp, "[prbench] frame=%d t=%.1fs fps=%.1f ms=%.2f gpu=%.2f dc=%u tris=%u utex=%u 3d=%d ff=%d rec=%d\n",
                cur_.frameIndex, cur_.elapsedSec, cur_.fps, cur_.frameMs, cur_.gpuMs,
                cur_.drawCalls, cur_.triangles, cur_.uniqueTextures,
                scene3dActive_ ? 1 : 0, skipRenderRemaining_, static_cast<int>(recorded_.size()));
            std::fclose(fp);
        }
    }

    lastFrame_ = cur_;

    // Rolling graph history
    histFrameMs_[histPos_] = static_cast<float>(cur_.frameMs);
    histGpuMs_[histPos_] = (cur_.gpuMs >= 0.0) ? static_cast<float>(cur_.gpuMs) : 0.0f;
    histDcs_[histPos_] = static_cast<float>(cur_.drawCalls);
    histPos_ = (histPos_ + 1) % kHistoryLen;

    bool shouldExit = false;
    if (recording_ && scene3dActive_) {
        if (skipRenderRemaining_ > 0) {
            cpuProf_.onFrameEnd(false);
            skipRenderRemaining_--;
            if (skipRenderRemaining_ == 0) {
                FastForward::deactivate();
                std::string logPath = cfg_.outDir + "\\prbench.log";
                if (std::FILE* fp = std::fopen(logPath.c_str(), "ab")) {
                    std::fprintf(fp, "[prbench] fast-forward done at frame=%d t=%.1fs -> warmup=%d\n",
                        cur_.frameIndex, cur_.elapsedSec, warmupRemaining_);
                    std::fclose(fp);
                }
                if (cfg_.cpuProfile) {
                    cpuProf_.ensureHooksInstalled();
                    if (warmupRemaining_ == 0) {
                        cpuProf_.setSamplingActive(true);
                    }
                }
            }
        } else if (warmupRemaining_ > 0) {
            cpuProf_.onFrameEnd(false);
            warmupRemaining_--;
            writePhaseHeartbeat(cfg_.outDir, "warmup",
                                cfg_.warmupFrames - warmupRemaining_, cfg_.warmupFrames,
                                warmupRemaining_ == 0);
            if (cfg_.cpuProfile && warmupRemaining_ == 0) {
                cpuProf_.ensureHooksInstalled();
                cpuProf_.setSamplingActive(true);
            }
        } else {
            if (recorded_.empty()) {
                recordStartEpochMs_ = currentUnixEpochMs();
                writePhaseHeartbeat(cfg_.outDir, "recording", 0, cfg_.maxFrames, true);
            }
            const size_t recIdx = recorded_.size();
            if (recIdx == 0 || (recIdx % 30u) == 0) {
                ProcessMemSample ms = sampleProcessMemory();
                if (ms.workingSetMb > peakWorkingSetMb_) peakWorkingSetMb_ = ms.workingSetMb;
                if (ms.privateMb > peakPrivateMb_) peakPrivateMb_ = ms.privateMb;
                if (ms.freeVaMb > 0.0 && (minFreeVaMb_ < 0.0 || ms.freeVaMb < minFreeVaMb_)) {
                    minFreeVaMb_ = ms.freeVaMb;
                }
                writePhaseHeartbeat(cfg_.outDir, "recording",
                                    static_cast<int>(recIdx), cfg_.maxFrames, false);
            }
            if (gameHwnd_ && (recIdx == 0 || (recIdx & 3u) == 0 ||
                              (cfg_.maxFrames > 0 && static_cast<int>(recIdx) + 1 >= cfg_.maxFrames))) {
                HWND fg = GetForegroundWindow();
                bool isFg = (fg == gameHwnd_) || (fg != nullptr && GetAncestor(fg, GA_ROOT) == gameHwnd_);
                bool focusedNow = isFg && !IsIconic(gameHwnd_);
                if (lastRecordedFocused_ >= 0 && (lastRecordedFocused_ != 0) != focusedNow) {
                    recordedFocusTransitions_++;
                }
                lastRecordedFocused_ = focusedNow ? 1 : 0;
            }
            if (lastRecordedFocused_ == 0) {
                recordedUnfocusedFrames_++;
            }
            cpuProf_.onFrameEnd(true, cur_.frameIndex, cur_.frameMs);
            recorded_.push_back(cur_);
            for (const auto& kv : shaderMap_) {
                const ShaderStats& st = kv.second;
                ShaderHashPairKey hk{st.vsHash, st.psHash};
                ShaderAccum& acc = recShaderTotals_[hk];
                if (acc.subsystem.empty()) {
                    acc.vsHash = st.vsHash;
                    acc.psHash = st.psHash;
                    const ShaderMeta* vsm = nullptr;
                    const ShaderMeta* psm = nullptr;
                    if (st.vs != 0) {
                        auto it = vsMeta_.find(st.vs);
                        if (it != vsMeta_.end()) vsm = &it->second;
                    }
                    if (st.ps != 0) {
                        auto it = psMeta_.find(st.ps);
                        if (it != psMeta_.end()) psm = &it->second;
                    }
                    acc.subsystem = classifyShaderPair(vsm, psm);
                    acc.hint = combineShaderHints(vsm, psm);
                }
                acc.drawCalls += st.drawCalls;
                acc.triangles += st.triangles;
            }
            for (const auto& kv : passMap_) {
                const PassStats& ps = kv.second;
                PassClassKey pk{ps.isBackBuffer, ps.width, ps.height};
                PassAccum& acc = recPassTotals_[pk];
                acc.isBackBuffer = ps.isBackBuffer;
                acc.width = ps.width;
                acc.height = ps.height;
                acc.drawCalls += ps.drawCalls;
                acc.triangles += ps.triangles;
            }
            if (cfg_.maxFrames > 0 && static_cast<int>(recorded_.size()) >= cfg_.maxFrames) {
                writePhaseHeartbeat(cfg_.outDir, "finished", static_cast<int>(recorded_.size()), cfg_.maxFrames, true);
                stopAndFlush();
                shouldExit = true;
            }
        }
    } else {
        cpuProf_.onFrameEnd(false);
    }

    // Reset per-frame accumulators
    cur_ = FrameRecord{};
    uniqueTex_.clear();
    passMap_.clear();
    shaderMap_.clear();
    frameTimerStarted_ = false;
    return shouldExit;
}

void MetricsTracker::onFastForwardSkippedFrame() {
    if (!recording_ || !scene3dActive_ || skipRenderRemaining_ <= 0) return;
    int fidx = totalFrames_++;
    skipRenderRemaining_--;

    if ((fidx % 600) == 0 || skipRenderRemaining_ == 0) {
        writePhaseHeartbeat(cfg_.outDir, "fast_forward",
                            cfg_.skipRenderFrames - skipRenderRemaining_,
                            cfg_.skipRenderFrames,
                            skipRenderRemaining_ == 0);
    }

    if ((fidx % 2400) == 0 || skipRenderRemaining_ == 0) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        double elapsedSec = static_cast<double>(now.QuadPart - startQpc_) / static_cast<double>(qpcFreq_);
        std::string logPath = cfg_.outDir + "\\prbench.log";
        if (std::FILE* fp = std::fopen(logPath.c_str(), "ab")) {
            if (skipRenderRemaining_ == 0) {
                std::fprintf(fp, "[prbench] fast-forward done at frame=%d t=%.1fs -> warmup=%d (L%d skipped=%d)\n",
                    fidx, elapsedSec, warmupRemaining_, FastForward::level(), FastForward::skippedRenderCount());
            } else {
                std::fprintf(fp, "[prbench] frame=%d t=%.1fs [L%d-FF] ff=%d\n",
                    fidx, elapsedSec, FastForward::level(), skipRenderRemaining_);
            }
            std::fclose(fp);
        }
        if (skipRenderRemaining_ == 0) {
            lastPresentQpc_ = now.QuadPart;
        }
    }

    if (skipRenderRemaining_ == 0) {
        FastForward::deactivate();
        if (cfg_.cpuProfile) {
            cpuProf_.ensureHooksInstalled();
            if (warmupRemaining_ == 0) {
                cpuProf_.setSamplingActive(true);
            }
        }
    }
}

bool MetricsTracker::shouldAutoScreenshotThisFrame() const {
    if (!recording_ || !scene3dActive_ || warmupRemaining_ > 0) return false;
    int nextRecIdx = static_cast<int>(recorded_.size()) + 1;
    for (int f : cfg_.screenshotFrames) {
        if (f == nextRecIdx) return true;
    }
    return false;
}

void MetricsTracker::onPresentError() {
    if (recording_ && scene3dActive_ && skipRenderRemaining_ == 0 && warmupRemaining_ == 0) {
        recordedPresentErrors_++;
    }
}

void MetricsTracker::startRecording() {
    recorded_.clear();
    recorded_.reserve(4096);
    recShaderTotals_.clear();
    recPassTotals_.clear();
    cpuProf_.resetRecorded();
    recordStartEpochMs_ = 0;
    recordEndEpochMs_ = 0;
    recordedUnfocusedFrames_ = 0;
    recordedFocusTransitions_ = 0;
    recordedPresentErrors_ = 0;
    lastRecordedFocused_ = -1;
    skipRenderRemaining_ = cfg_.skipRenderFrames;
    warmupRemaining_ = cfg_.warmupFrames;
    recording_ = true;
    flushed_ = false;
    if (cfg_.cpuProfile && scene3dActive_ && skipRenderRemaining_ == 0 && warmupRemaining_ == 0) {
        cpuProf_.ensureHooksInstalled();
        cpuProf_.setSamplingActive(true);
    }
}

void MetricsTracker::stopAndFlush() {
    FastForward::deactivate();
    recording_ = false;
    cpuProf_.setSamplingActive(false);
    if (flushed_ || recorded_.empty()) return;
    flushed_ = true;
    recordEndEpochMs_ = currentUnixEpochMs();

    ensureOutDir();
    std::string csvPath = cfg_.outDir + "\\prbench_frames.csv";
    std::string jsonPath = cfg_.outDir + "\\prbench_summary.json";
    writeCsv(csvPath, recorded_);
    if (cpuProf_.isEnabled()) {
        cpuProf_.writePerFrameCsv(cfg_.outDir + "\\prbench_cpu_frames.csv");
    }
    SummaryStats summary = computeSummary(recorded_);
    writeSummaryJson(jsonPath, summary);
}

bool MetricsTracker::writeSnapshot(const std::string& tag) const {
    ensureOutDir();
    std::vector<FrameRecord> one{lastFrame_};
    SummaryStats s = computeSummary(one);
    std::string path = cfg_.outDir + "\\snapshot_" + tag + ".json";
    writeSummaryJson(path, s);
    return true;
}

bool MetricsTracker::loadBaselineJson(const std::string& path) {
    std::ifstream ifs(path);
    if (!ifs) return false;
    std::stringstream buf;
    buf << ifs.rdbuf();
    std::string json = buf.str();

    BaselineMetrics b;
    extractJsonString(json, "label", b.label);
    bool ok = extractJsonDouble(json, "avg_fps", b.avgFps);
    extractJsonDouble(json, "p1_low_fps", b.p1LowFps);
    extractJsonDouble(json, "avg_frame_ms", b.avgFrameMs);
    extractJsonDouble(json, "avg_cpu_submit_ms", b.avgCpuMs);
    extractJsonDouble(json, "avg_gpu_ms", b.avgGpuMs);
    extractJsonDouble(json, "avg_draw_calls", b.avgDrawCalls);
    extractJsonDouble(json, "avg_triangles", b.avgTriangles);
    extractJsonDouble(json, "avg_tris_per_dc", b.avgTrisPerDc);
    extractJsonDouble(json, "avg_unique_textures", b.avgUniqueTex);
    extractJsonDouble(json, "avg_shader_switches", b.avgShaderSwitches);
    b.loaded = ok;
    if (ok) baseline_ = b;
    return ok;
}

SummaryStats MetricsTracker::computeSummary(const std::vector<FrameRecord>& frames) const {
    SummaryStats s;
    if (frames.empty()) return s;
    s.frames = static_cast<int>(frames.size());

    std::vector<double> fms;
    fms.reserve(frames.size());
    double sumMs = 0.0, sumCpu = 0.0, sumGpu = 0.0;
    int gpuCount = 0;
    double sumDc = 0.0, maxDc = 0.0, sumTri = 0.0, sumTpd = 0.0;
    double sumUTex = 0.0, sumTex = 0.0, sumSh = 0.0, sumRs = 0.0;
    double sumOffDc = 0.0, sumBbDc = 0.0;

    for (const auto& f : frames) {
        fms.push_back(f.frameMs);
        sumMs += f.frameMs;
        sumCpu += f.cpuSubmitMs;
        if (f.gpuMs >= 0.0) { sumGpu += f.gpuMs; gpuCount++; }
        sumDc += f.drawCalls;
        if (f.drawCalls > maxDc) maxDc = f.drawCalls;
        sumTri += f.triangles;
        sumTpd += f.trisPerDc;
        sumUTex += f.uniqueTextures;
        sumTex += f.texBinds;
        sumSh += (f.vsSwitches + f.psSwitches);
        sumRs += f.rsChanges;
        sumOffDc += f.offscreenDcs;
        sumBbDc += f.backbufferDcs;
    }

    std::sort(fms.begin(), fms.end());
    double n = static_cast<double>(frames.size());
    s.totalSec = sumMs / 1000.0;
    s.avgFrameMs = sumMs / n;
    s.medianFrameMs = percentileSorted(fms, 0.50);
    s.p95FrameMs = percentileSorted(fms, 0.95);
    s.p99FrameMs = percentileSorted(fms, 0.99);
    s.minFrameMs = fms.front();
    s.maxFrameMs = fms.back();
    s.avgFps = (s.avgFrameMs > 0.0001) ? (1000.0 / s.avgFrameMs) : 0.0;

    double p99 = percentileSorted(fms, 0.99);
    double p999 = percentileSorted(fms, 0.999);
    s.p1LowFps = (p99 > 0.0001) ? (1000.0 / p99) : 0.0;
    s.p01LowFps = (p999 > 0.0001) ? (1000.0 / p999) : 0.0;

    s.avgCpuSubmitMs = sumCpu / n;
    s.avgGpuMs = (gpuCount > 0) ? (sumGpu / static_cast<double>(gpuCount)) : -1.0;
    s.avgDrawCalls = sumDc / n;
    s.maxDrawCalls = maxDc;
    s.avgTriangles = sumTri / n;
    s.avgTrisPerDc = sumTpd / n;
    s.avgUniqueTex = sumUTex / n;
    s.avgTexBinds = sumTex / n;
    s.avgShaderSwitches = sumSh / n;
    s.avgRsChanges = sumRs / n;
    s.avgOffscreenDcs = sumOffDc / n;
    s.avgBackbufferDcs = sumBbDc / n;
    s.createdTexMb = createdTexBytesMb();
    s.createdGeomMb = createdGeomBytesMb();
    return s;
}

void MetricsTracker::ensureOutDir() const {
    createDirRecursive(cfg_.outDir);
}

void MetricsTracker::writeCsv(const std::string& path, const std::vector<FrameRecord>& frames) const {
    std::FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return;
    std::fprintf(fp,
        "frame,elapsed_s,frame_ms,fps,cpu_submit_ms,gpu_ms,"
        "draw_calls,dip_calls,dp_calls,triangles,vertices,tris_per_dc,"
        "vs_switches,ps_switches,rt_switches,tex_binds,unique_textures,rs_changes,"
        "offscreen_passes,offscreen_dcs,backbuffer_dcs,avail_tex_mb,created_tex_mb,created_geom_mb\n");
    for (const auto& f : frames) {
        std::fprintf(fp,
            "%d,%.4f,%.4f,%.2f,%.4f,%.4f,"
            "%u,%u,%u,%u,%u,%.2f,"
            "%u,%u,%u,%u,%u,%u,"
            "%u,%u,%u,%.1f,%.1f,%.1f\n",
            f.frameIndex, f.elapsedSec, f.frameMs, f.fps, f.cpuSubmitMs, f.gpuMs,
            f.drawCalls, f.dipCalls, f.dpCalls, f.triangles, f.vertices, f.trisPerDc,
            f.vsSwitches, f.psSwitches, f.rtSwitches, f.texBinds, f.uniqueTextures, f.rsChanges,
            f.offscreenPasses, f.offscreenDcs, f.backbufferDcs,
            f.availTexMb, f.createdTexMb, f.createdGeomMb);
    }
    std::fclose(fp);
}

void MetricsTracker::writeSummaryJson(const std::string& path, const SummaryStats& s) const {
    std::FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) return;
    std::fprintf(fp,
        "{\n"
        "  \"label\": \"%s\",\n"
        "  \"frames\": %d,\n"
        "  \"total_sec\": %.3f,\n"
        "  \"avg_fps\": %.2f,\n"
        "  \"p1_low_fps\": %.2f,\n"
        "  \"p01_low_fps\": %.2f,\n"
        "  \"avg_frame_ms\": %.3f,\n"
        "  \"median_frame_ms\": %.3f,\n"
        "  \"p95_frame_ms\": %.3f,\n"
        "  \"p99_frame_ms\": %.3f,\n"
        "  \"min_frame_ms\": %.3f,\n"
        "  \"max_frame_ms\": %.3f,\n"
        "  \"avg_cpu_submit_ms\": %.3f,\n"
        "  \"avg_gpu_ms\": %.3f,\n"
        "  \"avg_draw_calls\": %.1f,\n"
        "  \"max_draw_calls\": %.1f,\n"
        "  \"avg_triangles\": %.1f,\n"
        "  \"avg_tris_per_dc\": %.2f,\n"
        "  \"avg_unique_textures\": %.1f,\n"
        "  \"avg_tex_binds\": %.1f,\n"
        "  \"avg_shader_switches\": %.1f,\n"
        "  \"avg_rs_changes\": %.1f,\n"
        "  \"avg_offscreen_dcs\": %.1f,\n"
        "  \"avg_backbuffer_dcs\": %.1f,\n"
        "  \"created_tex_mb\": %.1f,\n"
        "  \"created_geom_mb\": %.1f,\n"
        "  \"record_start_epoch_ms\": %llu,\n"
        "  \"record_end_epoch_ms\": %llu,\n"
        "  \"unfocused_frames\": %u,\n"
        "  \"focus_transitions\": %u,\n"
        "  \"present_errors\": %u,\n"
        "  \"assert_count\": %u,\n"
        "  \"device_reset_errors\": %u,\n"
        "  \"gpu_queries_supported\": %s,\n"
        "  \"peak_working_set_mb\": %.1f,\n"
        "  \"peak_private_mb\": %.1f,\n"
        "  \"min_free_va_mb\": %.1f,\n",
        cfg_.runLabel.c_str(),
        s.frames, s.totalSec,
        s.avgFps, s.p1LowFps, s.p01LowFps,
        s.avgFrameMs, s.medianFrameMs, s.p95FrameMs, s.p99FrameMs, s.minFrameMs, s.maxFrameMs,
        s.avgCpuSubmitMs, s.avgGpuMs,
        s.avgDrawCalls, s.maxDrawCalls, s.avgTriangles, s.avgTrisPerDc,
        s.avgUniqueTex, s.avgTexBinds, s.avgShaderSwitches, s.avgRsChanges,
        s.avgOffscreenDcs, s.avgBackbufferDcs,
        s.createdTexMb, s.createdGeomMb,
        static_cast<unsigned long long>(recordStartEpochMs_),
        static_cast<unsigned long long>(recordEndEpochMs_),
        recordedUnfocusedFrames_,
        recordedFocusTransitions_,
        recordedPresentErrors_,
        getAssertCount(),
        deviceResetErrors_,
        queriesSupported_ ? "true" : "false",
        peakWorkingSetMb_,
        peakPrivateMb_,
        minFreeVaMb_);

    const double invFrames = (s.frames > 0) ? (1.0 / static_cast<double>(s.frames)) : 1.0;

    // Emit per-render-target pass breakdown
    std::vector<PassAccum> passes;
    passes.reserve(recPassTotals_.size());
    for (const auto& kv : recPassTotals_) passes.push_back(kv.second);
    std::sort(passes.begin(), passes.end(), [](const PassAccum& a, const PassAccum& b) {
        if (a.isBackBuffer != b.isBackBuffer) return a.isBackBuffer;
        return a.drawCalls > b.drawCalls;
    });
    std::fprintf(fp, "  \"render_passes\": [\n");
    for (size_t i = 0; i < passes.size(); ++i) {
        const auto& p = passes[i];
        std::fprintf(fp,
            "    {\"is_backbuffer\": %s, \"width\": %u, \"height\": %u, \"avg_draw_calls\": %.1f, \"avg_triangles\": %.1f}%s\n",
            p.isBackBuffer ? "true" : "false",
            p.width, p.height,
            static_cast<double>(p.drawCalls) * invFrames,
            static_cast<double>(p.triangles) * invFrames,
            (i + 1 < passes.size()) ? "," : "");
    }
    std::fprintf(fp, "  ],\n");

    // Emit rolled-up per-subsystem draw-call & triangle breakdown (from D3D9 CTAB tagging)
    struct SubsysAccum {
        std::string name;
        uint64_t drawCalls = 0;
        uint64_t triangles = 0;
    };
    std::unordered_map<std::string, SubsysAccum> subsysMap;
    for (const auto& kv : recShaderTotals_) {
        const ShaderAccum& sh = kv.second;
        const std::string& tag = sh.subsystem.empty() ? std::string("Unknown") : sh.subsystem;
        SubsysAccum& sa = subsysMap[tag];
        if (sa.name.empty()) sa.name = tag;
        sa.drawCalls += sh.drawCalls;
        sa.triangles += sh.triangles;
    }
    std::vector<SubsysAccum> subsystems;
    subsystems.reserve(subsysMap.size());
    for (const auto& kv : subsysMap) subsystems.push_back(kv.second);
    std::sort(subsystems.begin(), subsystems.end(), [](const SubsysAccum& a, const SubsysAccum& b) {
        return a.drawCalls > b.drawCalls;
    });
    std::fprintf(fp, "  \"subsystems\": [\n");
    for (size_t i = 0; i < subsystems.size(); ++i) {
        const auto& sa = subsystems[i];
        double avgDc = static_cast<double>(sa.drawCalls) * invFrames;
        double avgTri = static_cast<double>(sa.triangles) * invFrames;
        double dcPct = (s.avgDrawCalls > 0.0) ? (100.0 * avgDc / s.avgDrawCalls) : 0.0;
        std::fprintf(fp,
            "    {\"subsystem\": \"%s\", \"avg_draw_calls\": %.1f, \"avg_triangles\": %.1f, \"dc_pct\": %.1f}%s\n",
            escapeJsonStr(sa.name).c_str(),
            avgDc, avgTri, dcPct,
            (i + 1 < subsystems.size()) ? "," : "");
    }
    std::fprintf(fp, "  ],\n");

    // Emit top 16 (vs_hash, ps_hash) shader pairs with CTAB subsystem & sampler hints
    std::vector<ShaderAccum> shaders;
    shaders.reserve(recShaderTotals_.size());
    for (const auto& kv : recShaderTotals_) shaders.push_back(kv.second);
    std::sort(shaders.begin(), shaders.end(), [](const ShaderAccum& a, const ShaderAccum& b) {
        return a.drawCalls > b.drawCalls;
    });
    if (shaders.size() > 16) shaders.resize(16);
    std::fprintf(fp, "  \"top_shaders\": [\n");
    for (size_t i = 0; i < shaders.size(); ++i) {
        const auto& sh = shaders[i];
        double avgDc = static_cast<double>(sh.drawCalls) * invFrames;
        double avgTri = static_cast<double>(sh.triangles) * invFrames;
        double dcPct = (s.avgDrawCalls > 0.0) ? (100.0 * avgDc / s.avgDrawCalls) : 0.0;
        std::fprintf(fp,
            "    {\"vs_hash\": \"%016llx\", \"ps_hash\": \"%016llx\", \"subsystem\": \"%s\", \"hint\": \"%s\", \"avg_draw_calls\": %.1f, \"avg_triangles\": %.1f, \"dc_pct\": %.1f}%s\n",
            static_cast<unsigned long long>(sh.vsHash),
            static_cast<unsigned long long>(sh.psHash),
            escapeJsonStr(sh.subsystem.empty() ? std::string("Unknown") : sh.subsystem).c_str(),
            escapeJsonStr(sh.hint).c_str(),
            avgDc, avgTri, dcPct,
            (i + 1 < shaders.size()) ? "," : "");
    }
    std::fprintf(fp, "  ]");

    // Emit optional per-subsystem CPU profile breakdown (when PRBENCH_CPU_PROFILE=1)
    auto cpuReport = cpuProf_.buildReport(s.frames);
    if (!cpuReport.empty()) {
        // Roll up self ms by category
        struct CatAccum {
            std::string name;
            double selfMs = 0.0;
        };
        std::unordered_map<std::string, CatAccum> catMap;
        double sumSelfMs = 0.0;
        for (const auto& r : cpuReport) {
            sumSelfMs += r.avgSelfMs;
            CatAccum& ca = catMap[r.category];
            if (ca.name.empty()) ca.name = r.category;
            ca.selfMs += r.avgSelfMs;
        }
        double unattrMs = std::max(0.0, s.avgFrameMs - sumSelfMs);
        std::vector<CatAccum> cats;
        cats.reserve(catMap.size() + 1);
        for (const auto& kv : catMap) cats.push_back(kv.second);
        cats.push_back(CatAccum{"Unattributed", unattrMs});
        std::sort(cats.begin(), cats.end(), [](const CatAccum& a, const CatAccum& b) {
            return a.selfMs > b.selfMs;
        });

        std::fprintf(fp, ",\n  \"cpu_hooks_installed\": %d,\n  \"cpu_categories\": [\n", cpuProf_.installedHookCount());
        for (size_t i = 0; i < cats.size(); ++i) {
            double pct = (s.avgFrameMs > 0.0001) ? (100.0 * cats[i].selfMs / s.avgFrameMs) : 0.0;
            std::fprintf(fp,
                "    {\"category\": \"%s\", \"avg_ms\": %.4f, \"frame_pct\": %.1f}%s\n",
                escapeJsonStr(cats[i].name).c_str(),
                cats[i].selfMs, pct,
                (i + 1 < cats.size()) ? "," : "");
        }
        std::fprintf(fp, "  ],\n  \"cpu_subsystems\": [\n");
        for (size_t i = 0; i < cpuReport.size(); ++i) {
            const auto& r = cpuReport[i];
            double selfPct = (s.avgFrameMs > 0.0001) ? (100.0 * r.avgSelfMs / s.avgFrameMs) : 0.0;
            double inclPct = (s.avgFrameMs > 0.0001) ? (100.0 * r.avgInclMs / s.avgFrameMs) : 0.0;
            std::fprintf(fp,
                "    {\"name\": \"%s\", \"category\": \"%s\", \"avg_self_ms\": %.4f, \"self_pct\": %.1f, "
                "\"avg_incl_ms\": %.4f, \"incl_pct\": %.1f, \"max_frame_self_ms\": %.3f, \"max_frame_incl_ms\": %.3f, "
                "\"avg_ms_per_call\": %.4f, \"calls_per_frame\": %.3f, \"total_calls\": %llu}%s\n",
                escapeJsonStr(r.name).c_str(),
                escapeJsonStr(r.category).c_str(),
                r.avgSelfMs, selfPct,
                r.avgInclMs, inclPct,
                r.maxFrameSelfMs, r.maxFrameInclMs,
                r.avgMsPerCall, r.callsPerFrame,
                static_cast<unsigned long long>(r.totalCalls),
                (i + 1 < cpuReport.size()) ? "," : "");
        }
        std::fprintf(fp, "  ]\n}\n");
    } else {
        std::fprintf(fp, "\n}\n");
    }
    std::fclose(fp);
}

} // namespace prbench
