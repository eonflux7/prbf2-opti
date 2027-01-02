#include "audio_qol.h"

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

#include "ergonomics_qol.h"
#include "pr_offsets.h"

namespace prqol {

namespace {

struct Mat4f {
    float m[16];
};

struct Vec3f {
    float x, y, z;
};

using FnBfSoundOpen        = int (__thiscall*)(void* thisPtr, int quality, const void* providerStr, int maxVoices);
using FnBfSoundUpdate4     = void(__thiscall*)(void* thisPtr, int steps, const Mat4f* listener,
                                               const Vec3f* velocity, uint32_t windActive);
using FnBfSoundGetEngine   = void*(__thiscall*)(void* thisPtr);
using FnSoundEngineGetEax  = int  (__thiscall*)(void* soundEngine);
using FnSoundEngineSetMaxV = void(__thiscall*)(void* soundEngine, int maxVoices);
using FnRaSetCamMat        = void(__thiscall*)(void* thisPtr, const Mat4f* camMat);

// Retail PRBF2.exe (MSVC 7.1 / VC71) std::string layout verified at 0x007DE2CE:
// +0x00 allocator/pad (4B), +0x04 inline SSO buf[16] or heap ptr, +0x14 size, +0x18 cap.
struct Vc71String {
    uint32_t alval;
    union {
        char buf[16];
        const char* ptr;
    } bx;
    uint32_t size;
    uint32_t cap;
};
static_assert(sizeof(Vc71String) == 28, "VC71 std::string size mismatch");

// OpenAL / OpenAL Soft dynamic API types & constants (zero link-time dependency, zero BF2Audio.dll hooks)
using FnAlcGetCurrentContext   = void*       (__cdecl*)();
using FnAlcGetContextsDevice   = void*       (__cdecl*)(void* ctx);
using FnAlcIsExtensionPresent  = char        (__cdecl*)(void* dev, const char* extName);
using FnAlcGetProcAddress      = void*       (__cdecl*)(void* dev, const char* funcName);
using FnAlcGetString           = const char* (__cdecl*)(void* dev, int param);
using FnAlcGetStringiSOFT      = const char* (__cdecl*)(void* dev, int param, int index);
using FnAlcGetIntegerv         = void        (__cdecl*)(void* dev, int param, int size, int* values);
using FnAlcResetDeviceSOFT     = char        (__cdecl*)(void* dev, const int* attribs);
using FnAlcReopenDeviceSOFT    = char        (__cdecl*)(void* dev, const char* deviceName, const int* attribs);
using FnAlGetString            = const char* (__cdecl*)(int param);
using FnAlGetStringiSOFT       = const char* (__cdecl*)(int param, int index);
using FnAlGetInteger           = int         (__cdecl*)(int param);
using FnAlGetFloat             = float       (__cdecl*)(int param);
using FnAlIsExtensionPresent   = char        (__cdecl*)(const char* extName);
using FnAlListenerfv           = void        (__cdecl*)(int param, const float* values);

constexpr int kAlcDeviceSpecifier       = 0x1005;
constexpr int kAlcFrequency             = 0x1007;
constexpr int kAlcMonoSources           = 0x1010;
constexpr int kAlcStereoSources         = 0x1011;
constexpr int kAlcHrtfSoft              = 0x1992;
constexpr int kAlcHrtfStatusSoft        = 0x1993;
constexpr int kAlcNumHrtfSpecifiersSoft = 0x1994;
constexpr int kAlcHrtfSpecifierSoft     = 0x1995;
constexpr int kAlcHrtfIdSoft            = 0x1996;
constexpr int kAlcOutputLimiterSoft     = 0x199A;

constexpr int kAlcHrtfDisabledSoft          = 0x0000;
constexpr int kAlcHrtfEnabledSoft           = 0x0001;
constexpr int kAlcHrtfDeniedSoft            = 0x0002;
constexpr int kAlcHrtfRequiredSoft          = 0x0003;
constexpr int kAlcHrtfHeadphonesDetected    = 0x0004;
constexpr int kAlcHrtfUnsupportedFormatSoft = 0x0005;

constexpr int kAlOrientation            = 0x100F;
constexpr int kAlDefaultResamplerSoft   = 0x1211;
constexpr int kAlResamplerNameSoft      = 0x1213;
constexpr int kAlVendor                 = 0xB001;
constexpr int kAlVersion                = 0xB002;
constexpr int kAlRenderer               = 0xB003;
constexpr int kAlDopplerFactor          = 0xC000;
constexpr int kAlSpeedOfSound           = 0xC003;
constexpr int kAlDistanceModel          = 0xD000;
constexpr int kAlInverseDistance        = 0xD001;
constexpr int kAlInverseDistanceClamped = 0xD002;
constexpr int kAlLinearDistance         = 0xD003;
constexpr int kAlLinearDistanceClamped  = 0xD004;
constexpr int kAlExponentDistance       = 0xD005;
constexpr int kAlExponentDistanceClamped = 0xD006;

FnBfSoundOpen    g_origBfSoundOpen    = nullptr;
FnBfSoundUpdate4 g_origBfSoundUpdate4 = nullptr;
FnRaSetCamMat    g_origRaSetCamMat    = nullptr;
uintptr_t        g_exeBase            = 0;
LogFn            g_logFn              = nullptr;

bool g_fixAudioDoppler     = true;
bool g_audioHotplug        = true;
bool g_audioRenderListener = true;
int  g_audioMaxVoices      = 64;
int  g_audioHrtf           = 0;      // 0 = auto/alsoft.ini, 1 = on, 2 = off
int  g_audioHrtfId         = -1;     // -1 = default/alsoft.ini, >= 0 = ALC_HRTF_ID_SOFT index
bool g_audioEax            = false;  // 0 = off (vanilla parity + HRTF), 1 = on (EAX 3.0)
bool g_audioLimiter        = true;

// Listener teleport/velocity guard state (BfSound::update runs non-reentrantly)
bool  g_prevPosValid = false;
float g_prevPos[3]   = {0.0f, 0.0f, 0.0f};

// Render-rate 3D listener orientation smoothing state (guarded by g_listenerLock)
SRWLOCK g_listenerLock = SRWLOCK_INIT;
uint64_t g_listenerNextSeq = 0;
int64_t g_qpcFreq      = 1;
bool    g_simPoseValid = false;
Mat4f   g_simPose{};
int64_t g_simPoseQpc   = 0;
bool    g_renPoseValid = false;
Mat4f   g_renPose{};
int64_t g_renPoseQpc   = 0;
float   g_lastAppliedOrient[6] = {0.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f};
bool    g_orientIsIdentity     = true;

// Cross-thread alListenerfv serialization (prevents pr_opti g_soundLane vs main thread race)
SRWLOCK  g_listenerCommitLock = SRWLOCK_INIT;
uint64_t g_lastCommittedSeq   = 0;

// Guards OpenAL Soft watcher/reopen & listener commits against BfSound::open teardown/recreation
std::atomic<bool> g_bfSoundOpening{false};
std::atomic<bool> g_audioMonitorStop{false};
std::atomic<bool> g_hotplugReopenPending{false};

struct ScopedAtomicFlag {
    std::atomic<bool>& flag;
    explicit ScopedAtomicFlag(std::atomic<bool>& f) : flag(f) {
        flag.store(true, std::memory_order_release);
    }
    ~ScopedAtomicFlag() {
        flag.store(false, std::memory_order_release);
    }
    ScopedAtomicFlag(const ScopedAtomicFlag&) = delete;
    ScopedAtomicFlag& operator=(const ScopedAtomicFlag&) = delete;
};

// Cached OpenAL listener dispatch pointers (updated under g_listenerLock, invalidated across BfSound::open)
FnAlcGetCurrentContext g_cachedGetCtx     = nullptr;
FnAlListenerfv         g_cachedListenerfv = nullptr;

// OpenAL Soft device sync state (guarded by g_openalCs)
CRITICAL_SECTION      g_openalCs{};
bool                  g_openalCsInit = false;
// Serializes alcResetDeviceSOFT / alcReopenDeviceSOFT (exclusive) against BfSound::update (shared),
// preventing audioMonitorThread from resetting OpenAL concurrently with pr_opti's g_soundLane.
// Lock order: g_openalCs -> g_audioUpdateLock -> g_listenerCommitLock.
SRWLOCK               g_audioUpdateLock = SRWLOCK_INIT;
std::atomic<void*>    g_configuredDevice{nullptr};
std::atomic<bool>     g_isOpenAlSoft{false};
std::atomic<int>      g_lastHrtfStatus{-1};
std::atomic<uint32_t> g_hrtfResets{0};

std::atomic<uint32_t> g_dopplerTeleportClamps{0};
std::atomic<uint32_t> g_dopplerSpeedClamps{0};
std::atomic<uint32_t> g_hotplugEvents{0};
std::atomic<uint32_t> g_openalReopens{0};
std::atomic<uint32_t> g_bfSoundOpenCalls{0};
std::atomic<uint32_t> g_voiceCapLifts{0};
std::atomic<uint32_t> g_eaxRemaps{0};
std::atomic<int>      g_lastEffectiveVoices{-1};
std::atomic<int>      g_lastEaxVersion{-1};
std::atomic<bool>     g_bootVoiceLiftChecked{false};
std::atomic<bool>     g_bootEaxSyncChecked{false};
std::atomic<uint64_t> g_renderListenerUpdates{0};
std::atomic<uint64_t> g_renderListenerResets{0};

inline int64_t qpcNow() {
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline const char* safeStr(const char* s) {
    return s ? s : "";
}

const char* hrtfReqName(int mode) {
    switch (mode) {
        case 0: return "auto";
        case 1: return "on";
        case 2: return "off";
        default: return "auto";
    }
}

const char* hrtfStatusName(int status) {
    switch (status) {
        case kAlcHrtfDisabledSoft:          return "disabled";
        case kAlcHrtfEnabledSoft:           return "enabled";
        case kAlcHrtfDeniedSoft:            return "denied";
        case kAlcHrtfRequiredSoft:          return "required";
        case kAlcHrtfHeadphonesDetected:    return "headphones_detected";
        case kAlcHrtfUnsupportedFormatSoft: return "unsupported_format";
        default:                            return "unknown";
    }
}

const char* distanceModelName(int model) {
    switch (model) {
        case 0: return "none";
        case kAlInverseDistance:         return "inverse";
        case kAlInverseDistanceClamped:  return "inverse_clamped";
        case kAlLinearDistance:          return "linear";
        case kAlLinearDistanceClamped:   return "linear_clamped";
        case kAlExponentDistance:        return "exponent";
        case kAlExponentDistanceClamped: return "exponent_clamped";
        default:                         return "other";
    }
}

inline bool isFiniteMat4(const Mat4f& mat) {
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(mat.m[i])) return false;
    }
    return true;
}

inline float dot3(const float a[3], const float b[3]) {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

inline bool isOrthonormalBasis(const Mat4f& mat) {
    const float xLenSq = dot3(&mat.m[0], &mat.m[0]);
    const float yLenSq = dot3(&mat.m[4], &mat.m[4]);
    const float zLenSq = dot3(&mat.m[8], &mat.m[8]);
    return (xLenSq > 0.5f && xLenSq < 1.5f) &&
           (yLenSq > 0.5f && yLenSq < 1.5f) &&
           (zLenSq > 0.5f && zLenSq < 1.5f);
}

// Safely read SoundEngine* and its m_maxVoices (+0x154 in retail BF2Audio.dll).
void* getSoundEnginePtr(void* bfSound) {
    if (!bfSound || !GetModuleHandleA("BF2Audio.dll")) return nullptr;
    if (!isReadable(bfSound, sizeof(void*))) return nullptr;
    void** vtbl = *reinterpret_cast<void***>(bfSound);
    if (!isReadable(vtbl, 10 * sizeof(void*))) return nullptr;
    auto fnGetEngine = reinterpret_cast<FnBfSoundGetEngine>(vtbl[0x24 / 4]);
    if (!fnGetEngine) return nullptr;
    return fnGetEngine(bfSound);
}

int readEffectiveSoundEngineVoices(void* bfSound) {
    void* se = getSoundEnginePtr(bfSound);
    if (!se || !isReadable(reinterpret_cast<const uint8_t*>(se) + 0x154, sizeof(int))) return -1;
    int v = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(se) + 0x154);
    return (v >= 0 && v <= 1024) ? v : -1;
}

int readSoundEngineEaxVersion(void* bfSound) {
    void* se = getSoundEnginePtr(bfSound);
    if (!se || !isReadable(se, sizeof(void*))) return -1;
    void** vtbl = *reinterpret_cast<void***>(se);
    // ISoundEngine::getEaxVersion() is vtable slot 44 (+0xB0) in retail BF2Audio.dll
    if (!isReadable(vtbl, 45 * sizeof(void*))) return -1;
    auto fnGetEax = reinterpret_cast<FnSoundEngineGetEax>(vtbl[0xB0 / 4]);
    if (!fnGetEax) return -1;
    int v = fnGetEax(se);
    return (v >= 0 && v <= 10) ? v : -1;
}

std::string readVc71String(const void* ptr) {
    if (!ptr || !isReadable(ptr, sizeof(Vc71String))) return {};
    const auto* s = reinterpret_cast<const Vc71String*>(ptr);
    if (s->size > 256 || s->cap < s->size) return {};
    const char* data = (s->cap >= 16) ? s->bx.ptr : s->bx.buf;
    if (!data || !isReadable(data, s->size)) return {};
    return std::string(data, s->size);
}

Vc71String makeVc71SsoString(const std::string& text) {
    Vc71String out{};
    const size_t n = std::min<size_t>(text.size(), 15);
    std::memcpy(out.bx.buf, text.data(), n);
    out.bx.buf[n] = '\0';
    out.size = static_cast<uint32_t>(n);
    out.cap = 15;
    return out;
}

// Map retail OpenALProvider code/name to matching non-EAX or EAX variant:
//   0 ("Software Audio + EAX") <-> 6 ("Software Audio")
//   2 ("Hardware Audio + EAX") <-> 1 ("Hardware Audio")
//   4 ("System OpenAL + EAX")  <-> 3 ("System OpenAL")
//   5 ("Safe Mode") unchanged.
std::string remapProviderForEax(const std::string& provider, bool wantEax) {
    if (provider.size() == 1) {
        const char c = provider[0];
        if (!wantEax) {
            if (c == '0') return "6";
            if (c == '2') return "1";
            if (c == '4') return "3";
        } else {
            if (c == '6') return "0";
            if (c == '1') return "2";
            if (c == '3') return "4";
        }
        return provider;
    }
    if (!wantEax) {
        if (provider == "Software Audio + EAX") return "6";
        if (provider == "Hardware Audio + EAX") return "1";
        if (provider == "System OpenAL + EAX") return "3";
    } else {
        if (provider == "Software Audio") return "0";
        if (provider == "Hardware Audio") return "2";
        if (provider == "System OpenAL") return "4";
    }
    return provider;
}

// If PRBF2.exe called BfSound::open() before d3d9.dll loaded pr_qol.dll (e.g. default
// Software Audio / High = 32 voices at boot), lift SoundEngine::m_maxVoices safely once
// without patching BF2Audio.dll or restarting the OpenAL device.
void maybeLiftBootVoiceCap(void* bfSound) {
    if (g_audioMaxVoices <= 0) return;
    if (g_bootVoiceLiftChecked.exchange(true, std::memory_order_acq_rel)) return;

    HMODULE audioMod = GetModuleHandleA("BF2Audio.dll");
    if (!audioMod) return;
    void* se = getSoundEnginePtr(bfSound);
    if (!se || !isReadable(reinterpret_cast<const uint8_t*>(se) + 0x154, sizeof(int))) return;

    const int before = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(se) + 0x154);
    g_lastEffectiveVoices.store(before, std::memory_order_relaxed);
    // BF2Audio.dll SoundEngine::setMaxVoices computes min(requested + minFreeSources(4), maxVoices - 1).
    const int expectedEff = std::min(g_audioMaxVoices + 4, 127);
    if (before <= 0 || before == expectedEff || before == g_audioMaxVoices - 1) return;

