#include "qol_config.h"
#include "diag.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace prqol {

namespace {

std::string trim(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool parseBool(const std::string& v) {
    std::string l = toLower(trim(v));
    return l == "1" || l == "true" || l == "yes" || l == "on";
}

int parseInt(const std::string& v, int fallback) {
    std::string t = trim(v);
    if (t.empty()) return fallback;
    char* end = nullptr;
    long val = std::strtol(t.c_str(), &end, 10);
    if (end == t.c_str()) return fallback;
    return static_cast<int>(val);
}

float parseFloat(const std::string& v, float fallback) {
    std::string t = trim(v);
    if (t.empty()) return fallback;
    char* end = nullptr;
    float val = std::strtof(t.c_str(), &end);
    if (end == t.c_str() || !std::isfinite(val)) return fallback;
    return val;
}

int parseVirtualKey(const std::string& v, int fallback) {
    std::string l = toLower(trim(v));
    if (l.empty() || l == "0" || l == "none" || l == "off" || l == "disabled") return 0;
    if (l == "pause" || l == "break") return 0x13;
    if (l == "scrolllock" || l == "scroll") return 0x91;
    if (l == "insert" || l == "ins") return 0x2D;
    if (l == "delete" || l == "del") return 0x2E;
    if (l == "home") return 0x24;
    if (l == "end") return 0x23;
    if (l == "pageup" || l == "pgup") return 0x21;
    if (l == "pagedown" || l == "pgdn") return 0x22;
    if (l == "numpadminus" || l == "num-" || l == "subtract") return 0x6D;
    if (l == "numpadplus" || l == "num+" || l == "add") return 0x6B;
    if (l == "numpadmul" || l == "num*" || l == "multiply") return 0x6A;
    if (l == "numpaddiv" || l == "num/" || l == "divide") return 0x6F;
    if (l.size() >= 2 && l[0] == 'f') {
        char* end = nullptr;
        long fn = std::strtol(l.c_str() + 1, &end, 10);
        if (end != l.c_str() + 1 && *end == '\0' && fn >= 1 && fn <= 24) {
            return static_cast<int>(0x70 + (fn - 1));
        }
    }
    char* end = nullptr;
    long num = std::strtol(l.c_str(), &end, 0);
    if (end != l.c_str() && *end == '\0' && num >= 0 && num <= 254) {
        return static_cast<int>(num);
    }
    return fallback;
}

void applyKeyValue(QolConfig& cfg, const std::string& rawKey, const std::string& rawVal) {
    std::string k = toLower(trim(rawKey));
    std::string v = trim(rawVal);
    if (k.empty()) return;

    if (k == "enabled") cfg.enabled = parseBool(v);
    else if (k == "log") cfg.logEnabled = parseBool(v);
    else if (k == "crash_dumps" || k == "crash_dump") cfg.crashDumps = parseBool(v);
    else if (k == "allow_unverified") cfg.allowUnverified = parseBool(v);
    else if (k == "status_overlay") {
        std::string l = toLower(trim(v));
        if (l == "0" || l == "off" || l == "false" || l == "no" || l == "none" || l == "disabled") {
            cfg.statusOverlay = 0;
        } else if (l == "1" || l == "menu" || l == "default" || l == "true" || l == "on") {
            cfg.statusOverlay = 1;
        } else if (l == "2" || l == "always") {
            cfg.statusOverlay = 2;
        }
    }
    else if (k == "check_updates" || k == "update_check") cfg.checkUpdates = parseBool(v);
    else if (k == "raw_input") cfg.rawInput = parseBool(v);
    else if (k == "hardware_cursor") {
        std::string l = toLower(trim(v));
        if (l == "-1" || l == "auto" || l == "launcher" || l == "default") {
            cfg.hardwareCursor = -1;
        } else if (l == "0" || l == "off" || l == "false" || l == "no" || l == "disabled") {
            cfg.hardwareCursor = 0;
        } else if (l == "1" || l == "on" || l == "true" || l == "yes" || l == "enabled") {
            cfg.hardwareCursor = 1;
        } else {
            cfg.hardwareCursor = std::clamp(parseInt(v, cfg.hardwareCursor), -1, 1);
        }
    }
    else if (k == "kbd_overflow_fix") cfg.kbdOverflowFix = parseBool(v);
    else if (k == "fix_look_deadzone") cfg.fixLookDeadzone = parseBool(v);
    else if (k == "fix_axis_quantization") cfg.fixAxisQuantization = parseBool(v);
    else if (k == "fix_dropped_taps") cfg.fixDroppedTaps = parseBool(v);
    else if (k == "fix_joystick_freeze") cfg.fixJoystickFreeze = parseBool(v);
    else if (k == "net_interp_fix") cfg.netInterpFix = parseBool(v);
    else if (k == "force_lan_rate") cfg.forceLanRate = parseBool(v);
    else if (k == "interp_ms") cfg.interpMs = parseInt(v, cfg.interpMs);
    else if (k == "extrap_ms") cfg.extrapMs = parseInt(v, cfg.extrapMs);
    else if (k == "net_socket_tuning") cfg.netSocketTuning = parseBool(v);
    else if (k == "net_qos_priority") cfg.netQosPriority = parseBool(v);
    else if (k == "fix_remote_soldier_interp") cfg.fixRemoteSoldierInterp = parseBool(v);
    else if (k == "infantry_interp_mode") {
        std::string l = toLower(trim(v));
        if (l == "0" || l == "legacy" || l == "off") {
            cfg.infantryInterpMode = 0;
        } else if (l == "1" || l == "enhanced" || l == "damped" || l == "default") {
            cfg.infantryInterpMode = 1;
        } else if (l == "2" || l == "adaptive" || l == "pure_interp") {
            cfg.infantryInterpMode = 2;
        } else {
            cfg.infantryInterpMode = std::clamp(parseInt(v, cfg.infantryInterpMode), 0, 2);
        }
    }
    else if (k == "infantry_interp_max_ms") {
        cfg.infantryInterpMaxMs = std::clamp(parseInt(v, cfg.infantryInterpMaxMs), 100, 420);
    }
    else if (k == "fix_remote_turret_interp") cfg.fixRemoteTurretInterp = parseBool(v);
    else if (k == "fix_remote_vehicle_interp") cfg.fixRemoteVehicleInterp = parseBool(v);
    else if (k == "fix_remote_projectile_interp") cfg.fixRemoteProjectileInterp = parseBool(v);
    else if (k == "remote_weapon_deviation") cfg.remoteWeaponDeviation = parseBool(v);
    else if (k == "fix_recoil_replay") cfg.fixRecoilReplay = parseBool(v);
    else if (k == "recoil_snap_smooth_ms") {
        int req = parseInt(v, cfg.recoilSnapSmoothMs);
        cfg.recoilSnapSmoothMs = (req <= 0) ? 0 : std::clamp(req, 10, 150);
    }
    else if (k == "pos_snap_smooth_ms") {
        int req = parseInt(v, cfg.posSnapSmoothMs);
        cfg.posSnapSmoothMs = (req <= 0) ? 0 : std::clamp(req, 10, 150);
    }
    else if (k == "fix_replay_prev_transform") cfg.fixReplayPrevTransform = parseBool(v);
    else if (k == "fix_soldier_collision_sync") cfg.fixSoldierCollisionSync = parseBool(v);
    else if (k == "frame_pacer") cfg.framePacer = parseBool(v);
    else if (k == "pacer_mode") {
        std::string l = toLower(trim(v));
        if (l == "0" || l == "fixed" || l == "default") {
            cfg.pacerMode = 0;
        } else if (l == "1" || l == "reflex" || l == "auto") {
            cfg.pacerMode = 1;
        } else if (l == "2" || l == "latent" || l == "latent_vsync" || l == "vsync") {
            cfg.pacerMode = 2;
        } else {
            cfg.pacerMode = std::clamp(parseInt(v, cfg.pacerMode), 0, 2);
        }
    }
    else if (k == "fps_cap_game") cfg.fpsCapGame = std::max(0, parseInt(v, cfg.fpsCapGame));
    else if (k == "fps_cap_menu") cfg.fpsCapMenu = std::max(0, parseInt(v, cfg.fpsCapMenu));
    else if (k == "fps_cap_unfocused") cfg.fpsCapUnfocused = std::max(0, parseInt(v, cfg.fpsCapUnfocused));
    else if (k == "render_ahead_limit") cfg.renderAheadLimit = std::clamp(parseInt(v, cfg.renderAheadLimit), 0, 5);
    else if (k == "fix_interp_time_precision") cfg.fixInterpTimePrecision = parseBool(v);
    else if (k == "fix_frame_interp_guards") cfg.fixFrameInterpGuards = parseBool(v);
    else if (k == "fix_minimap_laa") cfg.fixMinimapLaa = parseBool(v);
    else if (k == "fix_audio_ram") cfg.fixAudioRam = parseBool(v);
    else if (k == "fix_video_fallback") cfg.fixVideoFallback = parseBool(v);
    else if (k == "fix_water_snap") cfg.fixWaterSnap = parseBool(v);
    else if (k == "fix_global_time_precision") cfg.fixGlobalTimePrecision = parseBool(v);
    else if (k == "fix_water_ring_guard") cfg.fixWaterRingGuard = parseBool(v);
    else if (k == "fix_ground_fx_mat") cfg.fixGroundFxMat = parseBool(v);
    else if (k == "fix_logo_url") cfg.fixLogoUrl = parseBool(v);
    else if (k == "fix_first_spawn_kit") cfg.fixFirstSpawnKit = parseBool(v);
    else if (k == "fix_large_map_jitter") cfg.fixLargeMapJitter = parseBool(v);
    else if (k == "anisotropy") {
        cfg.anisotropy = std::clamp(parseInt(v, cfg.anisotropy), 0, 16);
    }
    else if (k == "aniso_lod_bias") {
        cfg.anisoLodBias = std::clamp(parseFloat(v, cfg.anisoLodBias), -1.0f, 0.0f);
    }
    else if (k == "msaa_atoc") cfg.msaaAtoc = parseBool(v);
    else if (k == "shadow_map_size") {
        int req = parseInt(v, cfg.shadowMapSize);
        if (req <= 0) {
            cfg.shadowMapSize = 0;
        } else if (req <= 1024) {
            cfg.shadowMapSize = 1024;
        } else if (req <= 2048) {
            cfg.shadowMapSize = 2048;
        } else {
            cfg.shadowMapSize = 4096;
        }
    }
    else if (k == "shadow_stabilize") cfg.shadowStabilize = parseBool(v);
    else if (k == "fix_audio_doppler") cfg.fixAudioDoppler = parseBool(v);
    else if (k == "audio_hotplug") cfg.audioHotplug = parseBool(v);
    else if (k == "audio_render_listener") cfg.audioRenderListener = parseBool(v);
    else if (k == "audio_max_voices") {
        int req = parseInt(v, cfg.audioMaxVoices);
        cfg.audioMaxVoices = (req <= 0) ? 0 : std::clamp(req, 16, 128);
    }
    else if (k == "audio_hrtf") {
        std::string l = toLower(trim(v));
        if (l == "auto" || l == "0" || l == "default") {
            cfg.audioHrtf = 0;
        } else if (l == "on" || l == "1" || l == "true" || l == "yes" || l == "hrtf" || l == "headphones") {
            cfg.audioHrtf = 1;
        } else if (l == "off" || l == "2" || l == "false" || l == "no" || l == "speakers" || l == "disabled") {
            cfg.audioHrtf = 2;
        }
    }
    else if (k == "audio_hrtf_id") {
        int req = parseInt(v, cfg.audioHrtfId);
        cfg.audioHrtfId = (req < 0) ? -1 : std::clamp(req, 0, 64);
    }
    else if (k == "audio_eax") cfg.audioEax = parseBool(v);
    else if (k == "audio_limiter") cfg.audioLimiter = parseBool(v);
    else if (k == "borderless") cfg.borderless = parseBool(v);
    else if (k == "flash_on_load") cfg.flashOnLoad = parseBool(v);
    else if (k == "unfocused_volume") {
        cfg.unfocusedVolume = std::clamp(parseFloat(v, cfg.unfocusedVolume), 0.0f, 1.0f);
    }
    else if (k == "loading_volume") {
        cfg.loadingVolume = std::clamp(parseFloat(v, cfg.loadingVolume), 0.0f, 1.0f);
    }
    else if (k == "earplugs_key") {
        cfg.earplugsKey = parseVirtualKey(v, cfg.earplugsKey);
    }
    else if (k == "earplugs_volume") {
        cfg.earplugsVolume = std::clamp(parseFloat(v, cfg.earplugsVolume), 0.0f, 1.0f);
    }
    else if (k == "zoom_sens_scale") cfg.zoomSensScale = parseBool(v);
    else if (k == "zoom_sens_coeff") {
        cfg.zoomSensCoeff = std::clamp(parseFloat(v, cfg.zoomSensCoeff), 0.0f, 3.0f);
    }
    else if (k == "ads_sens_scale") {
        cfg.adsSensScale = std::clamp(parseFloat(v, cfg.adsSensScale), 0.1f, 1.0f);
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

void parseIniFile(QolConfig& cfg, const char* path) {
    if (!path || !path[0]) return;
    std::FILE* fp = prdiag::fopenUtf8(path, L"rb");
    if (!fp) return;
    bool firstLine = true;
    std::string s;
    while (readLine(fp, s)) {
        if (firstLine) {
            firstLine = false;
            if (s.size() >= 3 &&
                static_cast<unsigned char>(s[0]) == 0xEF &&
                static_cast<unsigned char>(s[1]) == 0xBB &&
                static_cast<unsigned char>(s[2]) == 0xBF) {
                s.erase(0, 3);
            }
        }
        size_t comment = s.find_first_of(";#");
        if (comment != std::string::npos) s.resize(comment);
        s = trim(s);
        if (s.empty() || s[0] == '[') continue;
        size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        applyKeyValue(cfg, s.substr(0, eq), s.substr(eq + 1));
    }
    std::fclose(fp);
}

void parseEnvFlags(QolConfig& cfg, const char* env) {
    if (!env || !env[0]) return;
    std::string s(env);
    size_t pos = 0;
    while (pos < s.size()) {
        size_t sep = s.find_first_of(",;", pos);
        if (sep == std::string::npos) sep = s.size();
        std::string tok = trim(s.substr(pos, sep - pos));
        size_t eq = tok.find('=');
        if (eq != std::string::npos) {
            applyKeyValue(cfg, tok.substr(0, eq), tok.substr(eq + 1));
        }
        if (sep == s.size()) break;
        pos = sep + 1;
    }
}

} // namespace

QolConfig loadQolConfig(const char* iniPath) {
    QolConfig cfg{};
    parseIniFile(cfg, iniPath);
    parseEnvFlags(cfg, std::getenv("PR_QOL_FLAGS"));

    // Clamp network compensation bounds per safety invariants
    if (cfg.interpMs != 0) {
        cfg.interpMs = std::clamp(cfg.interpMs, 50, 420);
    }
    if (cfg.extrapMs != 0) {
        cfg.extrapMs = std::clamp(cfg.extrapMs, 50, 1200);
    }
    if (cfg.recoilSnapSmoothMs != 0) {
        cfg.recoilSnapSmoothMs = std::clamp(cfg.recoilSnapSmoothMs, 10, 150);
    }
    cfg.hardwareCursor = std::clamp(cfg.hardwareCursor, -1, 1);
    cfg.pacerMode = std::clamp(cfg.pacerMode, 0, 2);
    return cfg;
}

} // namespace prqol
