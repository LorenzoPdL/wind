#pragma once

// Shared COM / Win32 helpers. Every COM interface in the project is held in a
// ComPtr; every raw Win32 handle is held in one of the RAII wrappers below.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <wrl/client.h>
#include <d2d1.h>
#include <dxgi.h>

#include <cstdio>
#include <string>

namespace wind {

using Microsoft::WRL::ComPtr;

// ----------------------------------------------------------------------------
// Diagnostics (visible in a debugger or DebugView; no console in a GUI app).
// ----------------------------------------------------------------------------

inline void DebugLog(const wchar_t* msg)
{
    std::wstring line = L"[wind] ";
    line += (msg != nullptr) ? msg : L"(null)";
    line += L"\n";
    OutputDebugStringW(line.c_str());
}

inline void DebugLogHr(const wchar_t* context, HRESULT hr)
{
    wchar_t buffer[512]{};
    swprintf_s(buffer, sizeof(buffer) / sizeof(buffer[0]), L"[wind] %ls failed: HRESULT 0x%08X\n",
               (context != nullptr) ? context : L"(unknown)",
               static_cast<unsigned int>(hr));
    OutputDebugStringW(buffer);
}

// Overlay UI (toolbox, wheel, settings) is hidden from every screen capture
// (OBS, screenshots) unless AppConfig::showUiInCapture is on, so recordings
// normally show only the drawing. Safe to call again at any time.
inline void SetOverlayUiCapturable(HWND hwnd, bool capturable, const wchar_t* owner)
{
    if (hwnd == nullptr) {
        return;
    }
    if (!SetWindowDisplayAffinity(hwnd, capturable ? WDA_NONE : WDA_EXCLUDEFROMCAPTURE)) {
        std::wstring context = (owner != nullptr) ? owner : L"(unknown)";
        context += L": SetWindowDisplayAffinity";
        DebugLogHr(context.c_str(), HRESULT_FROM_WIN32(GetLastError()));
    }
}

// Remembers what was last applied to one window, so config updates only touch
// the affinity when the setting (or the window) actually changes.
class CaptureAffinity {
public:
    void Apply(HWND hwnd, bool capturable, const wchar_t* owner)
    {
        if (hwnd == nullptr || (hwnd == hwnd_ && capturable == capturable_)) {
            return;
        }
        SetOverlayUiCapturable(hwnd, capturable, owner);
        hwnd_ = hwnd;
        capturable_ = capturable;
    }

private:
    HWND hwnd_ = nullptr;
    bool capturable_ = false;
};

// True when the GPU device (or a render target bound to it) must be recreated.
inline bool IsDeviceLostHr(HRESULT hr)
{
    switch (hr) {
    case DXGI_ERROR_DEVICE_REMOVED:
    case DXGI_ERROR_DEVICE_RESET:
    case DXGI_ERROR_DEVICE_HUNG:
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
    case D2DERR_RECREATE_TARGET:
        return true;
    default:
        return false;
    }
}

// Opt out of Windows EcoQoS execution-speed throttling so waking from idle
// (hidden foreground window + GetMessageW sleep) does not schedule the UI or
// low-level input hook threads onto throttled cores or reduced quanta.
inline void DisableProcessPowerThrottling() noexcept
{
    PROCESS_POWER_THROTTLING_STATE state{};
    state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0;
    SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &state, sizeof(state));
}

inline void DisableThreadPowerThrottling() noexcept
{
    THREAD_POWER_THROTTLING_STATE state{};
    state.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    state.ControlMask = THREAD_POWER_THROTTLING_EXECUTION_SPEED;
    state.StateMask = 0;
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &state, sizeof(state));
}