    static const uint8_t kExpectedSetMaxV[8] = {0x55, 0x8B, 0xEC, 0x51, 0x56, 0x8B, 0x75, 0x08};
    void* fnAddr = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(audioMod) + 0x004C60);
    if (!verifyBytes(fnAddr, kExpectedSetMaxV, sizeof(kExpectedSetMaxV))) return;

    auto fnSetMaxVoices = reinterpret_cast<FnSoundEngineSetMaxV>(fnAddr);
    fnSetMaxVoices(se, g_audioMaxVoices);

    const int after = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(se) + 0x154);
    g_lastEffectiveVoices.store(after, std::memory_order_relaxed);
    if (after != before) {
        g_voiceCapLifts.fetch_add(1, std::memory_order_relaxed);
        if (g_logFn) {
            g_logFn("audio_voices: updated boot SoundEngine voices %d -> %d (req=%d)",
                    before, after, g_audioMaxVoices);
        }
    }
}

struct OpenAlDeviceHandle {
    const char* moduleName = nullptr;
    HMODULE mod = nullptr;
    void* ctx = nullptr;
    void* dev = nullptr;
    FnAlcGetCurrentContext fnAlcGetCtx = nullptr;
    FnAlcIsExtensionPresent fnAlcIsExt = nullptr;
    FnAlcGetProcAddress fnAlcGetProc = nullptr;
    FnAlcGetString fnAlcGetStr = nullptr;
    FnAlcGetIntegerv fnAlcGetInt = nullptr;
    FnAlGetString fnAlGetStr = nullptr;
    FnAlGetInteger fnAlGetInt = nullptr;
    FnAlGetFloat fnAlGetFlt = nullptr;
    FnAlIsExtensionPresent fnAlIsExt = nullptr;
    FnAlListenerfv fnAlListenerfv = nullptr;
};

