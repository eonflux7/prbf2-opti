#pragma once

namespace prbench {

bool infantryShowcaseEnabled();
bool infantryShowcaseIsActor();
void initInfantryShowcaseAtDirect3DCreate9();
void infantryShowcaseTickFrame(void* realDev, int frameIdx);
bool infantryShowcaseWantsOverlay();
void infantryShowcaseDrawOverlay();
bool infantryShowcaseShouldCaptureFrame();
void infantryShowcaseOnVideoFrameWritten();
bool infantryShowcaseWantsExit();
void shutdownInfantryShowcase();

} // namespace prbench
