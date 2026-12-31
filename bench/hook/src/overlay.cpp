#include "overlay.h"
#include "deviation_showcase.h"
#include "infantry_showcase.h"
#include "mouse_showcase.h"
#include "recoil_showcase.h"
#include "pr_offsets.h"

#include "imgui.h"
#include "backends/imgui_impl_dx9.h"
#include "backends/imgui_impl_win32.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace prbench {

namespace {

Overlay* g_activeOverlay = nullptr;

// Direct LoadGameLogic::beginFrame() hook (PRBF2.exe vtable 0x008A2C08, slot 11 +0x2C = 0x004A4510)
// Pushes MenuEvent(type=15) (the exact ActionScript "readyToPlay" event) to ISwiffHost::pushEvent (+0x2C)
// so 1440p/4K/windowed timedemos skip "SQUAD ASSIGNMENT" in 1 frame without fragile SendInput clicks.
struct Vc71MenuEvent {
    int type;
    uint32_t alval;
    uint32_t first;
    uint32_t last;
    uint32_t end;
};
using FnLoadGameBeginFrame = bool(__thiscall*)(void* self);
using FnSwiffPushEvent = int(__thiscall*)(void* host, Vc71MenuEvent* ev);
void** g_loadLogicDoneSlot = nullptr;
FnLoadGameBeginFrame g_origLoadLogicIsDone = nullptr;
volatile bool g_directAutoReadyArmed = false;

bool __fastcall hookLoadGameLogicIsDone(void* self, void* /*edx*/) {
    static bool s_sawLoadingFlag = false;
    static DWORD s_lastPushMs = 0;
    if (g_directAutoReadyArmed && self) {
        void* host = *reinterpret_cast<void**>(reinterpret_cast<uintptr_t>(self) + 0x10);
        if (host) {
            uint8_t loading1 = *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(host) + 0x7B8);
            uint8_t loading2 = *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(host) + 0xEA8);
            if (loading1 || loading2) {
                s_sawLoadingFlag = true;
            } else {
                const bool oneShot = prbench::recoilShowcaseEnabled() || prbench::infantryShowcaseEnabled() || prbench::deviationShowcaseEnabled() || prbench::mouseShowcaseEnabled();
                if (oneShot && !s_sawLoadingFlag) {
                    return g_origLoadLogicIsDone ? g_origLoadLogicIsDone(self) : false;
                }
                DWORD now = GetTickCount();
                if (now - s_lastPushMs >= (oneShot ? 3000u : 200u)) {
                    void** hvt = *reinterpret_cast<void***>(host);
                    if (hvt) {
                        auto fnPush = reinterpret_cast<FnSwiffPushEvent>(hvt[0x2C / 4]);
                        if (fnPush) {
                            Vc71MenuEvent ev{15, 0, 0, 0, 0};
                            fnPush(host, &ev);
                            s_lastPushMs = now;
                            if (oneShot) {
                                g_directAutoReadyArmed = false;
                            }
                        }
                    }
                }
            }
            (void)s_sawLoadingFlag;
        }
    }
    return g_origLoadLogicIsDone ? g_origLoadLogicIsDone(self) : false;
}

void installDirectAutoReadyHook() {
    if (g_loadLogicDoneSlot) return;
    uintptr_t exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (!exeBase) return;
    void** vt = reinterpret_cast<void**>(exeBase + 0x4A2C08);
    void** slot = &vt[0x2C / 4];
    void* expected = reinterpret_cast<void*>(exeBase + 0x0A4510);
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(slot, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) return;
    if (*slot != expected) return;
    DWORD oldProt = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) return;
    g_origLoadLogicIsDone = reinterpret_cast<FnLoadGameBeginFrame>(*slot);
    *slot = reinterpret_cast<void*>(&hookLoadGameLogicIsDone);
    VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
    g_loadLogicDoneSlot = slot;
}

void removeDirectAutoReadyHook() {
    g_directAutoReadyArmed = false;
    if (!g_loadLogicDoneSlot || !g_origLoadLogicIsDone) return;
    DWORD oldProt = 0;
    if (VirtualProtect(g_loadLogicDoneSlot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
        *g_loadLogicDoneSlot = reinterpret_cast<void*>(g_origLoadLogicIsDone);
        VirtualProtect(g_loadLogicDoneSlot, sizeof(void*), oldProt, &oldProt);
    }
    g_loadLogicDoneSlot = nullptr;
    g_origLoadLogicIsDone = nullptr;
}

// In-engine HUD & pointer suppression for clean benchmark/video captures.
// PRBF2 NOP'd the `renderer.drawHud` console setter in RendDX9.dll, but renderFrame
// still honors the Renderer+0x6B1 byte directly, and BF2HudManager::disablePointer()
// disables the software cursor (meme::Pointer) cleanly in-engine.
using FnHudEnablePointer = void(__thiscall*)(void* self, intptr_t tex, int mode);
using FnHudDisablePointer = void(__thiscall*)(void* self);
void** g_hudEnablePtrSlot = nullptr;
FnHudEnablePointer g_origHudEnablePointer = nullptr;
volatile bool g_suppressPointerArmed = false;

void __fastcall hookHudEnablePointer(void* self, void* /*edx*/, intptr_t tex, int mode) {
    if (g_suppressPointerArmed && self) {
        void** vt = *reinterpret_cast<void***>(self);
        if (vt) {
            auto fnDisable = reinterpret_cast<FnHudDisablePointer>(vt[proffsets::exe::kSlot_HudMgr_DisablePointer]);
            if (fnDisable) fnDisable(self);
        }
        return;
    }
    if (g_origHudEnablePointer) {
        g_origHudEnablePointer(self, tex, mode);
    }
}

void installHudPointerSuppressHook() {
    if (g_hudEnablePtrSlot) return;
    uintptr_t exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
    if (!exeBase) return;
    void** vt = reinterpret_cast<void**>(exeBase + proffsets::exe::kVtable_BF2HudManager);
    void** slot = &vt[proffsets::exe::kSlot_HudMgr_EnablePointer];
    void* expected = reinterpret_cast<void*>(exeBase + proffsets::exe::kFn_HudMgr_EnablePointer);
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(slot, &mbi, sizeof(mbi)) == 0 || mbi.State != MEM_COMMIT) return;
    if (*slot != expected) return;
    DWORD oldProt = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) return;
    g_origHudEnablePointer = reinterpret_cast<FnHudEnablePointer>(*slot);
    *slot = reinterpret_cast<void*>(&hookHudEnablePointer);
    VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
    g_hudEnablePtrSlot = slot;
}