bool findActiveOpenAlDevice(OpenAlDeviceHandle& out) {
    static const char* kCandidates[] = {"BF2OpenAL.dll", "OpenAL32.dll", "soft_oal.dll"};
    for (const char* name : kCandidates) {
        HMODULE mod = GetModuleHandleA(name);
        if (!mod) continue;

        auto fnGetCtx = reinterpret_cast<FnAlcGetCurrentContext>(
            reinterpret_cast<void*>(GetProcAddress(mod, "alcGetCurrentContext")));
        auto fnGetDev = reinterpret_cast<FnAlcGetContextsDevice>(
            reinterpret_cast<void*>(GetProcAddress(mod, "alcGetContextsDevice")));
        if (!fnGetCtx || !fnGetDev) continue;

        void* ctx = fnGetCtx();
        if (!ctx) continue;
        void* dev = fnGetDev(ctx);
        if (!dev) continue;

        out.moduleName = name;
        out.mod = mod;
        out.ctx = ctx;
        out.dev = dev;
        out.fnAlcGetCtx = fnGetCtx;
        out.fnAlcIsExt = reinterpret_cast<FnAlcIsExtensionPresent>(
            reinterpret_cast<void*>(GetProcAddress(mod, "alcIsExtensionPresent")));
        out.fnAlcGetProc = reinterpret_cast<FnAlcGetProcAddress>(
            reinterpret_cast<void*>(GetProcAddress(mod, "alcGetProcAddress")));
        out.fnAlcGetStr = reinterpret_cast<FnAlcGetString>(
            reinterpret_cast<void*>(GetProcAddress(mod, "alcGetString")));
        out.fnAlcGetInt = reinterpret_cast<FnAlcGetIntegerv>(
            reinterpret_cast<void*>(GetProcAddress(mod, "alcGetIntegerv")));
        out.fnAlGetStr = reinterpret_cast<FnAlGetString>(
            reinterpret_cast<void*>(GetProcAddress(mod, "alGetString")));
        out.fnAlGetInt = reinterpret_cast<FnAlGetInteger>(
            reinterpret_cast<void*>(GetProcAddress(mod, "alGetInteger")));
        out.fnAlGetFlt = reinterpret_cast<FnAlGetFloat>(
            reinterpret_cast<void*>(GetProcAddress(mod, "alGetFloat")));
        out.fnAlIsExt = reinterpret_cast<FnAlIsExtensionPresent>(
            reinterpret_cast<void*>(GetProcAddress(mod, "alIsExtensionPresent")));
        out.fnAlListenerfv = reinterpret_cast<FnAlListenerfv>(
            reinterpret_cast<void*>(GetProcAddress(mod, "alListenerfv")));
        return true;
    }
    return false;
}

void setCachedListenerDispatch(FnAlcGetCurrentContext fnGetCtx, FnAlListenerfv fnListenerfv) {
    AcquireSRWLockExclusive(&g_listenerLock);
    g_cachedGetCtx = fnGetCtx;
    g_cachedListenerfv = fnListenerfv;
    if (!fnListenerfv) {
        g_simPoseValid = false;
        g_lastAppliedOrient[0] = 0.0f;
        g_lastAppliedOrient[1] = 0.0f;
        g_lastAppliedOrient[2] = -1.0f;
        g_lastAppliedOrient[3] = 0.0f;
        g_lastAppliedOrient[4] = 1.0f;
        g_lastAppliedOrient[5] = 0.0f;
        g_orientIsIdentity = true;
    }
    ReleaseSRWLockExclusive(&g_listenerLock);
}

struct PendingListenerCommit {
    bool valid = false;
    bool isReset = false;
    uint64_t seq = 0;
    FnAlcGetCurrentContext fnGetCtx = nullptr;
    FnAlListenerfv fnListenerfv = nullptr;
    float orient[6] = {};
};

// Must be called with g_listenerLock held exclusively!
// Computes relative rotation between render camera (g_renPose) and last 30Hz sim listener (g_simPose)
// in BF2Audio.dll's listener-local OpenAL coordinate space (AL_POSITION stays (0,0,0) so 2D sources
// at the origin remain at exact head center), snapshotting OpenAL dispatch pointers so OpenAL calls
// run outside g_listenerLock.
void applyDeltaListenerOrientationLocked(int64_t nowQpc, PendingListenerCommit& out) {
    out.valid = false;
    if (!g_audioRenderListener || !g_cachedListenerfv || !g_cachedGetCtx) return;

    static constexpr float kIdentityOrient[6] = {0.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f};
    float orient[6] = {0.0f, 0.0f, -1.0f, 0.0f, 1.0f, 0.0f};
    bool wantIdentity = true;

    const int64_t maxAgeTicks = g_qpcFreq / 4; // 250 ms staleness guard (menus/pause/loading)
    if (g_simPoseValid && g_renPoseValid &&
        (nowQpc - g_simPoseQpc) <= maxAgeTicks &&
        (nowQpc - g_renPoseQpc) <= maxAgeTicks &&
        isOrthonormalBasis(g_simPose) && isOrthonormalBasis(g_renPose)) {
        const float dx = g_renPose.m[12] - g_simPose.m[12];
        const float dy = g_renPose.m[13] - g_simPose.m[13];
        const float dz = g_renPose.m[14] - g_simPose.m[14];
        const float distSq = dx * dx + dy * dy + dz * dz;

        // Keep render-rate delta active only when render camera tracks the same entity/vehicle
        // as BfSound (<= 25m covers even fast jets over a 33ms tick, while rejecting free-cam/commander/respawn jumps).
        if (distSq <= 25.0f * 25.0f) {
            const float* xSim = &g_simPose.m[0];
            const float* ySim = &g_simPose.m[4];
            const float* zSim = &g_simPose.m[8];

            const float* yRen = &g_renPose.m[4];
            const float* zRen = &g_renPose.m[8];

            // BF2Audio.dll stores 3D sources as (dot(w, xSim), dot(w, ySim), -dot(w, zSim))
            // with listener at origin. Expressing render camera's (forward, up) in that frame:
            float at[3] = {
                 dot3(zRen, xSim),
                 dot3(zRen, ySim),
                -dot3(zRen, zSim),
            };
            float up[3] = {
                 dot3(yRen, xSim),
                 dot3(yRen, ySim),
                -dot3(yRen, zSim),
            };

            const float atLenSq = dot3(at, at);
            if (atLenSq > 0.25f) {
                const float invAt = 1.0f / std::sqrt(atLenSq);
                at[0] *= invAt;
                at[1] *= invAt;
                at[2] *= invAt;

                // Gram-Schmidt orthogonalize `up` against `at` so OpenAL never sees collinear vectors
                const float atDotUp = dot3(at, up);
                up[0] -= atDotUp * at[0];
                up[1] -= atDotUp * at[1];
                up[2] -= atDotUp * at[2];
                const float upLenSq = dot3(up, up);
                if (upLenSq > 0.25f) {
                    const float invUp = 1.0f / std::sqrt(upLenSq);
                    up[0] *= invUp;
                    up[1] *= invUp;
                    up[2] *= invUp;

                    orient[0] = at[0];
                    orient[1] = at[1];
                    orient[2] = at[2];
                    orient[3] = up[0];
                    orient[4] = up[1];
                    orient[5] = up[2];
                    wantIdentity = false;
                }
            }
        }
    }

    if (wantIdentity) {
        if (g_orientIsIdentity) return;
        std::memcpy(g_lastAppliedOrient, kIdentityOrient, sizeof(kIdentityOrient));
        g_orientIsIdentity = true;
        out.valid = true;
        out.isReset = true;
        out.seq = ++g_listenerNextSeq;
        out.fnGetCtx = g_cachedGetCtx;
        out.fnListenerfv = g_cachedListenerfv;
        std::memcpy(out.orient, kIdentityOrient, sizeof(kIdentityOrient));
        return;
    }

    // Skip redundant OpenAL commits when orientation didn't meaningfully change
    float maxDiff = 0.0f;
    for (int i = 0; i < 6; ++i) {
        float d = std::fabs(orient[i] - g_lastAppliedOrient[i]);
        if (d > maxDiff) maxDiff = d;
    }
    if (maxDiff < 1.0e-5f) return;

    std::memcpy(g_lastAppliedOrient, orient, sizeof(orient));
    g_orientIsIdentity = false;
    out.valid = true;
    out.isReset = false;
    out.seq = ++g_listenerNextSeq;
    out.fnGetCtx = g_cachedGetCtx;
    out.fnListenerfv = g_cachedListenerfv;
    std::memcpy(out.orient, orient, sizeof(orient));
}

