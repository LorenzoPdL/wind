#include "core/MonitorUtil.h"

#include "core/ComUtil.h"

#include <ShellScalingApi.h> // MONITOR_DPI_TYPE only; the function is resolved at runtime.

namespace wind {

namespace {

using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, MONITOR_DPI_TYPE, UINT*, UINT*);

GetDpiForMonitorFn ResolveGetDpiForMonitor() noexcept
{
    HMODULE shcore = GetModuleHandleW(L"shcore.dll");
    if (shcore == nullptr) {
        // Kept loaded for the life of the process; never freed.
        shcore = LoadLibraryExW(L"shcore.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (shcore == nullptr) {
        DebugLog(L"shcore.dll unavailable; using system DPI for all monitors");
        return nullptr;
    }
    return reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(shcore, "GetDpiForMonitor"));
}

GetDpiForMonitorFn GetDpiForMonitorProc() noexcept
{
    static const GetDpiForMonitorFn proc = ResolveGetDpiForMonitor();
    return proc;
}

UINT SystemDpi() noexcept
{
    if (const UINT dpi = GetDpiForSystem(); dpi != 0) {
        return dpi;
    }
    ScopedWindowDc screenDc(nullptr);
    if (screenDc) {
        if (const int dpi = GetDeviceCaps(screenDc.Get(), LOGPIXELSX); dpi > 0) {
            return static_cast<UINT>(dpi);
        }
    }
    return USER_DEFAULT_SCREEN_DPI;
}

void QueryMonitorDpi(HMONITOR monitor, UINT& dpiX, UINT& dpiY) noexcept
{
    if (const GetDpiForMonitorFn getDpi = GetDpiForMonitorProc(); getDpi != nullptr) {
        UINT x = 0;
        UINT y = 0;
        const HRESULT hr = getDpi(monitor, MDT_EFFECTIVE_DPI, &x, &y);
        if (SUCCEEDED(hr) && x != 0 && y != 0) {
            dpiX = x;
            dpiY = y;
            return;
        }
        DebugLogHr(L"GetDpiForMonitor", hr);
    }
    dpiX = dpiY = SystemDpi();
}

} // namespace

MonitorInfo GetMonitorInfoForHandle(HMONITOR monitor)
{
    MonitorInfo info;
    if (monitor == nullptr) {
        return info;
    }

    MONITORINFOEXW monitorInfo{};
    monitorInfo.cbSize = sizeof(monitorInfo);
    if (!GetMonitorInfoW(monitor, &monitorInfo)) {
        DebugLogHr(L"GetMonitorInfoW", HRESULT_FROM_WIN32(GetLastError()));
        return info;
    }

    info.handle = monitor;
    info.bounds = monitorInfo.rcMonitor;
    info.deviceName = monitorInfo.szDevice;
    QueryMonitorDpi(monitor, info.dpiX, info.dpiY);
    return info;
}

MonitorInfo GetMonitorAtCursor()
{
    POINT cursor{};
    HMONITOR monitor = nullptr;
    if (GetCursorPos(&cursor)) {
        monitor = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
    } else {
        // E.g. while a secure desktop is up; fall back to the primary monitor.
        DebugLogHr(L"GetCursorPos", HRESULT_FROM_WIN32(GetLastError()));
        monitor = MonitorFromPoint(POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
    }
    return GetMonitorInfoForHandle(monitor);
}

} // namespace wind