void removeHudPointerSuppressHook() {
    g_suppressPointerArmed = false;
    if (!g_hudEnablePtrSlot || !g_origHudEnablePointer) return;
    DWORD oldProt = 0;
    if (VirtualProtect(g_hudEnablePtrSlot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
        *g_hudEnablePtrSlot = reinterpret_cast<void*>(g_origHudEnablePointer);
        VirtualProtect(g_hudEnablePtrSlot, sizeof(void*), oldProt, &oldProt);
    }
    g_hudEnablePtrSlot = nullptr;
    g_origHudEnablePointer = nullptr;
}

void applyEngineHudAndCursorHide(bool hideHud, bool hideCursor) {
    if (hideHud) {
        HMODULE hRend = GetModuleHandleA("RendDX9.dll");
        if (hRend) {
            uintptr_t rendBase = reinterpret_cast<uintptr_t>(hRend);
            uintptr_t* pRenderer = reinterpret_cast<uintptr_t*>(rendBase + proffsets::renddx9::kGlobal_Renderer);
            uintptr_t renderer = *pRenderer;
            if (renderer > 0x10000) {
                *reinterpret_cast<uint8_t*>(renderer + proffsets::renddx9::kRenderer_DrawHudOff) = 0;
            }
        }
    }
    if (hideCursor || hideHud) {
        g_suppressPointerArmed = true;
        uintptr_t exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
        if (exeBase) {
            void* hudMgr = *reinterpret_cast<void**>(exeBase + proffsets::exe::kGlobal_HudManager);
            if (hudMgr) {
                void** vt = *reinterpret_cast<void***>(hudMgr);
                if (vt == reinterpret_cast<void**>(exeBase + proffsets::exe::kVtable_BF2HudManager)) {
                    uint8_t enabled = *reinterpret_cast<uint8_t*>(
                        reinterpret_cast<uintptr_t>(hudMgr) + proffsets::exe::kHudMgr_PointerEnabledOff);
                    if (enabled) {
                        auto fnDisable = reinterpret_cast<FnHudDisablePointer>(
                            vt[proffsets::exe::kSlot_HudMgr_DisablePointer]);
                        if (fnDisable) fnDisable(hudMgr);
                    }
                }
            }
        }
    }
}

LRESULT CALLBACK prbenchWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (g_activeOverlay) {
        return g_activeOverlay->handleWndProc(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

void ensureDirForFile(const std::string& filePath) {
    size_t pos = filePath.find_last_of("\\/");
    if (pos == std::string::npos) return;
    std::string dir = filePath.substr(0, pos);
    for (char& c : dir) {
        if (c == '/') c = '\\';
    }
    for (size_t i = 0; i < dir.size(); ++i) {
        if (dir[i] == '\\' && i > 0) {
            std::string sub = dir.substr(0, i);
            if (!(sub.size() == 2 && sub[1] == ':')) {
                CreateDirectoryA(sub.c_str(), nullptr);
            }
        }
    }
    CreateDirectoryA(dir.c_str(), nullptr);
}

} // namespace

Overlay::~Overlay() {
    shutdown();
}

bool Overlay::init(IDirect3DDevice9* realDev, HWND hwnd, MetricsTracker* metrics) {
    if (initialized_) return true;
    realDev_ = realDev;
    hwnd_ = hwnd;
    metrics_ = metrics;
    overlayVisible_ = metrics_ ? metrics_->config().overlayEnabled : true;
    interactive_ = false;

    if (!realDev_ || !hwnd_) return false;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr; // Don't litter game directory with imgui.ini
    io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 5.0f;
    style.FrameRounding = 3.0f;
    style.WindowBorderSize = 1.0f;
    style.WindowPadding = ImVec2(8.0f, 6.0f);
    style.ItemSpacing = ImVec2(6.0f, 4.0f);
    style.Colors[ImGuiCol_WindowBg] = ImVec4(0.06f, 0.08f, 0.11f, 0.86f);
    style.Colors[ImGuiCol_TitleBg] = ImVec4(0.10f, 0.16f, 0.24f, 0.92f);
    style.Colors[ImGuiCol_TitleBgActive] = ImVec4(0.14f, 0.24f, 0.36f, 0.95f);

    if (!ImGui_ImplWin32_Init(hwnd_)) {
        ImGui::DestroyContext();
        return false;
    }
    if (!ImGui_ImplDX9_Init(realDev_)) {
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        return false;
    }

    realDev_->CreateStateBlock(D3DSBT_ALL, &stateBlock_);

    g_activeOverlay = this;
    origWndProc_ = reinterpret_cast<WNDPROC>(
        SetWindowLongPtrA(hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(prbenchWndProc)));

    const char* aj = std::getenv("PRBENCH_AUTO_JOIN");
    autoJoin_ = (aj && aj[0] == '1');
    if (autoJoin_) {
        installDirectAutoReadyHook();
        g_directAutoReadyArmed = true;
    }
    const char* hh = std::getenv("PRBENCH_HIDE_HUD");
    hideHud_ = (hh && hh[0] == '1');
    const char* hc = std::getenv("PRBENCH_HIDE_CURSOR");
    hideCursor_ = hideHud_ || (hc ? (hc[0] == '1') : autoJoin_);
    if (hideCursor_) {
        installHudPointerSuppressHook();
    }
    autoJoinLoadReady_ = false;
    autoJoinSawLoad_ = false;
    autoJoinProbeIdx_ = 0;
    autoJoinPhase_ = 0;
    lastAutoJoinMs_ = 0;
    autoJoinReadyAtMs_ = 0;
    autoJoinDbgSaved_ = false;

    initialized_ = true;
    return true;
}

void Overlay::shutdown() {
    if (!initialized_) return;
    removeDirectAutoReadyHook();
    removeHudPointerSuppressHook();
    if (hwnd_ && origWndProc_) {
        SetWindowLongPtrA(hwnd_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(origWndProc_));
        origWndProc_ = nullptr;
    }
    if (g_activeOverlay == this) g_activeOverlay = nullptr;

    closeVideo();
    releaseVideoSurface();

    if (stateBlock_) {
        stateBlock_->Release();
        stateBlock_ = nullptr;
    }
    ImGui_ImplDX9_Shutdown();
    ImGui_ImplWin32_Shutdown();
    ImGui::DestroyContext();
    initialized_ = false;
}

void Overlay::onBeforeReset() {
    if (!initialized_) return;
    releaseVideoSurface();
    if (stateBlock_) {
        stateBlock_->Release();
        stateBlock_ = nullptr;
    }
    ImGui_ImplDX9_InvalidateDeviceObjects();
}

void Overlay::onAfterReset(IDirect3DDevice9* realDev) {
    if (!initialized_) return;
    realDev_ = realDev;
    if (realDev_) {
        realDev_->CreateStateBlock(D3DSBT_ALL, &stateBlock_);
        ImGui_ImplDX9_CreateDeviceObjects();
    }
}

LRESULT Overlay::handleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    // Handle hotkeys on initial press (not auto-repeat)
    if (msg == WM_KEYDOWN && (lParam & (1 << 30)) == 0) {
        if (wParam == VK_F10) {
            overlayVisible_ = !overlayVisible_;
            if (!overlayVisible_) interactive_ = false;
            return 0;
        }
        if (wParam == VK_F11) {
            if (!overlayVisible_) overlayVisible_ = true;
            interactive_ = !interactive_;
            return 0;
        }
        if (wParam == VK_F9 && metrics_) {
            if (metrics_->isRecording()) {
                metrics_->stopAndFlush();
                statusBanner_ = "Saved CSV + Summary JSON";
            } else {
                metrics_->startRecording();
                statusBanner_ = "Recording started...";
            }
            statusBannerUntil_ = metrics_->lastFrame().elapsedSec + 3.0;
            return 0;
        }
        if (wParam == VK_F12) {
            pendingScreenshot_ = true;
            return 0;
        }
    }

    if (initialized_ && overlayVisible_ && interactive_) {
        if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam)) {
            return TRUE;
        }
        ImGuiIO& io = ImGui::GetIO();
        bool isMouse = (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST);
        bool isKey = (msg >= WM_KEYFIRST && msg <= WM_KEYLAST);
        if ((isMouse && io.WantCaptureMouse) || (isKey && io.WantCaptureKeyboard)) {
            return TRUE;
        }
    }

    return CallWindowProcA(origWndProc_, hwnd, msg, wParam, lParam);
}

