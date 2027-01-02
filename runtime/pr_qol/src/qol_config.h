#pragma once

#include <cstdint>

namespace prqol {

struct QolConfig {
    bool enabled = true;
    bool logEnabled = true;
    bool crashDumps = true;      // write pr_opti_crash.log + compact pr_opti_crash.dmp on unhandled crash
    bool allowUnverified = false;// allow hooking non-1.9.0.1 PRBF2.exe / RendDX9.dll binaries
    int statusOverlay = 1;       // 0 = off, 1 = menu + console (default), 2 = always
    bool checkUpdates = true;    // 1 = cached 24h async GitHub manifest check in d3d9.dll loader

    // Phase 1: Input
    bool rawInput = true;
    int hardwareCursor = -1;         // -1 = auto (respect PRLauncher/Launcher.con), 0 = force off, 1 = force on
    bool kbdOverflowFix = true;
    bool fixLookDeadzone = true;     // remove 0.001 sim-tick look deadzone mismatch in Soldier::handlePlayerInput
    bool fixAxisQuantization = true; // carry fractional 1/2048 mouse-look residual across 30Hz PlayerAction::set ticks
    bool fixDroppedTaps = true;      // preserve sub-33ms mouse clicks and key taps at 30Hz sim ticks
    bool fixJoystickFreeze = true;   // prevent infinite DIERR_INPUTLOST Acquire loop in GameControllerDevice::update

    // Phase 2: Network compensation & socket/interpolation polish (soldier & turret interp on by default; others opt-in pending live MP testing)
    bool netInterpFix = false;
    bool forceLanRate = false;
    int interpMs = 100;              // 0 = preserve Usersettings.con GSInterpolationTime; else clamped [50, 420]
    int extrapMs = 200;              // 0 = preserve retail m_extrapolationTime; else clamped [50, 1200]
    bool netSocketTuning = false;    // SO_RCVBUF=512KB, SO_SNDBUF=256KB, SIO_UDP_CONNRESET=FALSE
    bool netQosPriority = false;     // opt-in Windows qWave QoS / WMM AudioVideo flow prioritization on UDP socket
    bool fixRemoteSoldierInterp = true;     // shortest-arc yaw, look smoothing, floor-sink fix & ring-underflow tail clamp
    int infantryInterpMode = 0;             // 0 = legacy 4-slot fix (default), 1 = 32-slot Hermite + damped kinematic extrap (opt-in), 2 = adaptive matched interp window (opt-in)
    int infantryInterpMaxMs = 320;          // max adaptive interp window in mode 2 [100..420] (PR server max = 500ms)
    bool fixRemoteTurretInterp = true;      // fix RotationalBundleNetworkable::predict off-by-one extrap + 360-deg wrap
    bool fixRemoteVehicleInterp = false;    // SimpleObjectNetworkable::predict ring-underflow clamp, rot extrap, vel guard & settle
    bool fixRemoteProjectileInterp = false; // GenericProjectileNetworkable::predict ring-underflow clamp, bracket & vel guard
    bool remoteWeaponDeviation = false;     // opt-in client-side spread cone prediction for remote soldiers & vehicles (BF2142-style visuals)
    bool fixRecoilReplay = true;            // align SoldierBasedRecoilComp m_recoilTicks & rhooks replay cache by inputIndex across clock shifts
    int recoilSnapSmoothMs = 35;            // 0 = off; 10..150ms render-only exponential decay on server aim reconciliation snaps
    int posSnapSmoothMs = 45;               // 0 = off; 10..150ms render-only exponential decay on 1P infantry & vehicle position reconciliation snaps
    bool fixReplayPrevTransform = false;    // opt-in: sync prevTransformation after replay mobile collision update (fixes curb/stair pull-back)
    bool fixSoldierCollisionSync = false;   // opt-in: server-aligned local-vs-remote soldier collision without stale ghost push-back

    // Phase 3: Frame pacer & display latency
    bool framePacer = true;
    int pacerMode = 0;        // 0 = fixed (default), 1 = reflex (adaptive GPU-queue anti-bloat), 2 = latent_vsync (DWM VBlank-aligned)
    int fpsCapGame = 0;       // 0 = respect engine lockFPS
    int fpsCapMenu = 0;       // 0 = uncapped / opt-in (e.g. 60)
    int fpsCapUnfocused = 0;  // 0 = uncapped / opt-in (e.g. 30)
    int renderAheadLimit = 0; // 0 = engine default (2, overlapped pipelining + polite wait); 1 = strict 0-queue sync (lowest latency)
    bool fixInterpTimePrecision = true; // subtract double exactTime - prevTickTime before float cast (long sessions)
    bool fixFrameInterpGuards = true;   // 3D tick-scaled teleport guard + parented-soldier snapshot parity in BF2FrameInterpolator

