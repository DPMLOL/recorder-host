#pragma once

#include <windows.h>

// Desktop duplication for the screens OBS's monitor_capture cannot duplicate: it only duplicates from its own
// render device, and Windows refuses that on hybrid PCs when the screen hangs off the other GPU (887A0004).
// This source duplicates on a device of the GPU that drives the screen and copies each frame through the CPU.
namespace screen_capture {

constexpr const char *kSourceId = "dpm_screen_capture";

// Once, after obs_startup.
void register_source();

// Why OBS's render device cannot duplicate `monitor`: DXGI_ERROR_NOT_FOUND (screen not on the render GPU),
// DXGI_ERROR_UNSUPPORTED (hybrid refusal), or S_OK when it can, or when the failure is one OBS retries on its own.
HRESULT render_device_refusal(HMONITOR monitor);

}  // namespace screen_capture
