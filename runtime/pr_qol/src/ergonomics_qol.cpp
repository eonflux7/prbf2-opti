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
float g_lastWrittenVol = -1.0f;
float g_currentFactor = 1.0f;
uint32_t g_appliedEndpointEpoch = 0;

// Verified retail PRBF2.exe 0x004014EF..0x004014FD (BF2::handleInGameWinMessages):
//   80 7D F8 00    cmp byte ptr [ebp-8], 0
//   8B 10          mov edx, [eax]
//   8B C8          mov ecx, eax
//   75 65          jne 0x0040155E  (setMasterVolume(1.0f) + return)
//   6A 00          push 0          (setMasterVolume(0.0f) + return)
//   FF 52 1C       call [edx+0x1C]
constexpr uintptr_t kPatch_UnfocusedMuteCheck = 0x0014EF;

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
    const bool wasAttenuated = g_attenuated;
    const float prevWrittenVol = g_lastWrittenVol;
    float newSavedVol = g_savedSessionVol;
    bool rebased = false;
    float newLastWrittenVol = g_lastWrittenVol;
    bool newAttenuated = g_attenuated;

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
                            if (!wasAttenuated && !rebased) {
                                float cur = 1.0f;
                                if (SUCCEEDED(vol->GetMasterVolume(&cur))) {
                                    newSavedVol = std::clamp(cur, 0.0f, 1.0f);
                                    rebased = true;
                                }
                            } else if (wasAttenuated && !forceRebind && !rebased && prevWrittenVol >= 0.0f) {
                                // Preserve manual Windows Volume Mixer adjustments made while attenuated
                                float cur = 1.0f;
                                if (SUCCEEDED(vol->GetMasterVolume(&cur))) {
                                    cur = std::clamp(cur, 0.0f, 1.0f);
                                    if (std::fabs(cur - prevWrittenVol) > 0.015f) {
                                        if (prevWrittenVol > 0.01f && g_currentFactor > 0.01f) {
                                            newSavedVol = std::clamp(cur / g_currentFactor, 0.0f, 1.0f);
                                        } else {
                                            // Was muted to ~0 and user manually unmuted to `cur`
                                            newSavedVol = cur;
                                        }
                                        rebased = true;
                                    }
                                }
                            }
                            const float target = std::clamp(newSavedVol * factor, 0.0f, 1.0f);
                            if (SUCCEEDED(vol->SetMasterVolume(target, nullptr))) {
                                newAttenuated = true;
                                newLastWrittenVol = target;
                                applied = true;
                            }
                        } else if (wasAttenuated || forceRebind) {
                            if (wasAttenuated && !forceRebind && !rebased && prevWrittenVol >= 0.0f) {
                                float cur = 1.0f;
                                if (SUCCEEDED(vol->GetMasterVolume(&cur))) {
                                    cur = std::clamp(cur, 0.0f, 1.0f);
                                    if (std::fabs(cur - prevWrittenVol) > 0.015f) {
                                        if (prevWrittenVol > 0.01f && g_currentFactor > 0.01f) {
                                            newSavedVol = std::clamp(cur / g_currentFactor, 0.0f, 1.0f);
                                        } else {
                                            newSavedVol = cur;
                                        }
                                        rebased = true;
                                    }
                                }
                            }
                            const float restore = std::clamp(newSavedVol, 0.0f, 1.0f);
                            if (SUCCEEDED(vol->SetMasterVolume(restore, nullptr))) {
                                newAttenuated = false;
                                newLastWrittenVol = -1.0f;
                                applied = true;
                            }
                        }
                        vol->Release();
                    }
                }
                ctrl2->Release();
            }
            ctrl->Release();
        }
    }

    if (applied) {
        g_savedSessionVol = newSavedVol;
        g_attenuated = newAttenuated;
        g_lastWrittenVol = newLastWrittenVol;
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

void checkLoadCompleteFlash();

DWORD WINAPI wasapiAudioWorker(LPVOID) {
    const bool needAudioWorker =
        (g_cfg.unfocusedVolume < 0.999f) || (g_cfg.loadingVolume < 0.999f) || (g_cfg.earplugsKey != 0);
    const bool trackLoading = (g_cfg.loadingVolume < 0.999f);
    const bool pollLoad = trackLoading || g_cfg.flashOnLoad;

    bool needUninit = false;
    if (needAudioWorker) {
        HRESULT coHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        needUninit = SUCCEEDED(coHr);
    }

    constexpr float kRampStep = 0.12f; // ~125-150ms full 1.0 <-> 0.0 transition at 15ms cadence

    while (!g_stopAudioThread.load(std::memory_order_acquire)) {
        if (pollLoad) {
            checkLoadCompleteFlash();
        }

        if (needAudioWorker) {
            const uint32_t ep = g_endpointEpoch.load(std::memory_order_acquire);
            const bool endpointChanged = (ep != g_appliedEndpointEpoch);
            const float target = computeTargetFactor();

            if (endpointChanged || std::fabs(target - g_currentFactor) > 0.002f) {
                float next = target;
                if (!endpointChanged) {
                    const float diff = target - g_currentFactor;
                    if (std::fabs(diff) > kRampStep) {
                        next = g_currentFactor + (diff > 0.0f ? kRampStep : -kRampStep);
                    }
                }

                const bool wasDucked = (g_currentFactor < 0.999f);
                if (applyProcessVolumeFactor(next, endpointChanged)) {
                    g_currentFactor = next;
                    const bool nowDucked = (next < 0.999f);
                    if (nowDucked != wasDucked) {
                        g_duckTransitions.fetch_add(1, std::memory_order_relaxed);
                    }
                    if (endpointChanged) {
                        g_appliedEndpointEpoch = ep;
                        g_endpointReapplies.fetch_add(1, std::memory_order_relaxed);
                    }
                } else if (endpointChanged) {
                    // Retry next wake/tick if session hasn't moved to new endpoint yet
                    WaitForSingleObject(g_audioEvent, 50);
                    continue;
                } else if (target < 0.999f) {
                    // No WASAPI session yet (early startup) while attenuation is desired:
                    // keep g_currentFactor unchanged and retry so attenuation ramps in
                    // as soon as BF2Audio creates its WASAPI session.
                    WaitForSingleObject(g_audioEvent, 250);
                    continue;
                } else if (!g_attenuated) {
                    g_currentFactor = next;
                } else {
                    WaitForSingleObject(g_audioEvent, 250);
                    continue;
                }

                if (std::fabs(target - g_currentFactor) > 0.002f) {
                    WaitForSingleObject(g_audioEvent, 15);
                    continue;
                }
            }
        }

        WaitForSingleObject(g_audioEvent, pollLoad ? 150 : 500);
    }

    if (needAudioWorker && g_attenuated) {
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
    const bool prevInGameAudio = g_inGameAudio.exchange(inGameNow, std::memory_order_acq_rel);
    if (prevInGameAudio != inGameNow) {
        signalAudioWorker();
    }

    if (!g_cfg.flashOnLoad || g_stopAudioThread.load(std::memory_order_acquire)) return;
    if (g_wasInGame.load(std::memory_order_relaxed) != inGameNow) {
        bool prev = g_wasInGame.exchange(inGameNow, std::memory_order_acq_rel);
        if (!prev && inGameNow) {
            HWND hwnd = getGameHwnd();
            if (hwnd && IsWindow(hwnd) && !isAppFocused() && GetForegroundWindow() != hwnd) {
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
//   - Triggers load-complete taskbar flash & loading-screen audio un-ducking
//     when entering the 3D world (passes FOV untouched to retail)
// ---------------------------------------------------------------------------
void __fastcall hookSetAdjustedFov(void* thisPtr, void* /*edx*/, float fov) {
    checkLoadCompleteFlash();
    g_origSetAdjustedFov(thisPtr, fov);
}

} // namespace

void installErgonomicsQol(uintptr_t exeBase, uintptr_t rendBase, const QolConfig& cfg, LogFn logFn) {
    g_exeBase = exeBase;
    g_rendBase = rendBase;
    g_cfg = cfg;
    g_logFn = logFn;

    // Bypass retail unfocused hard-mute (setMasterVolume(0.0f)) ONLY when explicit partial
    // background audio is requested (0.001 < unfocused_volume < 0.999).
    // unfocused_volume == 1.0 means disabled (retail behavior); == 0.0 keeps retail mute as a
    // guaranteed silence safety net if WASAPI is unavailable or fails.
    if (exeBase && cfg.unfocusedVolume > 0.001f && cfg.unfocusedVolume < 0.999f) {
        static const uint8_t kMuteExpected[15] = {
            0x80, 0x7D, 0xF8, 0x00, // cmp byte ptr [ebp-8], 0
            0x8B, 0x10,             // mov edx, [eax]
            0x8B, 0xC8,             // mov ecx, eax
            0x75, 0x65,             // jne 0x40155E
            0x6A, 0x00,             // push 0
            0xFF, 0x52, 0x1C        // call [edx+0x1C]
        };
        uint8_t* site = reinterpret_cast<uint8_t*>(exeBase + kPatch_UnfocusedMuteCheck);
        if (verifyBytes(site, kMuteExpected, sizeof(kMuteExpected))) {
            static const uint8_t kJmpShort = 0xEB; // jmp 0x40155E (setMasterVolume(1.0f))
            if (writeBytes(site + 8, &kJmpShort, 1)) {
                if (logFn) {
                    logFn("wasapi_audio: bypassed retail unfocused hard-mute at %p (unfocused_volume=%.2f)",
                          site + 8, cfg.unfocusedVolume);
                }
            }
        } else if (logFn) {
            logFn("wasapi_audio: unfocused hard-mute byte mismatch at %p", site);
        }
    }

    const bool needAudioWorker =
        (cfg.unfocusedVolume < 0.999f) || (cfg.loadingVolume < 0.999f) || (cfg.earplugsKey != 0);
    const bool needWorker = needAudioWorker || cfg.flashOnLoad;

    if (needWorker) {
        const bool inGameNow = pollInGameState();
        g_focused.store(isAppFocused(), std::memory_order_release);
        g_inGameAudio.store(inGameNow, std::memory_order_release);
        g_wasInGame.store(inGameNow, std::memory_order_release);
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
            if (needAudioWorker) {
                logFn("wasapi_audio: active (unfocused_volume=%.2f loading_volume=%.2f earplugs_key=0x%02X earplugs_volume=%.2f flash_on_load=%d)",
                      cfg.unfocusedVolume, cfg.loadingVolume, cfg.earplugsKey, cfg.earplugsVolume,
                      cfg.flashOnLoad ? 1 : 0);
            } else {
                logFn("ergonomics: load-complete watcher thread active (flash_on_load=1)");
            }
        }
    }

    if (rendBase && (cfg.flashOnLoad || cfg.loadingVolume < 0.999f)) {
        // 101c2b80: 55 8b ec d9 41 30 (push ebp; mov ebp,esp; fld dword ptr [ecx+0x30])
        static const uint8_t kExpected[6] = {0x55, 0x8B, 0xEC, 0xD9, 0x41, 0x30};
        void* target = reinterpret_cast<void*>(rendBase + proffsets::renddx9::kFn_RenderView_SetAdjustedFov);
        void* tramp = installDetour(target, reinterpret_cast<const void*>(&hookSetAdjustedFov),
                                    kExpected, sizeof(kExpected),
                                    reinterpret_cast<void**>(&g_origSetAdjustedFov));
        if (tramp) {
            if (logFn) {
                logFn("ergonomics: RenderView::setAdjustedFov hooked at %p (flash_on_load=%d)",
                      target, cfg.flashOnLoad ? 1 : 0);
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
