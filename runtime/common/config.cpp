#include "config.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif
#include <windows.h>
#include "diag.h"
#endif

namespace propti {

namespace {

std::string trim(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool parseBool(const std::string& v) {
    std::string lv = lower(trim(v));
    return lv == "1" || lv == "true" || lv == "yes" || lv == "on";
}

void applyKeyValue(Config& cfg, const std::string& rawKey, const std::string& rawVal) {
    std::string k = lower(trim(rawKey));
    std::string v = trim(rawVal);
    if (k.empty()) return;

    if (k == "enabled" || k == "enable") cfg.enabled = parseBool(v);
    else if (k == "log") cfg.logEnabled = parseBool(v);
    else if (k == "profile" || k == "profile_enabled") cfg.profileEnabled = parseBool(v);
    else if (k == "shader_diag") cfg.shaderDiag = parseBool(v);
    else if (k == "crash_dumps" || k == "crash_dump") cfg.crashDumps = parseBool(v);
    else if (k == "allow_unverified") cfg.allowUnverified = parseBool(v);
    else if (k == "status_overlay") {
        std::string lv = lower(trim(v));
        if (lv == "0" || lv == "off" || lv == "false" || lv == "no" || lv == "none" || lv == "disabled") {
            cfg.statusOverlay = 0;
        } else if (lv == "1" || lv == "menu" || lv == "default" || lv == "true" || lv == "on") {
            cfg.statusOverlay = 1;
        } else if (lv == "2" || lv == "always") {
            cfg.statusOverlay = 2;
        }
    }
    else if (k == "check_updates" || k == "update_check") cfg.checkUpdates = parseBool(v);
    else if (k == "cull" || k == "cull_prep" || k == "1a") cfg.optCullPrep = parseBool(v);
    else if (k == "sim" || k == "sim_opt" || k == "w5") cfg.optSimOpt = parseBool(v);
    else if (k == "light_fast" || k == "1b_light") cfg.optLightFast = parseBool(v);
    else if (k == "rashader" || k == "1c") cfg.optRaShader = parseBool(v);
    else if (k == "instancing" || k == "hw_instancing" || k == "1f") cfg.optInstancing = parseBool(v);
    else if (k == "terrain" || k == "terrain_opt" || k == "w8_terrain") cfg.optTerrain = parseBool(v);
    else if (k == "hud_render" || k == "fast_hud_render" || k == "w8_hud") cfg.optFastHudRender = parseBool(v);
    else if (k == "mt_cull" || k == "2a") cfg.mtCullPrep = parseBool(v);
    else if (k == "mt_enqueue" || k == "2b") cfg.mtEnqueue = parseBool(v);
    else if (k == "mt_overlap" || k == "2c") cfg.mtOverlap = parseBool(v);
    else if (k == "mt_overgrowth" || k == "2d") cfg.mtOverGrowth = parseBool(v);
    else if (k == "fast_gamespy_check" || k == "gamespy_fast" || k == "l1") cfg.optFastGameSpy = parseBool(v);
    else if (k == "skip_first_shader_reload" || k == "l2a") cfg.optSkipFirstShaderReload = parseBool(v);
    else if (k == "single_read_cfx" || k == "l2b") cfg.optSingleReadCfx = parseBool(v);
    else if (k == "deferred_shaders" || k == "l2c") cfg.optDeferredShaders = parseBool(v);
    else if (k == "fast_archive_index" || k == "l5") cfg.optFastArchiveIndex = parseBool(v);
    else if (k == "fast_console" || k == "l6") cfg.optFastConsole = parseBool(v);
    else if (k == "tex_prefetch" || k == "l7") cfg.optTexPrefetch = parseBool(v);
    else if (k == "fast_hud_init" || k == "l8") cfg.optFastHudInit = parseBool(v);
    else if (k == "fast_cpu_probe" || k == "l9") cfg.optFastCpuProbe = parseBool(v);
    else if (k == "shader_fx_cache" || k == "l10") cfg.optShaderFxCache = parseBool(v);
    else if (k == "fast_ui_tex_load" || k == "l11") cfg.optFastUiTexLoad = parseBool(v);
    else if (k == "throttle_shader_load_ui" || k == "l12") cfg.optThrottleShaderLoadUi = parseBool(v);
    else if (k == "fast_disconnect" || k == "d1") cfg.optFastDisconnect = parseBool(v);
    else if (k == "skip_geom_preload" || k == "geom_preload_skip") cfg.optSkipGeomPreload = parseBool(v);
    else if (k == "sound_obstruction_cache" || k == "snd_occ_cache") cfg.optSoundObstructionCache = parseBool(v);
    else if (k == "reclaim_memory" || k == "va_reclaim") cfg.optReclaimMemory = parseBool(v);
    else if (k == "default_pool_textures" || k == "va_default_pool") {
        std::string lv = lower(trim(v));
        if (lv == "2" || lv == "force" || lv == "always") {
            cfg.optDefaultPoolTextures = 2;
        } else if (lv == "1" || lv == "auto" || lv == "true" || lv == "yes" || lv == "on") {
            cfg.optDefaultPoolTextures = 1;
        } else if (lv == "0" || lv == "off" || lv == "false" || lv == "no" || lv == "disabled") {
            cfg.optDefaultPoolTextures = 0;
        }
    }
    else if (k == "smooth_lod" || k == "lod_fade") cfg.optSmoothLod = parseBool(v);
    else if (k == "smooth_lod_ms" || k == "lod_fade_ms") {
        errno = 0;
        char* end = nullptr;
        long n = std::strtol(v.c_str(), &end, 10);
        if (end != v.c_str() && *end == '\0' && errno == 0) {
            cfg.smoothLodMs = static_cast<int>(std::clamp(n, 50L, 2000L));
        }
    }
    else if (k == "terrain_detail_lod" || k == "smooth_terrain_lod") cfg.optTerrainDetailLod = parseBool(v);
    else if (k == "lod_scale" || k == "lod_dist_scale") {
        errno = 0;
        char* end = nullptr;
        float f = std::strtof(v.c_str(), &end);
        if (end != v.c_str() && *end == '\0' && errno == 0 && f > 0.0f) {
            cfg.lodScale = std::clamp(f, 0.5f, 4.0f);
        }
    }
    else if (k == "threads" || k == "workers") {
        errno = 0;
        char* end = nullptr;
        long n = std::strtol(v.c_str(), &end, 10);
        if (end != v.c_str() && *end == '\0' && errno == 0) {
            cfg.workerThreads = static_cast<int>(std::clamp(n, 0L, 16L));
        }
    }
}

void parseFlagString(Config& cfg, const char* flags) {
    if (!flags || !flags[0]) return;
    std::string s(flags);
    size_t pos = 0;
    while (pos < s.size()) {
        size_t sep = s.find_first_of(",;", pos);
        std::string tok = (sep == std::string::npos) ? s.substr(pos) : s.substr(pos, sep - pos);
        size_t eq = tok.find('=');
        if (eq != std::string::npos) {
            applyKeyValue(cfg, tok.substr(0, eq), tok.substr(eq + 1));
        }
        if (sep == std::string::npos) break;
        pos = sep + 1;
    }
}

bool readLine(std::FILE* fp, std::string& out) {
    out.clear();
    char buf[512];
    bool gotAny = false;
    while (std::fgets(buf, sizeof(buf), fp)) {
        gotAny = true;
        out.append(buf);
        if (!out.empty() && out.back() == '\n') break;
    }
    return gotAny;
}

void parseIniFile(Config& cfg, const char* iniPath) {
    if (!iniPath || !iniPath[0]) return;
#ifdef _WIN32
    std::FILE* fp = prdiag::fopenUtf8(iniPath, L"rb");
#else
    std::FILE* fp = std::fopen(iniPath, "rb");
#endif
    if (!fp) return;
    bool firstLine = true;
    std::string line;
    while (readLine(fp, line)) {
        if (firstLine) {
            firstLine = false;
            if (line.size() >= 3 &&
                static_cast<unsigned char>(line[0]) == 0xEF &&
                static_cast<unsigned char>(line[1]) == 0xBB &&
                static_cast<unsigned char>(line[2]) == 0xBF) {
                line.erase(0, 3);
            }
        }
        size_t comment = line.find_first_of(";#");
        if (comment != std::string::npos) line.resize(comment);
        std::string s = trim(line);
        if (s.empty() || s[0] == '[') continue;
        size_t eq = s.find('=');
        if (eq != std::string::npos) {
            applyKeyValue(cfg, s.substr(0, eq), s.substr(eq + 1));
        }
    }
    std::fclose(fp);
}

} // namespace

CpuTopology detectCpuTopology() {
    static const CpuTopology cached = []() -> CpuTopology {
        CpuTopology topo{};
#ifdef _WIN32
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        const int logical = std::max(1, static_cast<int>(si.dwNumberOfProcessors));
        topo.logicalCores = logical;

        int physical = 0;
        DWORD bufLen = 0;
        GetLogicalProcessorInformation(nullptr, &bufLen);
        if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && bufLen > 0) {
            std::vector<uint8_t> buf(bufLen);
            auto* info = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION*>(buf.data());
            if (GetLogicalProcessorInformation(info, &bufLen)) {
                const size_t count = bufLen / sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION);
                for (size_t i = 0; i < count; ++i) {
                    if (info[i].Relationship == RelationProcessorCore) {
                        ++physical;
                    }
                }
            }
        }
        topo.physicalCores = (physical > 0) ? std::min(physical, logical) : logical;
#endif
        return topo;
    }();
    return cached;
}

int resolvePoolWorkerThreads(int configured, const CpuTopology& topo) {
    if (configured > 0) {
        return std::clamp(configured, 1, 16);
    }
    const int phys = (topo.physicalCores > 0) ? topo.physicalCores : std::max(1, topo.logicalCores);
    return std::clamp(phys - 1, 0, 4);
}

int resolvePrefetchWorkerThreads(int configured, const CpuTopology& topo) {
    if (configured > 0) {
        return std::clamp(configured, 1, 6);
    }
    const int phys = (topo.physicalCores > 0) ? topo.physicalCores : std::max(1, topo.logicalCores);
    return std::clamp(phys, 1, 4);
}

Config loadConfig(const char* iniPath) {
    Config cfg;
    parseIniFile(cfg, iniPath);
    parseFlagString(cfg, std::getenv("PR_OPTI_FLAGS"));
    return cfg;
}

} // namespace propti
