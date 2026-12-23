#include "ergonomics_qol.h"

#include <windows.h>
#include <objbase.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

#include "pr_offsets.h"
#include "window_hook.h"

namespace prqol {

namespace {

uintptr_t g_exeBase = 0;
uintptr_t g_rendBase = 0;
QolConfig g_cfg{};
LogFn g_logFn = nullptr;

using FnSetAdjustedFov = void(__thiscall*)(void* thisPtr, float fov);
FnSetAdjustedFov g_origSetAdjustedFov = nullptr;

std::atomic<bool> g_wasInGame{false};
std::atomic<uint32_t> g_flashCount{0};
std::atomic<uint32_t> g_duckTransitions{0};

bool g_volumeDucked = false;
float g_savedSessionVol = 1.0f;

// ---------------------------------------------------------------------------
// WASAPI process-level ISimpleAudioVolume ducking (zero BF2Audio.dll conflict,
// leaves PRMumble at full volume)
// ---------------------------------------------------------------------------
void setProcessAudioDuck(bool duck, float duckFactor) {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool needUninit = SUCCEEDED(coHr);

    IMMDeviceEnumerator* enumerator = nullptr;
    IMMDevice* device = nullptr;
    IAudioSessionManager2* mgr = nullptr;
    IAudioSessionEnumerator* sessionEnum = nullptr;

    HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                  __uuidof(IMMDeviceEnumerator),
                                  reinterpret_cast<void**>(&enumerator));
    if (SUCCEEDED(hr) && enumerator) {
        hr = enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device);
    }
    if (SUCCEEDED(hr) && device) {
        hr = device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr,
                              reinterpret_cast<void**>(&mgr));
    }
    if (SUCCEEDED(hr) && mgr) {
        hr = mgr->GetSessionEnumerator(&sessionEnum);
    }

    if (SUCCEEDED(hr) && sessionEnum) {
        int count = 0;
        sessionEnum->GetCount(&count);
        const DWORD selfPid = GetCurrentProcessId();

        for (int i = 0; i < count; ++i) {
            IAudioSessionControl* ctrl = nullptr;
            if (FAILED(sessionEnum->GetSession(i, &ctrl)) || !ctrl) continue;

            IAudioSessionControl2* ctrl2 = nullptr;
            if (SUCCEEDED(ctrl->QueryInterface(__uuidof(IAudioSessionControl2),
                                               reinterpret_cast<void**>(&ctrl2))) && ctrl2) {
                DWORD pid = 0;
                if (SUCCEEDED(ctrl2->GetProcessId(&pid)) && pid == selfPid) {
                    ISimpleAudioVolume* vol = nullptr;
                    if (SUCCEEDED(ctrl->QueryInterface(__uuidof(ISimpleAudioVolume),
                                                       reinterpret_cast<void**>(&vol))) && vol) {
                        if (duck && !g_volumeDucked) {
                            float cur = 1.0f;
                            if (SUCCEEDED(vol->GetMasterVolume(&cur))) {
                                g_savedSessionVol = cur;
                            }
                            float target = std::clamp(g_savedSessionVol * duckFactor, 0.0f, 1.0f);
                            vol->SetMasterVolume(target, nullptr);
                            g_volumeDucked = true;
                            g_duckTransitions.fetch_add(1, std::memory_order_relaxed);
                        } else if (!duck && g_volumeDucked) {
                            vol->SetMasterVolume(std::clamp(g_savedSessionVol, 0.0f, 1.0f), nullptr);
                            g_volumeDucked = false;
                            g_duckTransitions.fetch_add(1, std::memory_order_relaxed);
                        }
                        vol->Release();
                    }
                }
                ctrl2->Release();
            }
            ctrl->Release();
        }
    }

    if (sessionEnum) sessionEnum->Release();
    if (mgr) mgr->Release();
    if (device) device->Release();
    if (enumerator) enumerator->Release();
    if (needUninit) CoUninitialize();
}

void onFocusChangedErgonomics(bool focused, HWND) {
    if (g_cfg.unfocusedVolume < 0.999f) {
        setProcessAudioDuck(!focused, g_cfg.unfocusedVolume);
    }
}

