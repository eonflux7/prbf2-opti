#include "audio_qol.h"

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>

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

using FnBfSoundUpdate4 = void(__thiscall*)(void* thisPtr, int steps, const Mat4f* listener,
                                           const Vec3f* velocity, uint32_t windActive);

// OpenAL / OpenAL Soft dynamic API types & constants (zero link-time dependency, zero BF2Audio.dll hooks)
using FnAlcGetCurrentContext   = void*       (__cdecl*)();
using FnAlcGetContextsDevice   = void*       (__cdecl*)(void* ctx);
using FnAlcIsExtensionPresent  = char        (__cdecl*)(void* dev, const char* extName);
using FnAlcGetProcAddress      = void*       (__cdecl*)(void* dev, const char* funcName);
using FnAlcGetString           = const char* (__cdecl*)(void* dev, int param);
using FnAlcGetIntegerv         = void        (__cdecl*)(void* dev, int param, int size, int* values);
using FnAlcResetDeviceSOFT     = char        (__cdecl*)(void* dev, const int* attribs);
using FnAlcReopenDeviceSOFT    = char        (__cdecl*)(void* dev, const char* deviceName, const int* attribs);
using FnAlGetString            = const char* (__cdecl*)(int param);
using FnAlIsExtensionPresent   = char        (__cdecl*)(const char* extName);

constexpr int kAlcDeviceSpecifier       = 0x1005;
constexpr int kAlcFrequency             = 0x1007;
constexpr int kAlcHrtfSoft              = 0x1992;
constexpr int kAlcHrtfStatusSoft        = 0x1993;
constexpr int kAlcNumHrtfSpecifiersSoft = 0x1994;
constexpr int kAlcHrtfSpecifierSoft     = 0x1995;
constexpr int kAlcOutputLimiterSoft     = 0x199A;

constexpr int kAlcHrtfDisabledSoft          = 0x0000;
constexpr int kAlcHrtfEnabledSoft           = 0x0001;
constexpr int kAlcHrtfDeniedSoft            = 0x0002;
constexpr int kAlcHrtfRequiredSoft          = 0x0003;
constexpr int kAlcHrtfHeadphonesDetected    = 0x0004;
constexpr int kAlcHrtfUnsupportedFormatSoft = 0x0005;

constexpr int kAlVendor   = 0xB001;
constexpr int kAlVersion  = 0xB002;
constexpr int kAlRenderer = 0xB003;

FnBfSoundUpdate4 g_origBfSoundUpdate4 = nullptr;
LogFn g_logFn = nullptr;

int  g_audioHrtf = 1;      // 0 = auto/alsoft.ini, 1 = on, 2 = off
bool g_audioLimiter = true;
bool g_audioHotplug = true;

// Listener teleport/velocity guard state (BfSound::update runs non-reentrantly)
bool  g_prevPosValid = false;
float g_prevPos[3]   = {0.0f, 0.0f, 0.0f};

// OpenAL Soft device sync state (guarded by g_openalCs)
CRITICAL_SECTION g_openalCs{};
bool             g_openalCsInit = false;
std::atomic<void*>    g_configuredDevice{nullptr};
std::atomic<bool>     g_isOpenAlSoft{false};
std::atomic<int>      g_lastHrtfStatus{-1};
std::atomic<uint32_t> g_hrtfResets{0};

std::atomic<uint32_t> g_dopplerTeleportClamps{0};
std::atomic<uint32_t> g_dopplerSpeedClamps{0};
std::atomic<uint32_t> g_hotplugEvents{0};
std::atomic<uint32_t> g_openalReopens{0};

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

inline bool isFiniteMat4(const Mat4f& mat) {
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(mat.m[i])) return false;
    }
    return true;
}

struct OpenAlDeviceHandle {
    const char* moduleName = nullptr;
    HMODULE mod = nullptr;
    void* ctx = nullptr;
    void* dev = nullptr;
    FnAlcIsExtensionPresent fnAlcIsExt = nullptr;
    FnAlcGetProcAddress fnAlcGetProc = nullptr;
    FnAlcGetString fnAlcGetStr = nullptr;
    FnAlcGetIntegerv fnAlcGetInt = nullptr;
    FnAlGetString fnAlGetStr = nullptr;
    FnAlIsExtensionPresent fnAlIsExt = nullptr;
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
        out.fnAlIsExt = reinterpret_cast<FnAlIsExtensionPresent>(
            reinterpret_cast<void*>(GetProcAddress(mod, "alIsExtensionPresent")));
        return true;
    }
    return false;
}