void Overlay::render(IDirect3DDevice9* realDev) {
    if (!initialized_ || !realDev || !metrics_) return;

    // Auto-click PR's "SQUAD ASSIGNMENT" / "JOIN GAME" button once map load completes.
    // During map loading, PR runs ~330-400 FPS with the progress bar (utex=17, gpu~0.22ms).
    // Once "Verifying client data" finishes, the progress bar disappears (utex<=16, fps>900)
    // after a load-finish frame stall. We wait for that transition instead of clicking mid-load.
    // OpenBF2 LoadGameLogic ignores WM_LBUTTONDOWN and polls DirectInput mouse->buttonDown(1),
    // so we move the cursor and hold a real SendInput left-click across frames (~120ms).
    // Wait for loading bar to finish (utex <= 16, fps > 400), then push MenuEvent(15)
    // ("readyToPlay" -> RemoveLoadingScreen) directly via menuLogic->getSwiffHost()->pushEvent().
    if (autoJoin_) {
        if (metrics_->is3dActive()) {
            removeDirectAutoReadyHook();
            autoJoin_ = false;
        } else if (prbench::recoilShowcaseEnabled() || prbench::infantryShowcaseEnabled() || prbench::deviationShowcaseEnabled() || prbench::mouseShowcaseEnabled()) {
            // In live multiplayer showcases, hookLoadGameLogicIsDone fires MenuEvent(15)
            // once after loading flags clear; avoid duplicate pushEvent(15) retries.
        } else if (!autoJoinLoadReady_) {
            const FrameRecord& lf = metrics_->lastFrame();
            static bool s_sawLoadBar = false;
            static int s_idleStreak = 0;
            if (lf.frameIndex == 0) {
                s_sawLoadBar = false;
                s_idleStreak = 0;
            }
            if (lf.uniqueTextures >= 17) {
                s_sawLoadBar = true;
                autoJoinSawLoad_ = true;
            } else if (lf.frameIndex >= 1) {
                autoJoinSawLoad_ = true;
            }
            // Wait for progress bar (utex>=17) to clear (utex<=16). Works even when pr_qol's
            // frame pacer caps menu/unfocused FPS below 400 FPS.
            const bool loadBarCleared = s_sawLoadBar && lf.uniqueTextures <= 16 && lf.fps >= 15.0;
            const bool uncappedIdle = autoJoinSawLoad_ && lf.uniqueTextures <= 16 && lf.fps > 400.0;
            if (lf.frameIndex >= 5 && (loadBarCleared || uncappedIdle)) {
                ++s_idleStreak;
            } else {
                s_idleStreak = 0;
            }
            if (s_idleStreak >= 3) {
                autoJoinLoadReady_ = true;
                g_directAutoReadyArmed = true;
                autoJoinReadyAtMs_ = GetTickCount() + 50;
                lastAutoJoinMs_ = 0;
                std::string logPath = metrics_->config().outDir + "\\prbench.log";
                if (std::FILE* fp = std::fopen(logPath.c_str(), "ab")) {
                    std::fprintf(fp, "[prbench] autoJoinLoadReady at frame=%d fps=%.1f utex=%u\n",
                        lf.frameIndex, lf.fps, lf.uniqueTextures);
                    std::fclose(fp);
                }
            }
        } else {
            DWORD now = GetTickCount();
            if (now >= autoJoinReadyAtMs_ && now - lastAutoJoinMs_ >= 200) {
                lastAutoJoinMs_ = now;
                uintptr_t exeBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
                void* menuLogic = exeBase ? *reinterpret_cast<void**>(exeBase + 0x587358) : nullptr;
                void* host = nullptr;
                if (menuLogic) {
                    using FnGetHost = void*(__thiscall*)(void*);
                    void** mvt = *reinterpret_cast<void***>(menuLogic);
                    if (mvt && mvt[0x20 / 4]) {
                        host = reinterpret_cast<FnGetHost>(mvt[0x20 / 4])(menuLogic);
                    }
                }
                if (host) {
                    uint8_t l1 = *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(host) + 0x7B8);
                    uint8_t l2 = *reinterpret_cast<uint8_t*>(reinterpret_cast<uintptr_t>(host) + 0xEA8);
                    void** hvt = *reinterpret_cast<void***>(host);
                    int rcPush = -1;
                    if (hvt && hvt[0x2C / 4]) {
                        Vc71MenuEvent ev{15, 0, 0, 0, 0};
                        rcPush = reinterpret_cast<FnSwiffPushEvent>(hvt[0x2C / 4])(host, &ev);
                    }
                    if (autoJoinProbeIdx_ < 5) {
                        std::string logPath = metrics_->config().outDir + "\\prbench.log";
                        if (std::FILE* fp = std::fopen(logPath.c_str(), "ab")) {
                            std::fprintf(fp, "[prbench] autoJoin pushEvent(15) try=%d menu=%p host=%p l1=%u l2=%u rc=%d\n",
                                autoJoinProbeIdx_, menuLogic, host, l1, l2, rcPush);
                            std::fclose(fp);
                        }
                    }
                } else if (autoJoinProbeIdx_ < 5) {
                    std::string logPath = metrics_->config().outDir + "\\prbench.log";
                    if (std::FILE* fp = std::fopen(logPath.c_str(), "ab")) {
                        std::fprintf(fp, "[prbench] autoJoin try=%d menu=%p host=null\n", autoJoinProbeIdx_, menuLogic);
                        std::fclose(fp);
                    }
                }
                autoJoinProbeIdx_++;
            }
        }
    }

    // Suppress in-engine HUD (Renderer+0x6B1) and/or software cursor (BF2HudManager::disablePointer)
    // once 3D gameplay rendering is active (leaving loading screens intact).
    if ((hideHud_ || hideCursor_) && metrics_->is3dActive() && !interactive_) {
        applyEngineHudAndCursorHide(hideHud_, hideCursor_);
    }

    // Handle manual or scheduled clean screenshots BEFORE drawing ImGui
    bool doAutoSs = metrics_->shouldAutoScreenshotThisFrame();
    if (pendingScreenshot_ || doAutoSs) {
        pendingScreenshot_ = false;
        char tag[64];
        std::snprintf(tag, sizeof(tag), "%s_f%05d_%02d",
            metrics_->config().runLabel.c_str(),
            metrics_->lastFrame().frameIndex,
            screenshotSeq_++);
        std::string bmpPath = metrics_->config().outDir + "\\shot_" + tag + ".bmp";
        if (captureScreenshotBmp(realDev, bmpPath)) {
            metrics_->writeSnapshot(tag);
            statusBanner_ = std::string("Captured ") + tag + ".bmp + .json";
            statusBannerUntil_ = metrics_->lastFrame().elapsedSec + 3.0;
        }
    }

    const bool showcaseMode = prbench::recoilShowcaseEnabled();
    const bool infantryMode = prbench::infantryShowcaseEnabled();
    const bool deviationMode = prbench::deviationShowcaseEnabled();
    const bool mouseMode = prbench::mouseShowcaseEnabled();
    if (showcaseMode) {
        prbench::recoilShowcaseTickFrame(realDev, metrics_->lastFrame().frameIndex);
    }
    if (infantryMode) {
        prbench::infantryShowcaseTickFrame(realDev, metrics_->lastFrame().frameIndex);
    }
    if (deviationMode) {
        prbench::deviationShowcaseTickFrame(realDev, metrics_->lastFrame().frameIndex);
    }
    if (mouseMode) {
        prbench::mouseShowcaseTickFrame(realDev, metrics_->lastFrame().frameIndex);
    }

    // In infantry or deviation showcase mode, render the 3D/cone overlay
    // BEFORE video capture so the wireframes/cones are baked into the captured video.
    const bool wantsBakedOverlay =
        (infantryMode && prbench::infantryShowcaseWantsOverlay()) ||
        (deviationMode && prbench::deviationShowcaseWantsOverlay());
    if (wantsBakedOverlay) {
        if (stateBlock_) stateBlock_->Capture();

        IDirect3DSurface9* savedRt = nullptr;
        IDirect3DSurface9* savedDs = nullptr;
        IDirect3DVertexShader9* savedVs = nullptr;
        IDirect3DPixelShader9* savedPs = nullptr;
        D3DVIEWPORT9 savedVp{};
        realDev->GetRenderTarget(0, &savedRt);
        realDev->GetDepthStencilSurface(&savedDs);
        realDev->GetViewport(&savedVp);
        realDev->GetVertexShader(&savedVs);
        realDev->GetPixelShader(&savedPs);

        IDirect3DSurface9* backBuf = nullptr;
        if (SUCCEEDED(realDev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuf)) && backBuf) {
            realDev->SetRenderTarget(0, backBuf);
            D3DSURFACE_DESC desc{};
            if (SUCCEEDED(backBuf->GetDesc(&desc))) {
                D3DVIEWPORT9 vp{0, 0, desc.Width, desc.Height, 0.0f, 1.0f};
                realDev->SetViewport(&vp);
            }
            backBuf->Release();
        }
        realDev->SetVertexShader(nullptr);
        realDev->SetPixelShader(nullptr);

        ImGui::GetIO().MouseDrawCursor = false;
        ImGui_ImplDX9_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        if (infantryMode && prbench::infantryShowcaseWantsOverlay()) {
            prbench::infantryShowcaseDrawOverlay();
        }
        if (deviationMode && prbench::deviationShowcaseWantsOverlay()) {
            prbench::deviationShowcaseDrawOverlay();
        }
        ImGui::EndFrame();
        if (SUCCEEDED(realDev->BeginScene())) {
            ImGui::Render();
            ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
            realDev->EndScene();
        }

        if (stateBlock_) stateBlock_->Apply();
        if (savedRt) { realDev->SetRenderTarget(0, savedRt); savedRt->Release(); }
        if (savedDs) { realDev->SetDepthStencilSurface(savedDs); savedDs->Release(); }
        realDev->SetViewport(&savedVp);
        if (savedVs) { realDev->SetVertexShader(savedVs); savedVs->Release(); }
        if (savedPs) { realDev->SetPixelShader(savedPs); savedPs->Release(); }
    }

    // Frame-locked raw BGRX video capture for every recorded 3D frame
    const bool captureThisFrame = showcaseMode
        ? prbench::recoilShowcaseShouldCaptureFrame()
        : (infantryMode
            ? prbench::infantryShowcaseShouldCaptureFrame()
            : (deviationMode
                ? prbench::deviationShowcaseShouldCaptureFrame()
                : (metrics_->isRecording() && metrics_->is3dActive() && metrics_->warmupRemaining() == 0)));
    if (!videoFailed_ && !metrics_->config().videoOutPath.empty() && captureThisFrame) {
        if (captureVideoFrame(realDev)) {
            if (showcaseMode) prbench::recoilShowcaseOnVideoFrameWritten();
            if (infantryMode) prbench::infantryShowcaseOnVideoFrameWritten();
            if (deviationMode) prbench::deviationShowcaseOnVideoFrameWritten();
        }
    }
    if ((showcaseMode && prbench::recoilShowcaseWantsExit()) ||
        (infantryMode && prbench::infantryShowcaseWantsExit()) ||
        (deviationMode && prbench::deviationShowcaseWantsExit()) ||
        (mouseMode && prbench::mouseShowcaseWantsExit())) {
        closeVideo();
        ExitProcess(0);
    }

    // Zero overhead when overlay is hidden (e.g. timedemo benchmark mode)
    if (!overlayVisible_) return;

    // Save full device state so BF2's RendDX9 StateManager never desyncs
    if (stateBlock_) stateBlock_->Capture();

    IDirect3DSurface9* savedRt = nullptr;
    IDirect3DSurface9* savedDs = nullptr;
    IDirect3DVertexShader9* savedVs = nullptr;
    IDirect3DPixelShader9* savedPs = nullptr;
    D3DVIEWPORT9 savedVp{};
    realDev->GetRenderTarget(0, &savedRt);
    realDev->GetDepthStencilSurface(&savedDs);
    realDev->GetViewport(&savedVp);
    realDev->GetVertexShader(&savedVs);
    realDev->GetPixelShader(&savedPs);

    IDirect3DSurface9* backBuf = nullptr;
    if (SUCCEEDED(realDev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuf)) && backBuf) {
        realDev->SetRenderTarget(0, backBuf);
        D3DSURFACE_DESC desc{};
        if (SUCCEEDED(backBuf->GetDesc(&desc))) {
            D3DVIEWPORT9 vp{0, 0, desc.Width, desc.Height, 0.0f, 1.0f};
            realDev->SetViewport(&vp);
        }
        backBuf->Release();
    }
    realDev->SetVertexShader(nullptr);
    realDev->SetPixelShader(nullptr);

    ImGuiIO& io = ImGui::GetIO();
    io.MouseDrawCursor = interactive_;

    ImGui_ImplDX9_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();

    drawMainWindow();

    ImGui::EndFrame();
    if (SUCCEEDED(realDev->BeginScene())) {
        ImGui::Render();
        ImGui_ImplDX9_RenderDrawData(ImGui::GetDrawData());
        realDev->EndScene();
    }

    // Restore exact original D3D9 state
    if (stateBlock_) stateBlock_->Apply();
    realDev->SetRenderTarget(0, savedRt);
    realDev->SetDepthStencilSurface(savedDs);
    realDev->SetViewport(&savedVp);
    realDev->SetVertexShader(savedVs);
    realDev->SetPixelShader(savedPs);

    if (savedRt) savedRt->Release();
    if (savedDs) savedDs->Release();
    if (savedVs) savedVs->Release();
    if (savedPs) savedPs->Release();
}