void commitDeltaListenerOrientation(const PendingListenerCommit& c) {
    if (!c.valid || !c.fnGetCtx || !c.fnListenerfv) return;
    auto forceRetry = []() {
        AcquireSRWLockExclusive(&g_listenerLock);
        g_lastAppliedOrient[0] = 99.0f;
        g_orientIsIdentity = false;
        ReleaseSRWLockExclusive(&g_listenerLock);
    };

    AcquireSRWLockExclusive(&g_listenerCommitLock);
    if (c.seq < g_lastCommittedSeq) {
        ReleaseSRWLockExclusive(&g_listenerCommitLock);
        return;
    }
    if (g_bfSoundOpening.load(std::memory_order_acquire) || !c.fnGetCtx()) {
        ReleaseSRWLockExclusive(&g_listenerCommitLock);
        // Device opening or context not current; force the next update to retry committing.
        forceRetry();
        return;
    }
    c.fnListenerfv(kAlOrientation, c.orient);
    g_lastCommittedSeq = c.seq;
    ReleaseSRWLockExclusive(&g_listenerCommitLock);

    if (c.isReset) {
        g_renderListenerResets.fetch_add(1, std::memory_order_relaxed);
    } else {
        g_renderListenerUpdates.fetch_add(1, std::memory_order_relaxed);
    }
}

int buildOpenAlSoftAttribs(const OpenAlDeviceHandle& h, int* attribs, int maxAttribs) {
    int n = 0;
    const bool hasHrtfExt = h.fnAlcIsExt && h.fnAlcIsExt(h.dev, "ALC_SOFT_HRTF") != 0;
    const bool hasLimiterExt = h.fnAlcIsExt && h.fnAlcIsExt(h.dev, "ALC_SOFT_output_limiter") != 0;

    if (hasHrtfExt && (g_audioHrtf == 1 || g_audioHrtf == 2) && n + 3 <= maxAttribs) {
        attribs[n++] = kAlcHrtfSoft;
        attribs[n++] = (g_audioHrtf == 1) ? 1 : 0;

        if (g_audioHrtf == 1 && g_audioHrtfId >= 0 && h.fnAlcGetInt && n + 3 <= maxAttribs) {
            int numHrtf = 0;
            h.fnAlcGetInt(h.dev, kAlcNumHrtfSpecifiersSoft, 1, &numHrtf);
            if (g_audioHrtfId < numHrtf) {
                attribs[n++] = kAlcHrtfIdSoft;
                attribs[n++] = g_audioHrtfId;
            }
        }
    }
    if (hasLimiterExt && n + 3 <= maxAttribs) {
        attribs[n++] = kAlcOutputLimiterSoft;
        attribs[n++] = g_audioLimiter ? 1 : 0;
    }
    attribs[n] = 0;
    return n;
}