int buildOpenAlSoftAttribs(const OpenAlDeviceHandle& h, int* attribs, int maxAttribs) {
    int n = 0;
    const bool hasHrtfExt = h.fnAlcIsExt && h.fnAlcIsExt(h.dev, "ALC_SOFT_HRTF") != 0;
    const bool hasLimiterExt = h.fnAlcIsExt && h.fnAlcIsExt(h.dev, "ALC_SOFT_output_limiter") != 0;

    if (hasHrtfExt && (g_audioHrtf == 1 || g_audioHrtf == 2) && n + 3 <= maxAttribs) {
        attribs[n++] = kAlcHrtfSoft;
        attribs[n++] = (g_audioHrtf == 1) ? 1 : 0;
    }
    if (hasLimiterExt && n + 3 <= maxAttribs) {
        attribs[n++] = kAlcOutputLimiterSoft;
        attribs[n++] = g_audioLimiter ? 1 : 0;
    }
    attribs[n] = 0;
    return n;
}

// ---------------------------------------------------------------------------
// 2. OpenAL Soft Detection, HRTF & Output Limiter Sync
//    Zero BF2Audio.dll or BF2OpenAL.dll inline hooks (100% rhooks.dll safe).
//    Applies ALC_HRTF_SOFT + ALC_OUTPUT_LIMITER_SOFT via alcResetDeviceSOFT
//    whenever a new OpenAL Soft device/context appears (startup or provider
//    switch in Options). Degrades cleanly on stock Creative BF2OpenAL.dll.
// ---------------------------------------------------------------------------
void syncOpenAlSoftDevice(bool forceReset) {
    if (!g_openalCsInit) return;

    EnterCriticalSection(&g_openalCs);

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

    int attribs[8] = {0};
    const int attribCount = buildOpenAlSoftAttribs(h, attribs, 8);
    bool resetOk = false;
    if (fnReset && attribCount > 0) {
        resetOk = (fnReset(h.dev, attribs) != 0);
        if (resetOk) {
            g_hrtfResets.fetch_add(1, std::memory_order_relaxed);
        }
    }

    int hrtfStatus = -1;
    int numHrtf = 0;
    int freq = 0;
    int limiterState = -1;
    if (h.fnAlcGetInt) {
        h.fnAlcGetInt(h.dev, kAlcHrtfStatusSoft, 1, &hrtfStatus);
        h.fnAlcGetInt(h.dev, kAlcNumHrtfSpecifiersSoft, 1, &numHrtf);
        h.fnAlcGetInt(h.dev, kAlcFrequency, 1, &freq);
        if (hasLimiterExt) {
            h.fnAlcGetInt(h.dev, kAlcOutputLimiterSoft, 1, &limiterState);
        }
    }
    const char* hrtfName = h.fnAlcGetStr ? safeStr(h.fnAlcGetStr(h.dev, kAlcHrtfSpecifierSoft)) : "";

    g_lastHrtfStatus.store(hrtfStatus, std::memory_order_relaxed);
    g_configuredDevice.store(h.dev, std::memory_order_release);

    if (g_logFn) {
        g_logFn("audio_openal: module=%s vendor=\"%s\" renderer=\"%s\" version=\"%s\" device=\"%s\" freq=%dHz eax3=%d eax5=%d hrtf_req=%s reset_ok=%d hrtf_status=%s hrtf_name=\"%s\"(avail=%d) limiter=%d reopen_ext=%d",
                h.moduleName, vendor, renderer, version, devSpec, freq, eax3, eax5,
                hrtfReqName(g_audioHrtf), resetOk ? 1 : 0, hrtfStatusName(hrtfStatus),
                hrtfName, numHrtf, limiterState, hasReopenExt ? 1 : 0);
    }

    LeaveCriticalSection(&g_openalCs);
}

