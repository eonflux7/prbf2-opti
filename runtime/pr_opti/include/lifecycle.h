#pragma once

namespace propti {

// Invalidate all module caches on level teardown/reset (main-thread only).
void notifyLevelReset();

// Invalidate D3D9/effect/shader caches on device lost/reset/destroy (main-thread only).
void notifyDeviceLost();
void notifyDeviceReset();
void notifyDeviceDestroy();

} // namespace propti