// ---------------------------------------------------------------------------
// 2. OpenAL Soft Detection, HRTF, Limiter & Parity Telemetry Sync
//    Zero BF2Audio.dll or BF2OpenAL.dll inline hooks (100% rhooks.dll safe).
//    Applies ALC_HRTF_SOFT (+ optional ALC_HRTF_ID_SOFT) & ALC_OUTPUT_LIMITER_SOFT
//    via alcResetDeviceSOFT whenever a new OpenAL Soft device/context appears
//    (startup or provider switch in Options). Degrades cleanly on stock Creative.
// ---------------------------------------------------------------------------
void syncOpenAlSoftDevice(bool forceReset, bool fromMainThread = false) {
    if (!g_openalCsInit || g_bfSoundOpening.load(std::memory_order_acquire)) return;

    EnterCriticalSection(&g_openalCs);
    if (g_bfSoundOpening.load(std::memory_order_acquire)) {
        LeaveCriticalSection(&g_openalCs);
        return;
    }

    OpenAlDeviceHandle h{};
    if (!findActiveOpenAlDevice(h)) {
        LeaveCriticalSection(&g_openalCs);
        return;
    }

    if (!forceReset && h.dev == g_configuredDevice.load(std::memory_order_acquire)) {
        LeaveCriticalSection(&g_openalCs);
        return;
    }

    const char* vendor = h.fnAlGetStr ? safeStr(h.fnAlGetStr(kAlVendor)) : "";
    const char* renderer = h.fnAlGetStr ? safeStr(h.fnAlGetStr(kAlRenderer)) : "";
    const char* version = h.fnAlGetStr ? safeStr(h.fnAlGetStr(kAlVersion)) : "";
    const char* devSpec = h.fnAlcGetStr ? safeStr(h.fnAlcGetStr(h.dev, kAlcDeviceSpecifier)) : "";
    const int eax3 = (h.fnAlIsExt && (h.fnAlIsExt("EAX3.0") || h.fnAlIsExt("EAX3.0Emulated"))) ? 1 : 0;
    const int eax5 = (h.fnAlIsExt && h.fnAlIsExt("EAX5.0")) ? 1 : 0;
    const bool hasHrtfExt = h.fnAlcIsExt && h.fnAlcIsExt(h.dev, "ALC_SOFT_HRTF") != 0;
    const bool hasLimiterExt = h.fnAlcIsExt && h.fnAlcIsExt(h.dev, "ALC_SOFT_output_limiter") != 0;
    const bool hasReopenExt = h.fnAlcIsExt && h.fnAlcIsExt(h.dev, "ALC_SOFT_reopen_device") != 0;
    const bool hasResamplerExt = h.fnAlIsExt && h.fnAlIsExt("AL_SOFT_source_resampler") != 0;

    // Wire up render-rate listener dispatch pointers for both OpenAL Soft and stock Creative
    setCachedListenerDispatch(h.fnAlcGetCtx, h.fnAlListenerfv);

    if (!hasHrtfExt) {
        g_isOpenAlSoft.store(false, std::memory_order_relaxed);
        g_lastHrtfStatus.store(-1, std::memory_order_relaxed);
        g_configuredDevice.store(h.dev, std::memory_order_release);
        if (g_logFn) {
            g_logFn("audio_openal: module=%s vendor=\"%s\" renderer=\"%s\" version=\"%s\" device=\"%s\" eax3=%d eax5=%d (stock/non-OpenAL-Soft; install OpenAL Soft BF2OpenAL.dll for HRTF, limiter & hot-plug)",
                    h.moduleName, vendor, renderer, version, devSpec, eax3, eax5);
        }
        LeaveCriticalSection(&g_openalCs);
        return;
    }

    g_isOpenAlSoft.store(true, std::memory_order_relaxed);

    auto fnReset = reinterpret_cast<FnAlcResetDeviceSOFT>(
        reinterpret_cast<void*>(GetProcAddress(h.mod, "alcResetDeviceSOFT")));
    if (!fnReset && h.fnAlcGetProc) {
        fnReset = reinterpret_cast<FnAlcResetDeviceSOFT>(h.fnAlcGetProc(h.dev, "alcResetDeviceSOFT"));
    }

    int attribs[12] = {0};
    const int attribCount = buildOpenAlSoftAttribs(h, attribs, 12);
    bool resetOk = false;
    if (fnReset && attribCount > 0) {
        // Lock order: g_openalCs -> g_audioUpdateLock -> g_listenerCommitLock (matches hookBfSoundOpen).
        AcquireSRWLockExclusive(&g_audioUpdateLock);
        AcquireSRWLockExclusive(&g_listenerCommitLock);
        resetOk = (fnReset(h.dev, attribs) != 0);
        ReleaseSRWLockExclusive(&g_listenerCommitLock);
        ReleaseSRWLockExclusive(&g_audioUpdateLock);
        if (resetOk) {
            g_hrtfResets.fetch_add(1, std::memory_order_relaxed);
        }
    }

    int hrtfStatus = -1;
    int numHrtf = 0;
    int freq = 0;
    int monoSrc = 0;
    int stereoSrc = 0;
    int limiterState = -1;
    if (h.fnAlcGetInt) {
        h.fnAlcGetInt(h.dev, kAlcHrtfStatusSoft, 1, &hrtfStatus);
        h.fnAlcGetInt(h.dev, kAlcNumHrtfSpecifiersSoft, 1, &numHrtf);
        h.fnAlcGetInt(h.dev, kAlcFrequency, 1, &freq);
        h.fnAlcGetInt(h.dev, kAlcMonoSources, 1, &monoSrc);
        h.fnAlcGetInt(h.dev, kAlcStereoSources, 1, &stereoSrc);
        if (hasLimiterExt) {
            h.fnAlcGetInt(h.dev, kAlcOutputLimiterSoft, 1, &limiterState);
        }
    }
    const char* hrtfName = h.fnAlcGetStr ? safeStr(h.fnAlcGetStr(h.dev, kAlcHrtfSpecifierSoft)) : "";

    // Query active OpenAL parity parameters (distance model, Doppler, speed of sound, resampler)
    const int distModel = h.fnAlGetInt ? h.fnAlGetInt(kAlDistanceModel) : -1;
    const float dopplerFactor = h.fnAlGetFlt ? h.fnAlGetFlt(kAlDopplerFactor) : -1.0f;
    const float speedOfSound = h.fnAlGetFlt ? h.fnAlGetFlt(kAlSpeedOfSound) : -1.0f;
    const char* resamplerName = "default";
    if (hasResamplerExt && h.fnAlGetInt) {
        int defResampler = h.fnAlGetInt(kAlDefaultResamplerSoft);
        auto fnAlGetStri = reinterpret_cast<FnAlGetStringiSOFT>(
            reinterpret_cast<void*>(GetProcAddress(h.mod, "alGetStringiSOFT")));
        if (fnAlGetStri) {
            const char* rn = fnAlGetStri(kAlResamplerNameSoft, defResampler);
            if (rn && rn[0]) resamplerName = rn;
        }
    }

    // Read effective BF2Audio.dll SoundEngine voice cap & active EAX version on main thread
    // (never invoke engine virtual methods from background monitor threads).
    int effVoices = g_lastEffectiveVoices.load(std::memory_order_relaxed);
    int eaxVer = g_lastEaxVersion.load(std::memory_order_relaxed);
    if (fromMainThread && g_exeBase) {
        void* bfSound = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_BF2Sound);
        int v = readEffectiveSoundEngineVoices(bfSound);
        if (v >= 0) {
            effVoices = v;
            g_lastEffectiveVoices.store(effVoices, std::memory_order_relaxed);
        }
        int ev = readSoundEngineEaxVersion(bfSound);
        if (ev >= 0) {
            eaxVer = ev;
            g_lastEaxVersion.store(eaxVer, std::memory_order_relaxed);
        }
    }

    g_lastHrtfStatus.store(hrtfStatus, std::memory_order_relaxed);
    g_configuredDevice.store(h.dev, std::memory_order_release);

    if (g_logFn) {
        g_logFn("audio_openal: module=%s vendor=\"%s\" renderer=\"%s\" version=\"%s\" device=\"%s\" freq=%dHz sources=%d+%d eff_voices=%d eax_ver=%d eax_cap=%d/%d hrtf_req=%s(id=%d) reset_ok=%d hrtf_status=%s hrtf_name=\"%s\"(avail=%d) limiter=%d resampler=\"%s\" dist_model=%s doppler=%.2f sos=%.1f reopen_ext=%d",
                h.moduleName, vendor, renderer, version, devSpec, freq, monoSrc, stereoSrc, effVoices,
                eaxVer, eax3, eax5, hrtfReqName(g_audioHrtf), g_audioHrtfId, resetOk ? 1 : 0,
                hrtfStatusName(hrtfStatus), hrtfName, numHrtf, limiterState, resamplerName,
                distanceModelName(distModel), dopplerFactor, speedOfSound, hasReopenExt ? 1 : 0);

        // If user has custom .mhr HRTF tables installed, list their indices for audio_hrtf_id
        if (numHrtf > 1) {
            auto fnAlcGetStri = reinterpret_cast<FnAlcGetStringiSOFT>(
                reinterpret_cast<void*>(GetProcAddress(h.mod, "alcGetStringiSOFT")));
            if (!fnAlcGetStri && h.fnAlcGetProc) {
                fnAlcGetStri = reinterpret_cast<FnAlcGetStringiSOFT>(
                    h.fnAlcGetProc(h.dev, "alcGetStringiSOFT"));
            }
            if (fnAlcGetStri) {
                std::string list;
                const int maxShow = std::min(numHrtf, 16);
                for (int i = 0; i < maxShow; ++i) {
                    if (i > 0) list += ", ";
                    list += std::to_string(i) + "=\"" + safeStr(fnAlcGetStri(h.dev, kAlcHrtfSpecifierSoft, i)) + "\"";
                }
                g_logFn("audio_openal: available HRTF profiles: %s", list.c_str());
            }
        }
    }

    LeaveCriticalSection(&g_openalCs);
}

bool tryReopenOpenAlSoftDevice() {
    if (!g_openalCsInit || g_bfSoundOpening.load(std::memory_order_acquire)) return false;

    EnterCriticalSection(&g_openalCs);
    if (g_bfSoundOpening.load(std::memory_order_acquire)) {
        LeaveCriticalSection(&g_openalCs);
        return false;
    }

    OpenAlDeviceHandle h{};
    if (!findActiveOpenAlDevice(h)) {
        LeaveCriticalSection(&g_openalCs);
        return false;
    }

    auto fnReopen = reinterpret_cast<FnAlcReopenDeviceSOFT>(
        reinterpret_cast<void*>(GetProcAddress(h.mod, "alcReopenDeviceSOFT")));
    if (!fnReopen && h.fnAlcGetProc) {
        fnReopen = reinterpret_cast<FnAlcReopenDeviceSOFT>(h.fnAlcGetProc(h.dev, "alcReopenDeviceSOFT"));
    }

    bool ok = false;
    if (fnReopen) {
        int attribs[12] = {0};
        const int attribCount = buildOpenAlSoftAttribs(h, attribs, 12);
        // Lock order: g_openalCs -> g_audioUpdateLock -> g_listenerCommitLock (matches hookBfSoundOpen).
        AcquireSRWLockExclusive(&g_audioUpdateLock);
        AcquireSRWLockExclusive(&g_listenerCommitLock);
        const char reopenRc = fnReopen(h.dev, nullptr, attribCount > 0 ? attribs : nullptr);
        ReleaseSRWLockExclusive(&g_listenerCommitLock);
        ReleaseSRWLockExclusive(&g_audioUpdateLock);
        if (reopenRc != 0) {
            ok = true;
            g_openalReopens.fetch_add(1, std::memory_order_relaxed);
            int hrtfStatus = -1;
            if (h.fnAlcGetInt && h.fnAlcIsExt && h.fnAlcIsExt(h.dev, "ALC_SOFT_HRTF")) {
                h.fnAlcGetInt(h.dev, kAlcHrtfStatusSoft, 1, &hrtfStatus);
                g_lastHrtfStatus.store(hrtfStatus, std::memory_order_relaxed);
            }
            if (g_logFn) {
                g_logFn("audio_hotplug: reopened OpenAL Soft device via %s (hrtf_status=%s)",
                        h.moduleName, hrtfStatusName(hrtfStatus));
            }
        }
    }

    LeaveCriticalSection(&g_openalCs);
    return ok;
}