bool tryReopenOpenAlSoftDevice() {
    if (!g_openalCsInit) return false;

    EnterCriticalSection(&g_openalCs);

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
        int attribs[8] = {0};
        const int attribCount = buildOpenAlSoftAttribs(h, attribs, 8);
        if (fnReopen(h.dev, nullptr, attribCount > 0 ? attribs : nullptr) != 0) {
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
// 1. Doppler Teleport & Supersonic Velocity Spike Clamp
//    Hooks PRBF2.exe 0x007DEAE0: BfSound::update(int steps, const Mat4& listener,
//    const Vec3& velocity, bool windActive).
//    Runs cleanly with both vanilla main-thread audio and pr_opti overlap_opt.
// ---------------------------------------------------------------------------
void __fastcall hookBfSoundUpdate4(void* thisPtr, void* /*edx*/, int steps,
                                   const Mat4f* listener, const Vec3f* velocity,
                                   uint32_t windActive) {
    if (g_configuredDevice.load(std::memory_order_acquire) == nullptr) {
        syncOpenAlSoftDevice(false);
    }

    if (!listener || !velocity || steps <= 0) {
        g_origBfSoundUpdate4(thisPtr, steps, listener, velocity, windActive);
        return;
    }

    Mat4f safeListener{};
    const Mat4f* useListener = listener;
    Vec3f cleanVel = *velocity;

    if (!isFiniteMat4(*listener)) {
        safeListener = Mat4f{{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}};
        useListener = &safeListener;
        cleanVel = Vec3f{0.0f, 0.0f, 0.0f};
        g_prevPosValid = false;
        g_dopplerSpeedClamps.fetch_add(1, std::memory_order_relaxed);
        g_origBfSoundUpdate4(thisPtr, steps, useListener, &cleanVel, windActive);
        return;
    }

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

    g_origBfSoundUpdate4(thisPtr, steps, useListener, &cleanVel, windActive);
}

bool applyDopplerFix(uintptr_t exeBase, LogFn logFn) {
    // 0x007DEAE0: 55 8b ec 56 8b f1
    static const uint8_t kExpected[6] = {0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1};
    void* target = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_BF2Sound_UpdateDemo);
    void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookBfSoundUpdate4),
                                kExpected, sizeof(kExpected));
    if (!tramp) {
        if (logFn) logFn("fix_audio_doppler: prologue mismatch at %p", target);
        return false;
    }
    g_origBfSoundUpdate4 = reinterpret_cast<FnBfSoundUpdate4>(tramp);
    if (logFn) logFn("fix_audio_doppler: installed listener velocity guard at %p", target);
    return true;
}

// ---------------------------------------------------------------------------
// 3. Audio Device Hot-Plug Monitor (IMMNotificationClient) + OpenAL Watcher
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
        if (!id.empty() && id == lastDeviceId_) return S_OK;
        lastDeviceId_ = id;

        g_hotplugEvents.fetch_add(1, std::memory_order_relaxed);
        if (g_logFn) {
            g_logFn("audio_hotplug: default render endpoint changed");
        }
        tryReopenOpenAlSoftDevice();
        notifyAudioEndpointChanged();
        return S_OK;
    }

private:
    std::atomic<LONG> refCount_{1};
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

    // Watch for OpenAL device initialization (main menu / startup / in-game provider changes)
    while (g_audioMonitorStopEvent) {
        syncOpenAlSoftDevice(false);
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

void installAudioQol(uintptr_t exeBase, const QolConfig& cfg, LogFn logFn) {
    g_logFn = logFn;
    g_audioHrtf = cfg.audioHrtf;
    g_audioLimiter = cfg.audioLimiter;
    g_audioHotplug = cfg.audioHotplug;

    if (!g_openalCsInit) {
        InitializeCriticalSection(&g_openalCs);
        g_openalCsInit = true;
    }

    if (exeBase && cfg.fixAudioDoppler) {
        applyDopplerFix(exeBase, logFn);
    }

    g_audioMonitorStopEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    if (g_audioMonitorStopEvent) {
        g_audioMonitorThread = CreateThread(nullptr, 0, &audioMonitorThread, nullptr, 0, nullptr);
        if (g_audioMonitorThread) {
            SetThreadPriority(g_audioMonitorThread, THREAD_PRIORITY_BELOW_NORMAL);
        }
    }
}

void shutdownAudioQol() {
    if (g_audioMonitorStopEvent) {
        SetEvent(g_audioMonitorStopEvent);
    }
    if (g_audioMonitorThread) {
        WaitForSingleObject(g_audioMonitorThread, 500);
        CloseHandle(g_audioMonitorThread);
        g_audioMonitorThread = nullptr;
    }
    if (g_audioMonitorStopEvent) {
        CloseHandle(g_audioMonitorStopEvent);
        g_audioMonitorStopEvent = nullptr;
    }
    if (g_openalCsInit) {
        DeleteCriticalSection(&g_openalCs);
        g_openalCsInit = false;
    }
}

void logAudioQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("audio_stats: doppler_teleport_clamps=%u doppler_speed_clamps=%u hotplug_events=%u openal_reopens=%u openal_soft=%d hrtf_resets=%u hrtf_status=%s",
          g_dopplerTeleportClamps.load(std::memory_order_relaxed),
          g_dopplerSpeedClamps.load(std::memory_order_relaxed),
          g_hotplugEvents.load(std::memory_order_relaxed),
          g_openalReopens.load(std::memory_order_relaxed),
          g_isOpenAlSoft.load(std::memory_order_relaxed) ? 1 : 0,
          g_hrtfResets.load(std::memory_order_relaxed),
          hrtfStatusName(g_lastHrtfStatus.load(std::memory_order_relaxed)));
}

} // namespace prqol