void Overlay::drawDeltaText(double cur, double base, bool higherIsBetter, const char* fmt) {
    ImGui::Text(fmt, cur);
    if (base > 0.0001) {
        double pct = ((cur - base) / base) * 100.0;
        bool good = higherIsBetter ? (pct >= 0.0) : (pct <= 0.0);
        ImVec4 col = good ? ImVec4(0.30f, 0.92f, 0.45f, 1.0f) : ImVec4(0.95f, 0.35f, 0.35f, 1.0f);
        ImGui::SameLine();
        ImGui::TextColored(col, "(%+.1f%%)", pct);
    }
}

void Overlay::drawMainWindow() {
    const FrameRecord& f = metrics_->lastFrame();
    const BaselineMetrics& base = metrics_->baseline();

    ImGui::SetNextWindowPos(ImVec2(12.0f, 12.0f), ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowSize(ImVec2(390.0f, 0.0f), ImGuiCond_FirstUseEver);

    ImGuiWindowFlags flags = ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoFocusOnAppearing;
    if (!interactive_) {
        flags |= ImGuiWindowFlags_NoInputs;
    }

    char title[128];
    std::snprintf(title, sizeof(title), "PR:BF2 Perf Hook [%s]###prbench",
        metrics_->config().runLabel.c_str());

    if (ImGui::Begin(title, nullptr, flags)) {
        // Status row
        if (metrics_->isRecording()) {
            if (!metrics_->is3dActive()) {
                ImGui::TextColored(ImVec4(0.95f, 0.80f, 0.25f, 1.0f), "WAIT 3D (DC < %d)", metrics_->config().min3dDrawCalls);
            } else if (metrics_->warmupRemaining() > 0) {
                ImGui::TextColored(ImVec4(0.95f, 0.80f, 0.25f, 1.0f), "WARMUP (%d left)", metrics_->warmupRemaining());
            } else {
                ImGui::TextColored(ImVec4(0.95f, 0.30f, 0.30f, 1.0f), "REC %d frames", metrics_->recordedCount());
                if (metrics_->config().maxFrames > 0) {
                    ImGui::SameLine();
                    ImGui::Text("/ %d", metrics_->config().maxFrames);
                }
            }
        } else {
            ImGui::TextColored(ImVec4(0.55f, 0.65f, 0.75f, 1.0f), "IDLE (%d saved)", metrics_->recordedCount());
        }
        ImGui::SameLine();
        ImGui::TextDisabled(interactive_ ? " | [MOUSE ON]" : " | [CLICK-THROUGH]");

        if (!statusBanner_.empty() && f.elapsedSec < statusBannerUntil_) {
            ImGui::TextColored(ImVec4(0.35f, 0.90f, 0.95f, 1.0f), "%s", statusBanner_.c_str());
        }

        ImGui::Separator();

        // Key headline table
        if (ImGui::BeginTable("headline", 2, ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::Text("FPS / Frame");
            ImGui::TableNextColumn();
            drawDeltaText(f.fps, base.loaded ? base.avgFps : 0.0, true, "%.1f fps");
            ImGui::SameLine();
            ImGui::TextDisabled("(%.2f ms)", f.frameMs);

            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::Text("CPU Submit / GPU");
            ImGui::TableNextColumn();
            ImGui::Text("%.2f ms", f.cpuSubmitMs);
            ImGui::SameLine();
            if (f.gpuMs >= 0.0) {
                ImGui::Text("/ %.2f ms GPU", f.gpuMs);
            } else {
                ImGui::TextDisabled("/ GPU N/A");
            }

            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::Text("Draw Calls");
            ImGui::TableNextColumn();
            drawDeltaText(f.drawCalls, base.loaded ? base.avgDrawCalls : 0.0, false, "%.0f");
            ImGui::SameLine();
            ImGui::TextDisabled("(BB:%u Off:%u)", f.backbufferDcs, f.offscreenDcs);

            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::Text("Triangles / Tris/DC");
            ImGui::TableNextColumn();
            drawDeltaText(f.triangles / 1000.0, base.loaded ? (base.avgTriangles / 1000.0) : 0.0, false, "%.1fK");
            ImGui::SameLine();
            ImGui::Text("(%.0f/DC)", f.trisPerDc);

            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::Text("Unique Tex / Binds");
            ImGui::TableNextColumn();
            drawDeltaText(f.uniqueTextures, base.loaded ? base.avgUniqueTex : 0.0, false, "%.0f");
            ImGui::SameLine();
            ImGui::TextDisabled("(%u binds)", f.texBinds);

            ImGui::TableNextRow();
            ImGui::TableNextColumn(); ImGui::Text("Shader Switches");
            ImGui::TableNextColumn();
            drawDeltaText(f.vsSwitches + f.psSwitches, base.loaded ? base.avgShaderSwitches : 0.0, false, "%.0f");
            ImGui::SameLine();
            ImGui::TextDisabled("(VS:%u PS:%u)", f.vsSwitches, f.psSwitches);

            ImGui::EndTable();
        }

        // Sparklines
        char overlayTxt[64];
        std::snprintf(overlayTxt, sizeof(overlayTxt), "Frame %.2f ms", f.frameMs);
        ImGui::PlotLines("##fms", metrics_->frameMsHistory(), MetricsTracker::kHistoryLen,
            metrics_->historyOffset(), overlayTxt, 0.0f, 40.0f, ImVec2(-1.0f, 42.0f));

        std::snprintf(overlayTxt, sizeof(overlayTxt), "Draw Calls %u", f.drawCalls);
        ImGui::PlotLines("##dcs", metrics_->dcHistory(), MetricsTracker::kHistoryLen,
            metrics_->historyOffset(), overlayTxt, 0.0f, 4500.0f, ImVec2(-1.0f, 34.0f));

        // Collapsible detail sections
        if (ImGui::CollapsingHeader("Passes & State")) {
            ImGui::Text("RT switches: %u | RS: %u | VB: %u | IB: %u | VDecl: %u",
                f.rtSwitches, f.rsChanges, f.vbBinds, f.ibBinds, f.vdeclBinds);
            ImGui::Text("VRAM Created: Tex %.1f MB (%u) | Geom %.1f MB (%u) | Avail %.0f MB",
                metrics_->createdTexBytesMb(), metrics_->totalTexturesCreated(),
                metrics_->createdGeomBytesMb(), metrics_->totalBuffersCreated(),
                f.availTexMb);

            const auto& passes = metrics_->lastPasses();
            if (!passes.empty() && ImGui::BeginTable("passes", 4, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg)) {
                ImGui::TableSetupColumn("Pass");
                ImGui::TableSetupColumn("Size");
                ImGui::TableSetupColumn("DCs");
                ImGui::TableSetupColumn("Tris");
                ImGui::TableHeadersRow();
                int shown = 0;
                for (const auto& p : passes) {
                    if (shown++ >= 8) break;
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%s", p.isBackBuffer ? "BackBuffer" : "Offscreen");
                    ImGui::TableNextColumn();
                    if (p.width > 0) ImGui::Text("%ux%u", p.width, p.height);
                    else ImGui::TextDisabled("-");
                    ImGui::TableNextColumn(); ImGui::Text("%u", p.drawCalls);
                    ImGui::TableNextColumn(); ImGui::Text("%.1fK", p.triangles / 1000.0f);
                }
                ImGui::EndTable();
            }
        }

        if (ImGui::CollapsingHeader("Top Shaders (by DCs)")) {
            const auto& shaders = metrics_->lastTopShaders();
            if (!shaders.empty() && ImGui::BeginTable("shaders", 4, ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg)) {
                ImGui::TableSetupColumn("VS / PS");
                ImGui::TableSetupColumn("DCs");
                ImGui::TableSetupColumn("Tris");
                ImGui::TableSetupColumn("T/DC");
                ImGui::TableHeadersRow();
                int shown = 0;
                for (const auto& s : shaders) {
                    if (shown++ >= 10) break;
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::Text("%04X / %04X",
                        static_cast<unsigned>((s.vs >> 4) & 0xFFFF),
                        static_cast<unsigned>((s.ps >> 4) & 0xFFFF));
                    ImGui::TableNextColumn(); ImGui::Text("%u", s.drawCalls);
                    ImGui::TableNextColumn(); ImGui::Text("%.1fK", s.triangles / 1000.0f);
                    ImGui::TableNextColumn();
                    ImGui::Text("%.0f", s.drawCalls ? (static_cast<float>(s.triangles) / s.drawCalls) : 0.0f);
                }
                ImGui::EndTable();
            }
        }

        if (base.loaded && ImGui::CollapsingHeader("Baseline Diff")) {
            ImGui::Text("Baseline: %s", base.label.c_str());
            ImGui::Text("FPS: %.1f -> %.1f | DCs: %.0f -> %u | Tris: %.1fK -> %.1fK",
                base.avgFps, f.fps, base.avgDrawCalls, f.drawCalls,
                base.avgTriangles / 1000.0, f.triangles / 1000.0);
        }

        ImGui::Separator();
        ImGui::TextDisabled("F9:Rec  F10:HUD  F11:Mouse  F12:Shot+JSON");
    }
    ImGui::End();
}

bool Overlay::captureScreenshotBmp(IDirect3DDevice9* realDev, const std::string& path) {
    if (!realDev) return false;
    IDirect3DSurface9* backBuf = nullptr;
    if (FAILED(realDev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuf)) || !backBuf) {
        return false;
    }
    D3DSURFACE_DESC desc{};
    if (FAILED(backBuf->GetDesc(&desc))) {
        backBuf->Release();
        return false;
    }

    IDirect3DSurface9* sysSurf = nullptr;
    HRESULT hr = realDev->CreateOffscreenPlainSurface(
        desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &sysSurf, nullptr);
    if (FAILED(hr) || !sysSurf) {
        backBuf->Release();
        return false;
    }

    IDirect3DSurface9* srcSurf = backBuf;
    IDirect3DSurface9* resolveSurf = nullptr;
    if (desc.MultiSampleType != D3DMULTISAMPLE_NONE) {
        HRESULT rhr = realDev->CreateRenderTarget(
            desc.Width, desc.Height, desc.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &resolveSurf, nullptr);
        if (FAILED(rhr) || !resolveSurf) {
            sysSurf->Release();
            backBuf->Release();
            return false;
        }
        rhr = realDev->StretchRect(backBuf, nullptr, resolveSurf, nullptr, D3DTEXF_NONE);
        if (FAILED(rhr)) {
            resolveSurf->Release();
            sysSurf->Release();
            backBuf->Release();
            return false;
        }
        srcSurf = resolveSurf;
    }

    hr = realDev->GetRenderTargetData(srcSurf, sysSurf);
    if (resolveSurf) resolveSurf->Release();
    backBuf->Release();
    if (FAILED(hr)) {
        sysSurf->Release();
        return false;
    }

    D3DLOCKED_RECT lr{};
    if (FAILED(sysSurf->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
        sysSurf->Release();
        return false;
    }

    ensureDirForFile(path);
    std::FILE* fp = std::fopen(path.c_str(), "wb");
    if (!fp) {
        sysSurf->UnlockRect();
        sysSurf->Release();
        return false;
    }

    const uint32_t w = desc.Width;
    const uint32_t h = desc.Height;
    const uint32_t rowStride = ((w * 3 + 3) & ~3u);
    const uint32_t imgBytes = rowStride * h;

    BITMAPFILEHEADER bfh{};
    bfh.bfType = 0x4D42; // "BM"
    bfh.bfOffBits = sizeof(BITMAPFILEHEADER) + sizeof(BITMAPINFOHEADER);
    bfh.bfSize = bfh.bfOffBits + imgBytes;

    BITMAPINFOHEADER bih{};
    bih.biSize = sizeof(BITMAPINFOHEADER);
    bih.biWidth = static_cast<LONG>(w);
    bih.biHeight = static_cast<LONG>(h); // bottom-up
    bih.biPlanes = 1;
    bih.biBitCount = 24;
    bih.biCompression = BI_RGB;
    bih.biSizeImage = imgBytes;

    std::fwrite(&bfh, sizeof(bfh), 1, fp);
    std::fwrite(&bih, sizeof(bih), 1, fp);

    std::vector<uint8_t> row(rowStride, 0);
    const uint8_t* basePtr = static_cast<const uint8_t*>(lr.pBits);
    for (int y = static_cast<int>(h) - 1; y >= 0; --y) {
        const uint8_t* src = basePtr + static_cast<size_t>(y) * static_cast<size_t>(lr.Pitch);
        for (uint32_t x = 0; x < w; ++x) {
            // X8R8G8B8 / A8R8G8B8 in memory is B, G, R, X/A — exact BMP order
            row[x * 3 + 0] = src[x * 4 + 0];
            row[x * 3 + 1] = src[x * 4 + 1];
            row[x * 3 + 2] = src[x * 4 + 2];
        }
        std::fwrite(row.data(), 1, rowStride, fp);
    }

    std::fclose(fp);
    sysSurf->UnlockRect();
    sysSurf->Release();
    return true;
}

void Overlay::releaseVideoSurface() {
    if (videoSurf_) {
        videoSurf_->Release();
        videoSurf_ = nullptr;
    }
    videoW_ = 0;
    videoH_ = 0;
    videoFmt_ = D3DFMT_UNKNOWN;
}

void Overlay::closeVideo() {
    if (videoFp_) {
        std::fflush(videoFp_);
        std::fclose(videoFp_);
        videoFp_ = nullptr;
        if (metrics_) {
            std::string logPath = metrics_->config().outDir + "\\prbench.log";
            if (std::FILE* lfp = std::fopen(logPath.c_str(), "ab")) {
                std::fprintf(lfp, "[prbench] video capture closed: %d frames (%ux%u)\n",
                    videoFramesWritten_, videoW_, videoH_);
                std::fclose(lfp);
            }
        }
    }
}

bool Overlay::captureVideoFrame(IDirect3DDevice9* realDev) {
    if (!realDev || !metrics_) return false;

    if (!videoFp_) {
        const std::string& path = metrics_->config().videoOutPath;
        ensureDirForFile(path);
        videoFp_ = std::fopen(path.c_str(), "wb");
        if (!videoFp_) {
            videoFailed_ = true;
            return false;
        }
        std::setvbuf(videoFp_, nullptr, _IONBF, 0);
    }

    IDirect3DSurface9* backBuf = nullptr;
    if (FAILED(realDev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &backBuf)) || !backBuf) {
        return false;
    }
    D3DSURFACE_DESC desc{};
    if (FAILED(backBuf->GetDesc(&desc))) {
        backBuf->Release();
        return false;
    }

    if (!videoSurf_ || desc.Width != videoW_ || desc.Height != videoH_ || desc.Format != videoFmt_) {
        releaseVideoSurface();
        HRESULT chr = realDev->CreateOffscreenPlainSurface(
            desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &videoSurf_, nullptr);
        if (FAILED(chr) || !videoSurf_) {
            backBuf->Release();
            return false;
        }
        videoW_ = desc.Width;
        videoH_ = desc.Height;
        videoFmt_ = desc.Format;
    }

    HRESULT hr = realDev->GetRenderTargetData(backBuf, videoSurf_);
    backBuf->Release();
    if (FAILED(hr)) return false;

    D3DLOCKED_RECT lr{};
    if (FAILED(videoSurf_->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
        return false;
    }

    const size_t rowBytes = static_cast<size_t>(videoW_) * 4u;
    const uint8_t* basePtr = static_cast<const uint8_t*>(lr.pBits);
    bool ok = true;
    if (static_cast<size_t>(lr.Pitch) == rowBytes) {
        ok = (std::fwrite(basePtr, 1, rowBytes * videoH_, videoFp_) == rowBytes * videoH_);
    } else {
        for (UINT y = 0; y < videoH_; ++y) {
            if (std::fwrite(basePtr + static_cast<size_t>(y) * static_cast<size_t>(lr.Pitch), 1, rowBytes, videoFp_) != rowBytes) {
                ok = false;
                break;
            }
        }
    }

    videoSurf_->UnlockRect();
    if (ok) {
        videoFramesWritten_++;
    } else {
        videoFailed_ = true;
        closeVideo();
    }
    return ok;
}

} // namespace prbench