// ---------------------------------------------------------------------------
// 1. Voice Starvation Relief & OpenAL Device Lifecycle Sync
//    Hooks PRBF2.exe 0x007DE290: BfSound::open(int quality, const std::string& provider, int maxVoices).
//    - Retail AudioSettings maps Low/Med/High/UltraHigh to 16/32/32/128 and forces Software Audio
//      from UltraHigh down to High (32 voices). Lifting maxVoices here lets BF2Audio.dll's
//      SoundEngine::setMaxVoices automatically grant up to (provider->getMaxVoices() - 1) = 127
//      simultaneous voices on OpenAL Soft (or the driver's safe cap on stock Creative).
//    - Invalidates cached OpenAL dispatch pointers before provider close and syncs HRTF/limiter
//      immediately after provider open (zero 250ms poll delay, zero stale DLL pointer risk).
// ---------------------------------------------------------------------------
int __fastcall hookBfSoundOpen(void* thisPtr, void* /*edx*/,
                               int quality, const void* providerStr, int maxVoices) {
    g_bfSoundOpenCalls.fetch_add(1, std::memory_order_relaxed);

    int useVoices = maxVoices;
    if (g_audioMaxVoices > 0 && useVoices != g_audioMaxVoices) {
        useVoices = g_audioMaxVoices;
        g_voiceCapLifts.fetch_add(1, std::memory_order_relaxed);
    }

    const std::string reqProvider = readVc71String(providerStr);
    const std::string mappedProvider = reqProvider.empty()
        ? reqProvider
        : remapProviderForEax(reqProvider, g_audioEax);
    Vc71String mappedVcStr{};
    const void* useProviderPtr = providerStr;
    if (!mappedProvider.empty() && mappedProvider != reqProvider && mappedProvider.size() <= 15) {
        mappedVcStr = makeVc71SsoString(mappedProvider);
        useProviderPtr = &mappedVcStr;
        g_eaxRemaps.fetch_add(1, std::memory_order_relaxed);
    }

    int rc = 0;
    {
        ScopedAtomicFlag openingGuard(g_bfSoundOpening);
        // Serialize against audioMonitorThread / hotplug reopen so no background thread can
        // dereference an ALCdevice* while BF2Audio closes and recreates the OpenAL provider.
        if (g_openalCsInit) EnterCriticalSection(&g_openalCs);
        // Drain any in-flight BfSound::update & alListenerfv commit before provider teardown
        AcquireSRWLockExclusive(&g_audioUpdateLock);
        AcquireSRWLockExclusive(&g_listenerCommitLock);
        ReleaseSRWLockExclusive(&g_listenerCommitLock);
        ReleaseSRWLockExclusive(&g_audioUpdateLock);

        // Invalidate cached listener dispatch before BF2Audio closes/recreates the OpenAL provider
        setCachedListenerDispatch(nullptr, nullptr);
        g_configuredDevice.store(nullptr, std::memory_order_release);
        g_hotplugReopenPending.store(false, std::memory_order_release);
        g_bootVoiceLiftChecked.store(false, std::memory_order_release);
        g_bootEaxSyncChecked.store(true, std::memory_order_release);

        rc = g_origBfSoundOpen(thisPtr, quality, useProviderPtr, useVoices);
        if (g_openalCsInit) LeaveCriticalSection(&g_openalCs);
    }

    int effVoices = readEffectiveSoundEngineVoices(thisPtr);
    if (effVoices >= 0) {
        g_lastEffectiveVoices.store(effVoices, std::memory_order_relaxed);
    }
    int eaxVer = readSoundEngineEaxVersion(thisPtr);
    if (eaxVer >= 0) {
        g_lastEaxVersion.store(eaxVer, std::memory_order_relaxed);
    }
    if (g_logFn) {
        g_logFn("audio_voices: BfSound::open(quality=%d, prov=\"%s\"->\"%s\", req=%d -> use=%d) rc=%d effective_voices=%d eax_ver=%d",
                quality, reqProvider.c_str(), mappedProvider.c_str(),
                maxVoices, useVoices, rc, effVoices, eaxVer);
    }

    // Immediately configure OpenAL Soft HRTF, limiter & render-rate listener pointers
    syncOpenAlSoftDevice(false, true);
    return rc;
}

// Retail PRBF2.exe opens BfSound at startup (with hidden Audio.con setEnableEAX 1) BEFORE
// RendDX9.dll triggers Direct3DCreate9 -> d3d9.dll -> pr_qol.dll. Re-sync the boot provider
// once on the main thread when the active EAX state disagrees with audio_eax.
void maybeSyncBootEaxProvider(void* bfSound) {
    if (!bfSound || !g_origBfSoundOpen) return;
    if (g_bootEaxSyncChecked.exchange(true, std::memory_order_acq_rel)) return;

    void* se = getSoundEnginePtr(bfSound);
    if (!se || !isReadable(se, 0x158)) return;
    const uint8_t initialized = *reinterpret_cast<const uint8_t*>(reinterpret_cast<const uint8_t*>(se) + 0x04);
    if (!initialized) return;

    const int curEaxVer = readSoundEngineEaxVersion(bfSound);
    if (curEaxVer >= 0) {
        g_lastEaxVersion.store(curEaxVer, std::memory_order_relaxed);
    }

    // BfSound::m_providerName sits at +0x44 (verified at PRBF2.exe 0x007DE2BB)
    const std::string curProv = readVc71String(reinterpret_cast<const uint8_t*>(bfSound) + 0x44);
    if (curProv.empty()) return;
    const std::string mapped = remapProviderForEax(curProv, g_audioEax);
    if (mapped.empty() || mapped == curProv) return;

    int quality = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(se) + 0x08);
    quality = std::clamp(quality, 0, 2);
    int curVoices = readEffectiveSoundEngineVoices(bfSound);
    int reqVoices = (g_audioMaxVoices > 0) ? g_audioMaxVoices : ((curVoices > 0) ? curVoices : 32);

    if (g_logFn) {
        g_logFn("audio_eax: boot provider \"%s\" (eax_ver=%d) disagrees with audio_eax=%d; switching to \"%s\"",
                curProv.c_str(), curEaxVer, g_audioEax ? 1 : 0, mapped.c_str());
    }
    Vc71String curVcStr = makeVc71SsoString(curProv);
    hookBfSoundOpen(bfSound, nullptr, quality, &curVcStr, reqVoices);
}

bool applyBfSoundOpenHook(uintptr_t exeBase, LogFn logFn) {
    // 0x007DE290: 55 8b ec 53 8b d9
    static const uint8_t kExpected[6] = {0x55, 0x8B, 0xEC, 0x53, 0x8B, 0xD9};
    void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_BF2Sound_Open);
    void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookBfSoundOpen),
                                kExpected, sizeof(kExpected),
                                reinterpret_cast<void**>(&g_origBfSoundOpen));
    if (!tramp) {
        if (logFn) logFn("audio_voices: prologue mismatch at %p", target);
        return false;
    }
    if (logFn) logFn("audio_voices: hooked BfSound::open at %p (audio_max_voices=%d)", target, g_audioMaxVoices);
    return true;
}

