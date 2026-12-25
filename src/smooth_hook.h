#pragma once

#include "config.h"

namespace swat4smooth {

// Initialize config & install UE2 hooks if Core.dll and Engine.dll are loaded.
// Safe to call multiple times; idempotent once installed.
bool TryInstallSmoothHooks();

// Cleanly restore patched bytes and free trampolines on DLL unload.
void UninstallSmoothHooks();

bool AreSmoothHooksActive();

} // namespace swat4smooth
