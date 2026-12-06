#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>

#include <string>

namespace wind {

// Snapshot of one monitor in physical (per-monitor-DPI-aware) desktop pixels.
struct MonitorInfo {
    HMONITOR handle = nullptr;
    RECT bounds{};
    UINT dpiX = 96;
    UINT dpiY = 96;
    std::wstring deviceName;

    int Width() const { return bounds.right - bounds.left; }
    int Height() const { return bounds.bottom - bounds.top; }
    float ScaleX() const { return static_cast<float>(dpiX) / 96.0f; }
    float ScaleY() const { return static_cast<float>(dpiY) / 96.0f; }
    bool IsValid() const { return handle != nullptr && Width() > 0 && Height() > 0; }
};

// Monitor under the mouse cursor (nearest monitor if the cursor is off-screen,
// primary monitor if the cursor position cannot be read).
MonitorInfo GetMonitorAtCursor();

// Returns an invalid MonitorInfo (IsValid() == false) on failure.
MonitorInfo GetMonitorInfoForHandle(HMONITOR monitor);

} // namespace wind
