#pragma once

namespace prbench {

class MetricsTracker;

// L3 benchmark-only fast-forward accelerator:
// While MetricsTracker::isFastForwarding() is true (skipRenderRemaining > 0),
// bypasses Renderer::render (except every 500th frame for message/DXVK pumping),
// RagDollManager::update, and BfSound::update. All hooks are cleanly uninstalled
// as soon as fast-forward finishes (before warmup & recorded frames).
class FastForward {
public:
    static void activate(MetricsTracker* metrics);
    static void deactivate();
    static bool isActive();
    static int skippedRenderCount();
};

} // namespace prbench
