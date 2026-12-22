#include "overlay.h"

#include "imgui.h"
#include "backends/imgui_impl_dx9.h"
#include "backends/imgui_impl_win32.h"

#include <cstdio>
#include <cstring>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace prbench {

namespace {

Overlay* g_activeOverlay = nullptr;

// Direct LoadGameLogic::isDone() hook (PRBF2.exe vtable 0x008A2C08, slot 11 +0x2C = 0x004A4510)
// Skips the flaky Flash "SQUAD ASSIGNMENT" / "JOIN GAME" click completely once loading finishes.
using FnLoadGameIsDone = bool(__thiscall*)(void* self);
void** g_loadLogicDoneSlot = nullptr;
FnLoadGameIsDone g_origLoadLogicIsDone = nullptr;
volatile bool g_directAutoReadyArmed = false;

bool __fastcall hookLoadGameLogicIsDone(void* self, void* /*edx*/) {
    if (g_directAutoReadyArmed && self) {
        *(reinterpret_cast<uint8_t*>(self) + 0x9) = 1;
        return true;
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
    g_origLoadLogicIsDone = reinterpret_cast<FnLoadGameIsDone>(*slot);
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
    if (autoJoin_) {
        if (metrics_->is3dActive()) {
            removeDirectAutoReadyHook();
            if (autoJoinPhase_ == 2) {
                INPUT up{};
                up.type = INPUT_MOUSE;
                up.mi.dwFlags = MOUSEEVENTF_LEFTUP;
                SendInput(1, &up, sizeof(INPUT));
                autoJoinPhase_ = 0;
            }
            // Park cursor at bottom-right corner so BF2's software cursor stays out of center frame
            if (hwnd_) {
                RECT rc{};
                if (GetClientRect(hwnd_, &rc) && rc.right > 0 && rc.bottom > 0) {
                    POINT sp{rc.right - 1, rc.bottom - 1};
                    ClientToScreen(hwnd_, &sp);
                    SetCursorPos(sp.x, sp.y);
                    PostMessageA(hwnd_, WM_MOUSEMOVE, 0, MAKELPARAM(rc.right - 1, rc.bottom - 1));
                }
            }
            autoJoin_ = false;
        } else if (!autoJoinLoadReady_) {
            const FrameRecord& lf = metrics_->lastFrame();
            if (lf.uniqueTextures >= 17 || lf.frameIndex >= 1) {
                autoJoinSawLoad_ = true;
            }
            // Wait for 3 consecutive post-load idle frames (progress bar gone: utex<=16, fps>900).
            // Never trigger on mid-load frame stalls (>1000ms), which can fire before GameClient::load ends.
            static int s_idleStreak = 0;
            if (lf.frameIndex == 0) s_idleStreak = 0;
            if (autoJoinSawLoad_ && lf.frameIndex >= 5 && lf.uniqueTextures <= 16 && lf.fps > 900.0) {
                ++s_idleStreak;
            } else {
                s_idleStreak = 0;
            }
            if (s_idleStreak >= 3) {
                autoJoinLoadReady_ = true;
                g_directAutoReadyArmed = true;
                autoJoinReadyAtMs_ = GetTickCount() + 500; // SendInput fallback only if direct hook didn't transition
                lastAutoJoinMs_ = autoJoinReadyAtMs_;
            }
        } else if (hwnd_) {
            DWORD now = GetTickCount();
            DWORD interval = (autoJoinPhase_ == 0) ? 80 : 60;
            if (now >= autoJoinReadyAtMs_ && now - lastAutoJoinMs_ >= interval) {
                lastAutoJoinMs_ = now;
                RECT rc{};
                if (GetClientRect(hwnd_, &rc) && rc.right > 0 && rc.bottom > 0) {
                    struct ProbePt { float x; float y; };
                    // PR bottom-right "SQUAD ASSIGNMENT" button (bottom-center fallback for vanilla BF2)
                    static const ProbePt kProbes[] = {
                        {0.90f, 0.96f},
                        {0.86f, 0.96f},
                        {0.94f, 0.96f},
                        {0.50f, 0.93f},
                    };
                    const int nProbes = static_cast<int>(sizeof(kProbes) / sizeof(kProbes[0]));
                    const ProbePt& pt = kProbes[autoJoinProbeIdx_ % nProbes];
                    int cx = static_cast<int>(rc.right * pt.x);
                    int cy = static_cast<int>(rc.bottom * pt.y);
                    LPARAM lp = MAKELPARAM(cx, cy);

                    POINT sp{cx, cy};
                    ClientToScreen(hwnd_, &sp);

                    INPUT inp{};
                    inp.type = INPUT_MOUSE;

                    if (autoJoinPhase_ == 0) {
                        SetCursorPos(sp.x, sp.y);
                        PostMessageA(hwnd_, WM_MOUSEMOVE, 0, lp);
                        autoJoinPhase_ = 1;
                    } else if (autoJoinPhase_ == 1) {
                        SetCursorPos(sp.x, sp.y);
                        PostMessageA(hwnd_, WM_LBUTTONDOWN, MK_LBUTTON, lp);
                        inp.mi.dwFlags = MOUSEEVENTF_LEFTDOWN;
                        SendInput(1, &inp, sizeof(INPUT));
                        autoJoinPhase_ = 2;
                    } else {
                        PostMessageA(hwnd_, WM_LBUTTONUP, 0, lp);
                        inp.mi.dwFlags = MOUSEEVENTF_LEFTUP;
                        SendInput(1, &inp, sizeof(INPUT));
                        autoJoinPhase_ = 0;
                        autoJoinProbeIdx_++;
                        if (!autoJoinDbgSaved_ && autoJoinProbeIdx_ >= 12) {
                            autoJoinDbgSaved_ = true;
                            std::string dbgPath = metrics_->config().outDir + "\\autojoin_debug.bmp";
                            captureScreenshotBmp(realDev, dbgPath);
                        }
                    }
                }
            }
        }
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

    // Frame-locked raw BGRX video capture for every recorded 3D frame (pre-overlay)
    if (!videoFailed_ && !metrics_->config().videoOutPath.empty() &&
        metrics_->isRecording() && metrics_->is3dActive() && metrics_->warmupRemaining() == 0) {
        captureVideoFrame(realDev);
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

    hr = realDev->GetRenderTargetData(backBuf, sysSurf);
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
