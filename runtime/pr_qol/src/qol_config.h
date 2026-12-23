#pragma once

#include <cstdint>

namespace prqol {

struct QolConfig {
    bool enabled = true;
    bool logEnabled = true;

    // Phase 1: Input
    bool rawInput = true;
    bool kbdOverflowFix = true;
    bool fixLookDeadzone = true;  // remove 0.001 sim-tick look deadzone mismatch in Soldier::handlePlayerInput

    // Phase 2: Network compensation
    bool netInterpFix = true;
    bool forceLanRate = true;
    int interpMs = 100;   // 0 = preserve Usersettings.con GSInterpolationTime; else clamped [50, 200]
    int extrapMs = 200;   // clamped [50, 1200]

    // Phase 3: Frame pacer
    bool framePacer = true;
    int fpsCapGame = 0;       // 0 = respect engine lockFPS
    int fpsCapMenu = 60;      // 0 = uncapped
    int fpsCapUnfocused = 30; // 0 = engine default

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
