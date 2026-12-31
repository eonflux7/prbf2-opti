#pragma once

namespace prbench {

// Activated ONLY when PRBENCH_DEVIATION_SHOWCASE=1 is set in the environment.
bool deviationShowcaseEnabled();

// Called at Direct3DCreate9 (before BF2::init calls BF2Engine::startGame).
void initDeviationShowcaseAtDirect3DCreate9();

// Called once per frame inside Overlay::render right before video capture.
void deviationShowcaseTickFrame(void* realDev, int frameIdx);

// Whether to bake the in-engine deviation cone & 3D bullet pip overlay before video capture.
bool deviationShowcaseWantsOverlay();

// Draws clean minimal 1-sigma / 2-sigma projected cone rings & 3D bullet impact pips via ImGui.
void deviationShowcaseDrawOverlay();

// Controls exact start/stop of raw FIFO video capture.
bool deviationShowcaseShouldCaptureFrame();

// Called immediately after Overlay::captureVideoFrame succeeds for a frame.
void deviationShowcaseOnVideoFrameWritten();

// True once scripted choreography finished and Overlay should close video FIFO then exit.
bool deviationShowcaseWantsExit();

// Flush telemetry CSVs on exit.
void shutdownDeviationShowcase();

} // namespace prbench
