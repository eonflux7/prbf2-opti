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
std::atomic<uint32_t> g_earplugToggles{0};
std::atomic<uint32_t> g_endpointReapplies{0};

std::atomic<bool> g_focused{true};
std::atomic<bool> g_earplugsOn{false};
std::atomic<bool> g_inGameAudio{false};
std::atomic<uint32_t> g_endpointEpoch{0};
std::atomic<bool> g_stopAudioThread{false};

HANDLE g_audioEvent = nullptr;
HANDLE g_audioThread = nullptr;

bool g_attenuated = false;
float g_savedSessionVol = 1.0f;
float g_currentFactor = 1.0f;
uint32_t g_appliedEndpointEpoch = 0;

// ---------------------------------------------------------------------------
// WASAPI process-level ISimpleAudioVolume controller
//   - Zero BF2Audio.dll conflict (leaves rhooks.dll obstruction untouched)
//   - Leaves PRMumble (separate process) at 100% volume
//   - Composes unfocused_volume * earplugs_volume * loading_volume with a smooth
//     ~150ms fade ramp off the main render thread
// ---------------------------------------------------------------------------
bool applyProcessVolumeFactor(float factor, bool forceRebind) {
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

    bool applied = false;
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
                        const bool wantAtten = (factor < 0.999f);
                        if (wantAtten) {
                            if (!g_attenuated || forceRebind) {
                                float cur = 1.0f;
                                if (!g_attenuated && SUCCEEDED(vol->GetMasterVolume(&cur))) {
                                    g_savedSessionVol = std::clamp(cur, 0.0f, 1.0f);
                                }
                                g_attenuated = true;
                            }
                            const float target = std::clamp(g_savedSessionVol * factor, 0.0f, 1.0f);
                            if (SUCCEEDED(vol->SetMasterVolume(target, nullptr))) {
                                applied = true;
                            }
                        } else if (g_attenuated || forceRebind) {
                            const float restore = std::clamp(g_savedSessionVol, 0.0f, 1.0f);
                            if (SUCCEEDED(vol->SetMasterVolume(restore, nullptr))) {
                                applied = true;
                            }
                            g_attenuated = false;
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
    return applied;
}

float computeTargetFactor() {
    float f = 1.0f;
    if (!g_focused.load(std::memory_order_acquire) && g_cfg.unfocusedVolume < 0.999f) {
        f *= g_cfg.unfocusedVolume;
    }
    if (g_earplugsOn.load(std::memory_order_acquire) && g_cfg.earplugsKey != 0) {
        f *= g_cfg.earplugsVolume;
    }
    if (!g_inGameAudio.load(std::memory_order_acquire) && g_cfg.loadingVolume < 0.999f) {
        f *= g_cfg.loadingVolume;
    }
    return std::clamp(f, 0.0f, 1.0f);
}

bool pollInGameState() {
    if (!g_exeBase) return false;
    void* gameClient = *reinterpret_cast<void* volatile*>(g_exeBase + proffsets::exe::kGlobal_GameClient);
    return gameClient != nullptr;
}

DWORD WINAPI wasapiAudioWorker(LPVOID) {
    HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool needUninit = SUCCEEDED(coHr);

    const bool trackLoading = (g_cfg.loadingVolume < 0.999f);
    constexpr float kRampStep = 0.12f; // ~125-150ms full 1.0 <-> 0.0 transition at 15ms cadence

    while (!g_stopAudioThread.load(std::memory_order_acquire)) {
        if (trackLoading) {
            g_inGameAudio.store(pollInGameState(), std::memory_order_release);
        }

        const uint32_t ep = g_endpointEpoch.load(std::memory_order_acquire);
        const bool endpointChanged = (ep != g_appliedEndpointEpoch);
        const float target = computeTargetFactor();

        if (endpointChanged || std::fabs(target - g_currentFactor) > 0.002f) {
            const bool entering = (target < 0.999f) && (g_currentFactor >= 0.999f);
            const bool leaving = (target >= 0.999f) && (g_currentFactor < 0.999f);
            if (entering || leaving) {
                g_duckTransitions.fetch_add(1, std::memory_order_relaxed);
            }

            float next = target;
            if (!endpointChanged) {
                const float diff = target - g_currentFactor;
                if (std::fabs(diff) > kRampStep) {
                    next = g_currentFactor + (diff > 0.0f ? kRampStep : -kRampStep);
                }
            }

            if (applyProcessVolumeFactor(next, endpointChanged)) {
                g_currentFactor = next;
                if (endpointChanged) {
                    g_appliedEndpointEpoch = ep;
                    g_endpointReapplies.fetch_add(1, std::memory_order_relaxed);
                }
            } else if (endpointChanged) {
                // Retry next wake/tick if session hasn't moved to new endpoint yet
                Sleep(50);
                continue;
            } else {
                // No WASAPI session yet (early startup); advance state cleanly and recheck later
                g_currentFactor = next;
            }

            if (std::fabs(target - g_currentFactor) > 0.002f) {
                WaitForSingleObject(g_audioEvent, 15);
                continue;
            }
        }

        WaitForSingleObject(g_audioEvent, trackLoading ? 150 : 500);
    }

    if (g_attenuated) {
        applyProcessVolumeFactor(1.0f, true);
    }
    if (needUninit) CoUninitialize();
    return 0;
}

void signalAudioWorker() {
    if (g_audioEvent) {
        SetEvent(g_audioEvent);
    }
}

void onFocusChangedErgonomics(bool focused, HWND) {
    g_focused.store(focused, std::memory_order_release);
    signalAudioWorker();
}

void onKeyDownErgonomics(uint32_t vkCode, bool /*isSysKey*/, HWND) {
    if (g_cfg.earplugsKey != 0 && vkCode == static_cast<uint32_t>(g_cfg.earplugsKey)) {
        const bool prev = g_earplugsOn.load(std::memory_order_acquire);
        const bool next = !prev;
        g_earplugsOn.store(next, std::memory_order_release);
        g_earplugToggles.fetch_add(1, std::memory_order_relaxed);
        signalAudioWorker();
        if (g_logFn) {
            g_logFn("earplugs: %s (factor=%.2f)", next ? "ON" : "OFF",
                    next ? g_cfg.earplugsVolume : 1.0f);
        }
    }
}

void checkLoadCompleteFlash() {
    if (!g_exeBase) return;
    const bool inGameNow = pollInGameState();
    g_inGameAudio.store(inGameNow, std::memory_order_release);

    if (!g_cfg.flashOnLoad) return;
    if (g_wasInGame.load(std::memory_order_relaxed) != inGameNow) {
        bool prev = g_wasInGame.exchange(inGameNow, std::memory_order_acq_rel);
        if (!prev && inGameNow) {
            signalAudioWorker();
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

    const bool needAudioWorker =
        (cfg.unfocusedVolume < 0.999f) || (cfg.loadingVolume < 0.999f) || (cfg.earplugsKey != 0);

    if (needAudioWorker) {
        g_focused.store(isAppFocused(), std::memory_order_release);
        g_inGameAudio.store(pollInGameState(), std::memory_order_release);
        g_stopAudioThread.store(false, std::memory_order_release);

        if (cfg.unfocusedVolume < 0.999f) {
            registerFocusCallback(&onFocusChangedErgonomics);
        }
        if (cfg.earplugsKey != 0) {
            registerKeyCallback(&onKeyDownErgonomics);
        }

        g_audioEvent = CreateEventA(nullptr, FALSE, TRUE, nullptr);
        if (g_audioEvent) {
            g_audioThread = CreateThread(nullptr, 0, &wasapiAudioWorker, nullptr, 0, nullptr);
            if (g_audioThread) {
                SetThreadPriority(g_audioThread, THREAD_PRIORITY_BELOW_NORMAL);
            }
        }
        if (logFn) {
            logFn("wasapi_audio: active (unfocused_volume=%.2f loading_volume=%.2f earplugs_key=0x%02X earplugs_volume=%.2f)",
                  cfg.unfocusedVolume, cfg.loadingVolume, cfg.earplugsKey, cfg.earplugsVolume);
        }
    }

    if (rendBase && (cfg.ultrawideFov || cfg.flashOnLoad || cfg.loadingVolume < 0.999f)) {
        // 101c2b80: 55 8b ec d9 41 30 (push ebp; mov ebp,esp; fld dword ptr [ecx+0x30])
        static const uint8_t kExpected[6] = {0x55, 0x8B, 0xEC, 0xD9, 0x41, 0x30};
        void* target = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_RenderView_SetAdjustedFov);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookSetAdjustedFov),
                                    kExpected, sizeof(kExpected),
                                    reinterpret_cast<void**>(&g_origSetAdjustedFov));
        if (tramp) {
            if (logFn) {
                logFn("ergonomics: RenderView::setAdjustedFov hooked at %p (flash_on_load=%d ultrawide_fov=%d)",
                      target, cfg.flashOnLoad ? 1 : 0, cfg.ultrawideFov ? 1 : 0);
            }
        } else {
            if (logFn) logFn("ergonomics: prologue mismatch at %p", target);
        }
    }
}

void notifyAudioEndpointChanged() {
    g_endpointEpoch.fetch_add(1, std::memory_order_acq_rel);
    signalAudioWorker();
}

void shutdownErgonomicsQol() {
    g_stopAudioThread.store(true, std::memory_order_release);
    signalAudioWorker();
    bool threadStopped = (g_audioThread == nullptr);
    if (g_audioThread) {
        if (WaitForSingleObject(g_audioThread, 500) == WAIT_OBJECT_0) {
            threadStopped = true;
            CloseHandle(g_audioThread);
            g_audioThread = nullptr;
        }
    }
    if (threadStopped && g_audioEvent) {
        CloseHandle(g_audioEvent);
        g_audioEvent = nullptr;
    }
}

void logErgonomicsQolStats(LogFn logFn) {
    if (!logFn) return;
    logFn("ergonomics_stats: taskbar_flashes=%u audio_duck_transitions=%u earplug_toggles=%u endpoint_reapplies=%u",
          g_flashCount.load(std::memory_order_relaxed),
          g_duckTransitions.load(std::memory_order_relaxed),
          g_earplugToggles.load(std::memory_order_relaxed),
          g_endpointReapplies.load(std::memory_order_relaxed));
}

} // namespace prqol