inline int64_t NowQpc() noexcept
{
    LARGE_INTEGER li{};
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline double QpcTicksToMs(int64_t deltaTicks) noexcept
{
    static const double kMsPerTick = []() noexcept {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        return (freq.QuadPart > 0) ? (1000.0 / static_cast<double>(freq.QuadPart)) : 0.0;
    }();
    return static_cast<double>(deltaTicks) * kMsPerTick;
}

// ----------------------------------------------------------------------------
// Move-only RAII wrapper for Win32 handle types.
// Traits supply: Type, Invalid(), IsValid(Type), Close(Type).
// ----------------------------------------------------------------------------

template <typename Traits>
class UniqueWin32Resource {
public:
    using value_type = typename Traits::Type;

    UniqueWin32Resource() noexcept = default;
    explicit UniqueWin32Resource(value_type value) noexcept : value_(value) {}
    ~UniqueWin32Resource() { Reset(); }

    UniqueWin32Resource(const UniqueWin32Resource&) = delete;
    UniqueWin32Resource& operator=(const UniqueWin32Resource&) = delete;

    UniqueWin32Resource(UniqueWin32Resource&& other) noexcept : value_(other.Release()) {}

    UniqueWin32Resource& operator=(UniqueWin32Resource&& other) noexcept
    {
        if (this != &other) {
            Reset(other.Release());
        }
        return *this;
    }

    [[nodiscard]] value_type Get() const noexcept { return value_; }
    [[nodiscard]] bool IsValid() const noexcept { return Traits::IsValid(value_); }
    explicit operator bool() const noexcept { return IsValid(); }

    // Gives up ownership without closing.
    [[nodiscard]] value_type Release() noexcept
    {
        value_type released = value_;
        value_ = Traits::Invalid();
        return released;
    }

    // Closes the current value (if any) and takes ownership of `value`.
    void Reset(value_type value = Traits::Invalid()) noexcept
    {
        value_type previous = value_;
        value_ = value;
        if (Traits::IsValid(previous) && previous != value) {
            Traits::Close(previous);
        }
    }

private:
    value_type value_ = Traits::Invalid();
};

namespace detail {

struct HandleTraits {
    using Type = HANDLE;
    static constexpr Type Invalid() noexcept { return nullptr; }
    static bool IsValid(Type h) noexcept { return h != nullptr && h != INVALID_HANDLE_VALUE; }
    static void Close(Type h) noexcept { CloseHandle(h); }
};

struct HIconTraits {
    using Type = HICON;
    static constexpr Type Invalid() noexcept { return nullptr; }
    static bool IsValid(Type h) noexcept { return h != nullptr; }
    static void Close(Type h) noexcept { DestroyIcon(h); }
};

struct HMenuTraits {
    using Type = HMENU;
    static constexpr Type Invalid() noexcept { return nullptr; }
    static bool IsValid(Type h) noexcept { return h != nullptr; }
    static void Close(Type h) noexcept { DestroyMenu(h); }
};

struct HBitmapTraits {
    using Type = HBITMAP;
    static constexpr Type Invalid() noexcept { return nullptr; }
    static bool IsValid(Type h) noexcept { return h != nullptr; }
    static void Close(Type h) noexcept { DeleteObject(h); }
};

struct MemoryDcTraits {
    using Type = HDC;
    static constexpr Type Invalid() noexcept { return nullptr; }
    static bool IsValid(Type h) noexcept { return h != nullptr; }
    static void Close(Type h) noexcept { DeleteDC(h); }
};

} // namespace detail

using UniqueHandle = UniqueWin32Resource<detail::HandleTraits>;
using UniqueHIcon = UniqueWin32Resource<detail::HIconTraits>;
using UniqueHMenu = UniqueWin32Resource<detail::HMenuTraits>;
using UniqueHBitmap = UniqueWin32Resource<detail::HBitmapTraits>;
using UniqueMemoryDc = UniqueWin32Resource<detail::MemoryDcTraits>;

// ----------------------------------------------------------------------------
// GetDC / ReleaseDC pair. A null hwnd acquires the screen DC.
// ----------------------------------------------------------------------------

class ScopedWindowDc {
public:
    explicit ScopedWindowDc(HWND hwnd = nullptr) noexcept : hwnd_(hwnd), dc_(GetDC(hwnd)) {}
    ~ScopedWindowDc() { ReleaseCurrent(); }

    ScopedWindowDc(const ScopedWindowDc&) = delete;
    ScopedWindowDc& operator=(const ScopedWindowDc&) = delete;

    ScopedWindowDc(ScopedWindowDc&& other) noexcept : hwnd_(other.hwnd_), dc_(other.dc_)
    {
        other.hwnd_ = nullptr;
        other.dc_ = nullptr;
    }

    ScopedWindowDc& operator=(ScopedWindowDc&& other) noexcept
    {
        if (this != &other) {
            ReleaseCurrent();
            hwnd_ = other.hwnd_;
            dc_ = other.dc_;
            other.hwnd_ = nullptr;
            other.dc_ = nullptr;
        }
        return *this;
    }

    [[nodiscard]] HDC Get() const noexcept { return dc_; }
    [[nodiscard]] HWND GetHwnd() const noexcept { return hwnd_; }
    [[nodiscard]] bool IsValid() const noexcept { return dc_ != nullptr; }
    explicit operator bool() const noexcept { return IsValid(); }

private:
    void ReleaseCurrent() noexcept
    {
        if (dc_ != nullptr) {
            ReleaseDC(hwnd_, dc_);
            dc_ = nullptr;
        }
        hwnd_ = nullptr;
    }

    HWND hwnd_ = nullptr;
    HDC dc_ = nullptr;
};

} // namespace wind
