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

FnBfSoundUpdate4 g_origBfSoundUpdate4 = nullptr;
LogFn g_logFn = nullptr;

// Listener teleport/velocity guard state (BfSound::update runs non-reentrantly)
bool  g_prevPosValid = false;
float g_prevPos[3]   = {0.0f, 0.0f, 0.0f};

std::atomic<uint32_t> g_dopplerTeleportClamps{0};
std::atomic<uint32_t> g_dopplerSpeedClamps{0};
std::atomic<uint32_t> g_hotplugEvents{0};
std::atomic<uint32_t> g_openalReopens{0};

inline bool isFiniteMat4(const Mat4f& mat) {
    for (int i = 0; i < 16; ++i) {
        if (!std::isfinite(mat.m[i])) return false;
    }
    return true;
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
// 2. Audio Device Hot-Plug Monitor (IMMNotificationClient)
//    - Re-applies WASAPI volume ducking/earplugs when Windows default output changes
//    - Invokes OpenAL Soft's alcReopenDeviceSOFT when an OpenAL Soft DLL is loaded
//    - Zero BF2Audio.dll hooking (100% compatible with rhooks.dll obstruction)
// ---------------------------------------------------------------------------
using FnAlcGetCurrentContext = void* (__cdecl*)();
using FnAlcGetContextsDevice = void* (__cdecl*)(void* ctx);
using FnAlcGetProcAddress    = void* (__cdecl*)(void* dev, const char* funcName);
using FnAlcReopenDeviceSOFT  = char  (__cdecl*)(void* dev, const char* deviceName, const int* attribs);

bool tryReopenOpenAlSoftDevice() {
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

        auto fnReopen = reinterpret_cast<FnAlcReopenDeviceSOFT>(
            reinterpret_cast<void*>(GetProcAddress(mod, "alcReopenDeviceSOFT")));
        if (!fnReopen) {
            auto fnGetProc = reinterpret_cast<FnAlcGetProcAddress>(
                reinterpret_cast<void*>(GetProcAddress(mod, "alcGetProcAddress")));
            if (fnGetProc) {
                fnReopen = reinterpret_cast<FnAlcReopenDeviceSOFT>(fnGetProc(dev, "alcReopenDeviceSOFT"));
            }
        }
        if (fnReopen) {
            if (fnReopen(dev, nullptr, nullptr) != 0) {
                g_openalReopens.fetch_add(1, std::memory_order_relaxed);
                if (g_logFn) g_logFn("audio_hotplug: reopened OpenAL Soft device via %s", name);
                return true;
            }
        }
    }
    return false;
}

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

HANDLE g_hotplugStopEvent = nullptr;
HANDLE g_hotplugThread = nullptr;

DWORD WINAPI hotplugMonitorThread(LPVOID) {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = SUCCEEDED(coHr);

    IMMDeviceEnumerator* enumerator = nullptr;
    EndpointChangeClient* client = nullptr;
    bool registered = false;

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

    if (registered && g_hotplugStopEvent) {
        WaitForSingleObject(g_hotplugStopEvent, INFINITE);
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

    if (exeBase && cfg.fixAudioDoppler) {
        applyDopplerFix(exeBase, logFn);
    }

    if (cfg.audioHotplug) {
        g_hotplugStopEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
        if (g_hotplugStopEvent) {
            g_hotplugThread = CreateThread(nullptr, 0, &hotplugMonitorThread, nullptr, 0, nullptr);
            if (g_hotplugThread) {
                SetThreadPriority(g_hotplugThread, THREAD_PRIORITY_BELOW_NORMAL);
            }
        }
    }
}

void shutdownAudioQol() {
    if (g_hotplugStopEvent) {
        SetEvent(g_hotplugStopEvent);
    }
    if (g_hotplugThread) {
        WaitForSingleObject(g_hotplugThread, 500);
        CloseHandle(g_hotplugThread);
        g_hotplugThread = nullptr;
    }
    if (g_hotplugStopEvent) {
        CloseHandle(g_hotplugStopEvent);
        g_hotplugStopEvent = nullptr;
    }
}

void logAudioQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("audio_stats: doppler_teleport_clamps=%u doppler_speed_clamps=%u hotplug_events=%u openal_reopens=%u",
          g_dopplerTeleportClamps.load(std::memory_order_relaxed),
          g_dopplerSpeedClamps.load(std::memory_order_relaxed),
          g_hotplugEvents.load(std::memory_order_relaxed),
          g_openalReopens.load(std::memory_order_relaxed));
}

} // namespace prqol
