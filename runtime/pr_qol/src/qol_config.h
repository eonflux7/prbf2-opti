#pragma once

#include <cstdint>

namespace prqol {

struct QolConfig {
    bool enabled = true;
    bool logEnabled = true;

    // Phase 1: Input
    bool rawInput = true;
    bool kbdOverflowFix = true;
    bool fixLookDeadzone = true;     // remove 0.001 sim-tick look deadzone mismatch in Soldier::handlePlayerInput
    bool fixAxisQuantization = true; // carry fractional 1/2048 mouse-look residual across 30Hz PlayerAction::set ticks
    bool fixDroppedTaps = true;      // preserve sub-33ms mouse clicks and key taps at 30Hz sim ticks
    bool fixJoystickFreeze = true;   // prevent infinite DIERR_INPUTLOST Acquire loop in GameControllerDevice::update

    // Phase 2: Network compensation & socket/interpolation polish
    bool netInterpFix = true;
    bool forceLanRate = true;
    int interpMs = 100;              // 0 = preserve Usersettings.con GSInterpolationTime; else clamped [50, 200]
    int extrapMs = 200;              // clamped [50, 1200]
    bool netSocketTuning = true;     // SO_RCVBUF=512KB, SO_SNDBUF=256KB, SIO_UDP_CONNRESET=FALSE
    bool netQosPriority = false;     // opt-in Windows qWave QoS / WMM AudioVideo flow prioritization on UDP socket
    bool fixRemoteSoldierInterp = true; // shortest-arc yaw + smooth look-angle interpolation on remote soldiers
    bool fixRemoteTurretInterp = true;  // fix RotationalBundleNetworkable::predict off-by-one extrap + 360-deg wrap

    // Phase 3: Frame pacer & display latency
    bool framePacer = true;
    int fpsCapGame = 0;       // 0 = respect engine lockFPS
    int fpsCapMenu = 0;       // 0 = uncapped / opt-in (e.g. 60)
    int fpsCapUnfocused = 0;  // 0 = uncapped / opt-in (e.g. 30)
    int renderAheadLimit = 0; // 0 = engine default (2, overlapped pipelining + polite wait); 1 = strict 0-queue sync (lowest latency)
    bool fixInterpTimePrecision = true; // subtract double exactTime - prevTickTime before float cast (long sessions)

    // Phase 4: Verified retail PR bugfixes
    bool fixMinimapLaa = true;
    bool fixAudioRam = true;
    bool fixVideoFallback = true;
    bool fixWaterSnap = true;
    bool fixWaterRingGuard = true;
    bool fixGroundFxMat = true;
    bool fixLogoUrl = true;
    bool fixFirstSpawnKit = true;
    bool fixLargeMapJitter = true; // double-precision camera-relative WorldViewProj for 4km/8km borders

    // Phase 5: Alt-Tab & opt-in ergonomics
    bool flashOnLoad = true;
    float unfocusedVolume = 1.0f; // [0.0, 1.0]; < 1.0 enables WASAPI focus ducking
    bool ultrawideFov = false;    // opt-in Hor+ FOV beyond 16:9
    bool zoomSensScale = false;   // opt-in USA/focal-length optics zoom sensitivity scaling (<= retail)
    float zoomSensCoeff = 0.0f;   // Monitor Distance Coefficient: 0.0 = focal-length (0%), 1.0 = linear FOV, 1.33 = BF4 USA
    float adsSensScale = 1.0f;    // opt-in ADS multiplier [0.1, 1.0] (applies to 1x irons/RDS too, clamped <= retail)
};

// Parse config from optional pr_qol.ini (next to DLL) overlaid with PR_QOL_FLAGS env var.
QolConfig loadQolConfig(const char* iniPath = nullptr);

} // namespace prqol
