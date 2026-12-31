#pragma once

#include <cstdint>

namespace prbench {

// Activated ONLY when PRBENCH_MOUSE_SHOWCASE=1 is set in the environment.
bool mouseShowcaseEnabled();

// Called at Direct3DCreate9 (before BF2::init calls BF2Engine::startGame).
// Patches direct-join + net version, installs passive reconcile observer and setup-only aligner.
void initMouseShowcaseAtDirect3DCreate9();

// Called once per rendered frame inside Overlay::render.
void mouseShowcaseTickFrame(void* realDev, int frameIdx);

// True once all humanoid mouse phases finished and Overlay should flush & exit cleanly.
bool mouseShowcaseWantsExit();

// Stop injector thread cleanly, release any virtual mouse buttons, and flush CSV telemetry.
void shutdownMouseShowcase();

} // namespace prbench