// ---------------------------------------------------------------------------
// 2. Doppler Teleport & Supersonic Velocity Spike Clamp + Sim Pose Capture
//    Hooks PRBF2.exe 0x007DEAE0: BfSound::update(int steps, const Mat4& listener,
//    const Vec3& velocity, bool windActive).
//    Runs cleanly with both vanilla main-thread audio and pr_opti overlap_opt.
// ---------------------------------------------------------------------------
void __fastcall hookBfSoundUpdate4(void* thisPtr, void* /*edx*/, int steps,
                                   const Mat4f* listener, const Vec3f* velocity,
                                   uint32_t windActive) {
    if (g_hotplugReopenPending.exchange(false, std::memory_order_acq_rel)) {
        tryReopenOpenAlSoftDevice();
    }
    maybeSyncBootEaxProvider(thisPtr);
    if (g_configuredDevice.load(std::memory_order_acquire) == nullptr) {
        syncOpenAlSoftDevice(false, true);
    }
    maybeLiftBootVoiceCap(thisPtr);

    if (!listener || !velocity || steps <= 0) {
        AcquireSRWLockShared(&g_audioUpdateLock);
        g_origBfSoundUpdate4(thisPtr, steps, listener, velocity, windActive);
        ReleaseSRWLockShared(&g_audioUpdateLock);
        return;
    }

    Mat4f safeListener{};
    const Mat4f* useListener = listener;
    Vec3f cleanVel = *velocity;
    bool validPose = isFiniteMat4(*listener);

    if (!validPose) {
        AcquireSRWLockShared(&g_audioUpdateLock);
        if (g_fixAudioDoppler) {
            safeListener = Mat4f{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}};
            useListener = &safeListener;
            cleanVel = Vec3f{0.0f, 0.0f, 0.0f};
            g_prevPosValid = false;
            g_dopplerSpeedClamps.fetch_add(1, std::memory_order_relaxed);
            g_origBfSoundUpdate4(thisPtr, steps, useListener, &cleanVel, windActive);
        } else {
            g_origBfSoundUpdate4(thisPtr, steps, listener, velocity, windActive);
        }
        ReleaseSRWLockShared(&g_audioUpdateLock);
        return;
    }

    if (g_fixAudioDoppler) {
        const float px = listener->m[12];
        const float py = listener->m[13];
        const float pz = listener->m[14];

        bool teleported = false;
        if (g_prevPosValid) {
            const float dx = px - g_prevPos[0];
            const float dy = py - g_prevPos[1];
            const float dz = pz - g_prevPos[2];
            const float distSq = dx * dx + dy * dy + dz * dz;
            // > 100m single-step jump = spawn, deathcam, UAV, or camera/seat teleport
            if (distSq > 100.0f * 100.0f) {
                teleported = true;
            }
        }
        g_prevPos[0] = px;
        g_prevPos[1] = py;
        g_prevPos[2] = pz;
        g_prevPosValid = true;

        if (teleported) {
            if (cleanVel.x != 0.0f || cleanVel.y != 0.0f || cleanVel.z != 0.0f) {
                g_dopplerTeleportClamps.fetch_add(1, std::memory_order_relaxed);
            }
            cleanVel = Vec3f{0.0f, 0.0f, 0.0f};
        } else if (!std::isfinite(cleanVel.x) || !std::isfinite(cleanVel.y) || !std::isfinite(cleanVel.z)) {
            cleanVel = Vec3f{0.0f, 0.0f, 0.0f};
            g_dopplerSpeedClamps.fetch_add(1, std::memory_order_relaxed);
        } else {
            // OpenAL's Doppler denominator approaches 0 near AL_SPEED_OF_SOUND (~343.3 m/s).
            // Clamping listener velocity <= 300 m/s prevents sonic pitch blowups while
            // preserving authentic subsonic helicopter/jet Doppler.
            const float speedSq = cleanVel.x * cleanVel.x + cleanVel.y * cleanVel.y + cleanVel.z * cleanVel.z;
            constexpr float kMaxSafeSpeed = 300.0f;
            if (speedSq > kMaxSafeSpeed * kMaxSafeSpeed) {
                const float scale = kMaxSafeSpeed / std::sqrt(speedSq);
                cleanVel.x *= scale;
                cleanVel.y *= scale;
                cleanVel.z *= scale;
                g_dopplerSpeedClamps.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }

    AcquireSRWLockShared(&g_audioUpdateLock);
    g_origBfSoundUpdate4(thisPtr, steps, useListener, &cleanVel, windActive);
    ReleaseSRWLockShared(&g_audioUpdateLock);

    // Immediately record the new 30Hz sim listener pose and resynchronize OpenAL's delta
    // AL_ORIENTATION so newly uploaded listener-relative sources never double-rotate for a frame.
    if (g_audioRenderListener) {
        const int64_t now = qpcNow();
        PendingListenerCommit commit{};
        AcquireSRWLockExclusive(&g_listenerLock);
        g_simPose = *useListener;
        g_simPoseValid = true;
        g_simPoseQpc = now;
        applyDeltaListenerOrientationLocked(now, commit);
        ReleaseSRWLockExclusive(&g_listenerLock);
        commitDeltaListenerOrientation(commit);
    }
}

bool applyBfSoundUpdateHook(uintptr_t exeBase, LogFn logFn) {
    // 0x007DEAE0: 55 8b ec 56 8b f1
    static const uint8_t kExpected[6] = {0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1};
    void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_BF2Sound_UpdateDemo);
    void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookBfSoundUpdate4),
                                kExpected, sizeof(kExpected),
                                reinterpret_cast<void**>(&g_origBfSoundUpdate4));
    if (!tramp) {
        if (logFn) logFn("audio_update: prologue mismatch at %p", target);
        return false;
    }
    if (logFn) {
        logFn("audio_update: hooked BfSound::update at %p (doppler=%d render_listener=%d)",
              target, g_fixAudioDoppler ? 1 : 0, g_audioRenderListener ? 1 : 0);
    }
    return true;
}

// ---------------------------------------------------------------------------
// 3. Render-Rate Main Camera Hook (RendDX9.dll + 0x03022D -> 0x10038C30)
//    Runs strictly once per render frame for Renderer::getMainRenderView()
//    (never water reflection, envmap, or shadow passes), after frame interpolation
//    and input_qol pre-render WM_INPUT drain, and before overlap_opt's audio lane.
// ---------------------------------------------------------------------------
void __fastcall hookRendererSetCamMat(void* thisPtr, void* /*edx*/, const Mat4f* camMat) {
    g_origRaSetCamMat(thisPtr, camMat);

    if (!g_audioRenderListener || !camMat || !isFiniteMat4(*camMat)) return;

    const int64_t now = qpcNow();
    PendingListenerCommit commit{};
    AcquireSRWLockExclusive(&g_listenerLock);
    g_renPose = *camMat;
    g_renPoseValid = true;
    g_renPoseQpc = now;
    applyDeltaListenerOrientationLocked(now, commit);
    ReleaseSRWLockExclusive(&g_listenerLock);
    commitDeltaListenerOrientation(commit);
}

bool applyRenderListenerHook(uintptr_t rendBase, LogFn logFn) {
    // 0x1003022D: e8 fe 89 00 00  call 0x10038c30
    static const uint8_t kExpected[5] = {0xE8, 0xFE, 0x89, 0x00, 0x00};
    void* callSite = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kCallSite_Renderer_SetCamMat);
    if (!verifyBytes(callSite, kExpected, sizeof(kExpected))) {
        if (logFn) logFn("audio_render_listener: call-site mismatch at %p", callSite);
        return false;
    }
    g_origRaSetCamMat = reinterpret_cast<FnRaSetCamMat>(rendBase + proffsets::renddx9::kFn_RaConst_SetCamMat);
    if (!patchCall(callSite, reinterpret_cast<const void*>(&hookRendererSetCamMat))) {
        if (logFn) logFn("audio_render_listener: patchCall failed at %p", callSite);
        return false;
    }
    if (logFn) {
        logFn("audio_render_listener: hooked Renderer::render main camera call at %p", callSite);
    }
    return true;
}

// ---------------------------------------------------------------------------
// 4. Audio Device Hot-Plug Monitor (IMMNotificationClient) + OpenAL Watcher
//    - Re-applies WASAPI volume ducking/earplugs when Windows default output changes
//    - Invokes OpenAL Soft's alcReopenDeviceSOFT (preserving HRTF & limiter)
//    - Periodically detects newly opened OpenAL devices (startup / Options change)
//    - Zero BF2Audio.dll hooking (100% compatible with rhooks.dll obstruction)
// ---------------------------------------------------------------------------
class EndpointChangeClient final : public IMMNotificationClient {
public:
    ULONG STDMETHODCALLTYPE AddRef() override {
        return static_cast<ULONG>(refCount_.fetch_add(1, std::memory_order_relaxed) + 1);
    }