void checkLoadCompleteFlash() {
    if (!g_cfg.flashOnLoad || !g_exeBase) return;
    void* gameClient = *reinterpret_cast<void**>(g_exeBase + proffsets::exe::kGlobal_GameClient);
    bool inGameNow = (gameClient != nullptr);
    bool prev = g_wasInGame.exchange(inGameNow, std::memory_order_acq_rel);
    if (!prev && inGameNow) {
        HWND hwnd = getGameHwnd();
        if (hwnd && !isAppFocused() && GetForegroundWindow() != hwnd) {
            FLASHWINFO fi{};
            fi.cbSize = sizeof(fi);
            fi.hwnd = hwnd;
            fi.dwFlags = FLASHW_ALL | FLASHW_TIMERNOFG;
            fi.uCount = 0;
            fi.dwTimeout = 0;
            FlashWindowEx(&fi);
            g_flashCount.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

// ---------------------------------------------------------------------------
// RenderView::setAdjustedFov (RendDX9.dll 0x101C2B80)
//   - Triggers load-complete taskbar flash when entering 3D world unfocused
//   - Opt-in Ultrawide Hor+ FOV beyond 16:9 preserving vertical FOV
// ---------------------------------------------------------------------------
void __fastcall hookSetAdjustedFov(void* thisPtr, void* /*edx*/, float fov) {
    checkLoadCompleteFlash();

    if (g_cfg.ultrawideFov && thisPtr) {
        float aspect = *reinterpret_cast<float*>(static_cast<uint8_t*>(thisPtr) + 0x30);
        if (aspect > 1.78f && aspect <= 4.5f && fov > 0.05f && fov < 2.8f) {
            // Compute true Hor+ FOV from 4:3 reference vertical FOV
            const float vfov = 2.0f * std::atan(std::tan(fov * 0.5f) * 0.75f);
            float hfov = 2.0f * std::atan(std::tan(vfov * 0.5f) * aspect);
            hfov = std::clamp(hfov, fov, 2.65f); // cap ~152 deg to prevent projection distortion

            // Tail-call virtual setFov (vtable slot +0x1C) identically to retail 0x101C2BC3
            auto** vt = *reinterpret_cast<void***>(thisPtr);
            using FnSetFov = void(__thiscall*)(void*, float);
            reinterpret_cast<FnSetFov>(vt[0x1C / 4])(thisPtr, hfov);
            return;
        }
    }

    g_origSetAdjustedFov(thisPtr, fov);
}

} // namespace

void installErgonomicsQol(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    g_exeBase = exeBase;
    g_rendBase = rendBase;
    g_cfg = cfg;
    g_logFn = logFn;

    if (cfg.unfocusedVolume < 0.999f) {
        registerFocusCallback(&onFocusChangedErgonomics);
        if (logFn) {
            logFn("wasapi_duck: registered (unfocused_volume=%.2f)", cfg.unfocusedVolume);
        }
    }

    if (rendBase && (cfg.ultrawideFov || cfg.flashOnLoad)) {
        // 101c2b80: 55 8b ec d9 41 30 (push ebp; mov ebp,esp; fld dword ptr [ecx+0x30])
        static const uint8_t kExpected[6] = {0x55, 0x8B, 0xEC, 0xD9, 0x41, 0x30};
        void* target = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_RenderView_SetAdjustedFov);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookSetAdjustedFov),
                                    kExpected, sizeof(kExpected));
        if (tramp) {
            g_origSetAdjustedFov = reinterpret_cast<FnSetAdjustedFov>(tramp);
            if (logFn) {
                logFn("ergonomics: RenderView::setAdjustedFov hooked at %p (flash_on_load=%d ultrawide_fov=%d)",
                      target, cfg.flashOnLoad ? 1 : 0, cfg.ultrawideFov ? 1 : 0);
            }
        } else {
            if (logFn) logFn("ergonomics: prologue mismatch at %p", target);
        }
    }
}

void shutdownErgonomicsQol() {
    if (g_volumeDucked) {
        setProcessAudioDuck(false, 1.0f);
    }
}

void logErgonomicsQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("ergonomics_stats: taskbar_flashes=%u audio_duck_transitions=%u",
          g_flashCount.load(std::memory_order_relaxed),
          g_duckTransitions.load(std::memory_order_relaxed));
}

} // namespace prqol
