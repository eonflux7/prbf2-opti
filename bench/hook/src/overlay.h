#pragma once

#include <d3d9.h>
#include <windows.h>
#include <cstdio>
#include <string>
#include "metrics.h"

namespace prbench {

class Overlay {
public:
    Overlay() = default;
    ~Overlay();

    bool init(IDirect3DDevice9* realDev, HWND hwnd, MetricsTracker* metrics);
    void shutdown();

    void onBeforeReset();
    void onAfterReset(IDirect3DDevice9* realDev);

    // Renders the HUD onto backbuffer (only if overlayVisible_ is true)
    void render(IDirect3DDevice9* realDev);

    // Captures current backbuffer to a 24-bit BMP file
    bool captureScreenshotBmp(IDirect3DDevice9* realDev, const std::string& path);

    // Frame-locked raw BGRX capture (used when PRBENCH_VIDEO_OUT is set)
    void closeVideo();

    bool isVisible() const { return overlayVisible_; }
    void setVisible(bool v) { overlayVisible_ = v; }
    bool isInteractive() const { return interactive_; }

    // Called from subclassed WndProc
    LRESULT handleWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

private:
    void drawMainWindow();
    void drawDeltaText(double cur, double base, bool higherIsBetter, const char* fmt);

    IDirect3DDevice9* realDev_ = nullptr;
    IDirect3DStateBlock9* stateBlock_ = nullptr;
    HWND hwnd_ = nullptr;
    WNDPROC origWndProc_ = nullptr;
    MetricsTracker* metrics_ = nullptr;

    bool initialized_ = false;
    bool overlayVisible_ = true;
    bool interactive_ = false;
    bool hideHud_ = false;
    bool hideCursor_ = false;
    bool autoJoin_ = false;
    bool autoJoinLoadReady_ = false;
    bool autoJoinSawLoad_ = false;
    int autoJoinProbeIdx_ = 0;
    int autoJoinPhase_ = 0; // 0=move, 1=down, 2=up
    DWORD lastAutoJoinMs_ = 0;
    DWORD autoJoinReadyAtMs_ = 0;
    bool autoJoinDbgSaved_ = false;
    bool pendingScreenshot_ = false;
    int screenshotSeq_ = 0;
    std::string statusBanner_;
    double statusBannerUntil_ = 0.0;

    // Frame-locked raw video dump state
    bool captureVideoFrame(IDirect3DDevice9* realDev);
    void releaseVideoSurface();
    std::FILE* videoFp_ = nullptr;
    bool videoFailed_ = false;
    IDirect3DSurface9* videoSurf_ = nullptr;
    UINT videoW_ = 0;
    UINT videoH_ = 0;
    D3DFORMAT videoFmt_ = D3DFMT_UNKNOWN;
    int videoFramesWritten_ = 0;
};

} // namespace prbench