    ULONG STDMETHODCALLTYPE Release() override {
        ULONG n = static_cast<ULONG>(refCount_.fetch_sub(1, std::memory_order_acq_rel) - 1);
        if (n == 0) delete this;
        return n;
    }

    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }

    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role,
                                                     LPCWSTR pwstrDefaultDeviceId) override {
        if (flow != eRender || role != eConsole) return S_OK;
        std::wstring id = pwstrDefaultDeviceId ? std::wstring(pwstrDefaultDeviceId) : std::wstring();
        AcquireSRWLockExclusive(&lastDeviceLock_);
        if (!id.empty() && id == lastDeviceId_) {
            ReleaseSRWLockExclusive(&lastDeviceLock_);
            return S_OK;
        }
        lastDeviceId_ = id;
        ReleaseSRWLockExclusive(&lastDeviceLock_);

        g_hotplugEvents.fetch_add(1, std::memory_order_relaxed);
        if (g_logFn) {
            g_logFn("audio_hotplug: default render endpoint changed");
        }
        if (!g_audioMonitorStop.load(std::memory_order_acquire)) {
            // Defer alcReopenDeviceSOFT to the main thread's next BfSound::update tick so
            // OpenAL device reopen never races with BF2Audio.dll or main-thread alListenerfv.
            g_hotplugReopenPending.store(true, std::memory_order_release);
            notifyAudioEndpointChanged();
        }
        return S_OK;
    }

private:
    std::atomic<LONG> refCount_{1};
    SRWLOCK lastDeviceLock_ = SRWLOCK_INIT;
    std::wstring lastDeviceId_;
};

HANDLE g_audioMonitorStopEvent = nullptr;
HANDLE g_audioMonitorThread = nullptr;

DWORD WINAPI audioMonitorThread(LPVOID) {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = SUCCEEDED(coHr);

    IMMDeviceEnumerator* enumerator = nullptr;
    EndpointChangeClient* client = nullptr;
    bool registered = false;

    if (g_audioHotplug) {
        HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                      __uuidof(IMMDeviceEnumerator),
                                      reinterpret_cast<void**>(&enumerator));
        if (SUCCEEDED(hr) && enumerator) {
            client = new EndpointChangeClient();
            if (SUCCEEDED(enumerator->RegisterEndpointNotificationCallback(client))) {
                registered = true;
                if (g_logFn) {
                    g_logFn("audio_hotplug: IMMNotificationClient registered");
                }
            }
        }
    }

    // Watch for initial OpenAL device creation during startup/menu before BfSound::update runs.
    // Once configured, hookBfSoundOpen / hookBfSoundUpdate4 manage sync & hotplug on the main thread
    // so this background thread never calls OpenAL concurrently with active gameplay audio.
    while (!g_audioMonitorStop.load(std::memory_order_acquire) && g_audioMonitorStopEvent) {
        if (!g_bfSoundOpening.load(std::memory_order_acquire) &&
            g_configuredDevice.load(std::memory_order_acquire) == nullptr) {
            syncOpenAlSoftDevice(false, false);
        }
        const DWORD waitMs = (g_configuredDevice.load(std::memory_order_acquire) == nullptr) ? 250u : 2000u;
        if (WaitForSingleObject(g_audioMonitorStopEvent, waitMs) != WAIT_TIMEOUT) {
            break;
        }
    }

    if (registered && enumerator && client) {
        enumerator->UnregisterEndpointNotificationCallback(client);
    }
    if (client) client->Release();
    if (enumerator) enumerator->Release();
    if (needUninit) CoUninitialize();
    return 0;
}

} // namespace

void installAudioQol(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    g_exeBase = exeBase;
    g_logFn = logFn;
    g_fixAudioDoppler = cfg.fixAudioDoppler;
    g_audioHotplug = cfg.audioHotplug;
    g_audioRenderListener = cfg.audioRenderListener;
    g_audioMaxVoices = cfg.audioMaxVoices;
    g_audioHrtf = cfg.audioHrtf;
    g_audioHrtfId = cfg.audioHrtfId;
    g_audioEax = cfg.audioEax;
    g_audioLimiter = cfg.audioLimiter;

    LARGE_INTEGER freq{};
    QueryPerformanceFrequency(&freq);
    g_qpcFreq = (freq.QuadPart > 0) ? freq.QuadPart : 1;

    if (!g_openalCsInit) {
        InitializeCriticalSection(&g_openalCs);
        g_openalCsInit = true;
    }

    if (exeBase) {
        applyBfSoundOpenHook(exeBase, logFn);
        // Sync boot EAX provider immediately on main thread (before menu/level sound loading
        // and before audioMonitorThread spawns) if PRBF2.exe already opened BfSound at startup.
        void** pBfSound = reinterpret_cast<void**>(exeBase + proffsets::exe::kGlobal_BF2Sound);
        if (isReadable(pBfSound, sizeof(void*)) && *pBfSound) {
            maybeSyncBootEaxProvider(*pBfSound);
        }
    }

    if (exeBase && (cfg.fixAudioDoppler || cfg.audioRenderListener)) {
        applyBfSoundUpdateHook(exeBase, logFn);
    }

    if (rendBase && cfg.audioRenderListener) {
        applyRenderListenerHook(rendBase, logFn);
    }

    g_audioMonitorStop.store(false, std::memory_order_release);
    g_audioMonitorStopEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    if (g_audioMonitorStopEvent) {
        g_audioMonitorThread = CreateThread(nullptr, 0, &audioMonitorThread, nullptr, 0, nullptr);
        if (g_audioMonitorThread) {
            SetThreadPriority(g_audioMonitorThread, THREAD_PRIORITY_BELOW_NORMAL);
        }
    }
}

void shutdownAudioQol() {
    setCachedListenerDispatch(nullptr, nullptr);
    g_audioMonitorStop.store(true, std::memory_order_release);
    if (g_audioMonitorStopEvent) {
        SetEvent(g_audioMonitorStopEvent);
    }
    bool threadStopped = (g_audioMonitorThread == nullptr);
    if (g_audioMonitorThread) {
        if (WaitForSingleObject(g_audioMonitorThread, 500) == WAIT_OBJECT_0) {
            threadStopped = true;
            CloseHandle(g_audioMonitorThread);
            g_audioMonitorThread = nullptr;
        }
    }
    if (threadStopped) {
        if (g_audioMonitorStopEvent) {
            CloseHandle(g_audioMonitorStopEvent);
            g_audioMonitorStopEvent = nullptr;
        }
        if (g_openalCsInit) {
            DeleteCriticalSection(&g_openalCs);
            g_openalCsInit = false;
        }
    }
}

void logAudioQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("audio_stats: doppler_teleport_clamps=%u doppler_speed_clamps=%u hotplug_events=%u openal_reopens=%u bfsound_opens=%u eax_remaps=%u eax_ver=%d voice_lifts=%u effective_voices=%d render_listener_updates=%llu render_listener_resets=%llu openal_soft=%d hrtf_resets=%u hrtf_status=%s",
          g_dopplerTeleportClamps.load(std::memory_order_relaxed),
          g_dopplerSpeedClamps.load(std::memory_order_relaxed),
          g_hotplugEvents.load(std::memory_order_relaxed),
          g_openalReopens.load(std::memory_order_relaxed),
          g_bfSoundOpenCalls.load(std::memory_order_relaxed),
          g_eaxRemaps.load(std::memory_order_relaxed),
          g_lastEaxVersion.load(std::memory_order_relaxed),
          g_voiceCapLifts.load(std::memory_order_relaxed),
          g_lastEffectiveVoices.load(std::memory_order_relaxed),
          static_cast<unsigned long long>(g_renderListenerUpdates.load(std::memory_order_relaxed)),
          static_cast<unsigned long long>(g_renderListenerResets.load(std::memory_order_relaxed)),
          g_isOpenAlSoft.load(std::memory_order_relaxed) ? 1 : 0,
          g_hrtfResets.load(std::memory_order_relaxed),
          hrtfStatusName(g_lastHrtfStatus.load(std::memory_order_relaxed)));
}

} // namespace prqol