    // Phase 4: Verified retail PR bugfixes & graphics/audio fidelity
    bool fixMinimapLaa = true;
    bool fixAudioRam = true;
    bool fixVideoFallback = true;
    bool fixWaterSnap = true;
    bool fixGlobalTimePrecision = true; // double-precision GlobalTime + per-map reset for long sessions
    bool fixWaterRingGuard = true;
    bool fixGroundFxMat = true;
    bool fixLogoUrl = true;
    bool fixFirstSpawnKit = true;
    bool fixLargeMapJitter = true; // double-precision camera-relative WorldViewProj for 4km/8km borders
    int anisotropy = 0;            // 0 = vanilla (2x terrain/static, 4x bundled/road); 2..16 = opt-in forced world AF
    float anisoLodBias = 0.0f;     // [-1.0, 0.0]; opt-in negative mipmap LOD bias on world AF samplers (0.0 = stock)
    bool msaaAtoc = false;         // opt-in: fix AMD/Intel ATOC vendor bug + enable MSAA Alpha-to-Coverage on cutouts
    int shadowMapSize = 0;         // 0 = stock 1024; 1024/2048/4096 = dynamic shadow map resolution (clamped to GPU max)
    bool shadowStabilize = false;  // opt-in: world-space texel-grid snapped sun shadow projection (eliminates crawling/shimmering)
    bool fixAudioDoppler = true;     // clamp/zero impossible listener velocity spikes on spawn/teleport/deathcam
    bool audioHotplug = true;        // IMMNotificationClient default-device switch recovery + alcReopenDeviceSOFT
    bool audioRenderListener = true; // render-rate (120-240Hz) 3D listener orientation smoothing (eliminates 33ms HRTF stepping)
    int audioMaxVoices = 64;         // 0 = vanilla (16/32/32/128 cap); 16..128 = override retail voice cap (auto-clamped by provider)
    int audioHrtf = 0;               // OpenAL Soft HRTF mode: 0 = auto/alsoft.ini, 1 = on (headphones), 2 = off (speakers)
    int audioHrtfId = -1;            // -1 = default/alsoft.ini; >=0 = select specific ALC_HRTF_ID_SOFT profile index
    bool audioEax = false;           // 0 = off (default, vanilla parity + HRTF), 1 = on (EAX 3.0 environmental audio)
    bool audioLimiter = true;        // OpenAL Soft output peak limiter (prevents artillery/explosion clipping)

    // Phase 5: Alt-Tab & opt-in ergonomics
    bool borderless = false;       // opt-in borderless windowed fullscreen (instant Alt-Tab, no exclusive mode switch)
    bool flashOnLoad = true;
    float unfocusedVolume = 1.0f;  // [0.0, 1.0]; < 1.0 enables smooth WASAPI focus ducking
    float loadingVolume = 1.0f;    // [0.0, 1.0]; < 1.0 enables smooth WASAPI menu/loading-screen ducking
    int earplugsKey = 0;           // 0 = disabled; else Win32 VK code (e.g. VK_F8=0x77, VK_PAUSE=0x13)
    float earplugsVolume = 0.25f;  // [0.0, 1.0]; game-only WASAPI attenuation when earplugs toggled on (PRMumble untouched)
    bool zoomSensScale = false;    // opt-in USA/focal-length optics zoom sensitivity scaling (<= retail)
    float zoomSensCoeff = 0.0f;    // Monitor Distance Coefficient: 0.0 = focal-length (0%), 1.0 = linear FOV, 1.33 = BF4 USA
    float adsSensScale = 1.0f;     // opt-in ADS multiplier [0.1, 1.0] (applies to 1x irons/RDS too, clamped <= retail)
};

// Parse config from optional pr_qol.ini (next to DLL) overlaid with PR_QOL_FLAGS env var.
QolConfig loadQolConfig(const char* iniPath = nullptr);

} // namespace prqol
