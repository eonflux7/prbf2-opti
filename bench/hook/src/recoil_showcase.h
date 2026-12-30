#pragma once

#include <cstdint>

namespace prbench {

// Activated ONLY when PRBENCH_RECOIL_SHOWCASE=1 is set in the environment.
bool recoilShowcaseEnabled();

// Called at Direct3DCreate9 (before BF2::init calls BF2Engine::startGame).
// Patches the menu-flow branch so +joinServer connects directly to a local test server.
void initRecoilShowcaseAtDirect3DCreate9();

// Called once per frame inside Overlay::render right before video capture.
void recoilShowcaseTickFrame(void* realDev, int frameIdx);

// When recoilShowcaseEnabled(), controls exact start/stop of raw FIFO video capture.
bool recoilShowcaseShouldCaptureFrame();

// Called immediately after Overlay::captureVideoFrame succeeds for a frame.
void recoilShowcaseOnVideoFrameWritten();

// True once capture + tail finished and Overlay should close video FIFO then exit.
bool recoilShowcaseWantsExit();

// Flush telemetry CSV on exit.
void shutdownRecoilShowcase();

} // namespace prbench
