#pragma once

#include <windows.h>

#include "config.h"
#include "pr_patch.h"

namespace propti {

// Fast Disconnect Pass (D1/D2):
//   - D1: O(N) ObjectTemplateManager::deleteAll(true) replacing retail's O(N^2) std::list::remove
//   - D2: 20ms interruptible select() wakeup in netClientThreadProc & NetServerThread::run
void installDisconnectOptHooks(HMODULE exeMod, const Config& cfg, LogFn logFn);

void logDisconnectOptStats(LogFn logFn);

} // namespace propti
