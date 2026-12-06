#pragma once

#include "AppConfig.h"

#include <windows.h>

#include <array>
#include <atomic>
#include <thread>

namespace wind {

// Global mouse-button shortcut (e.g. Mouse 4 = toggle freeze) on a dedicated
// worker thread that owns the WH_MOUSE_LL hook.
//
// A low-level mouse hook runs synchronously for EVERY mouse event in the
// system, on the thread that installed it. Installed on the UI thread, any
// frame-latency wait, VSync-blocked Present() or heavy ink replay would
// freeze the whole desktop cursor until the UI thread pumped messages again.
// Here the hook thread does nothing but match buttons and post `message` to
// `target`, so the cursor never waits on rendering.
//
// The thread exists only between Start() and Stop().
class MouseBindingHook final {
public:
    MouseBindingHook() = default;
    ~MouseBindingHook();

    MouseBindingHook(const MouseBindingHook&) = delete;
    MouseBindingHook& operator=(const MouseBindingHook&) = delete;

    // Starts watching for any of `bindings` (mouse-button bindings only; others
    // are ignored). A matching press is swallowed (so e.g. browser Back never
    // fires), its release too, and `message` is posted to `target`.
    // Returns false if no binding is a mouse button or the hook failed.
    bool Start(HINSTANCE hInstance, HWND target, UINT message, const std::array<InputBinding, 2>& bindings);

    // Unhooks and joins the worker thread (idempotent).
    void Stop();

    // While suspended (e.g. a modal tray menu is open) presses pass through.
    void SetSuspended(bool suspended) noexcept { suspended_.store(suspended, std::memory_order_release); }

    bool IsRunning() const noexcept { return running_.load(std::memory_order_acquire); }

private:
    static LRESULT CALLBACK HookProc(int nCode, WPARAM wParam, LPARAM lParam);
    void ThreadMain(HINSTANCE hInstance, HANDLE readyEvent);
    bool HandleButton(WPARAM message, const MSLLHOOKSTRUCT& info);

    static std::atomic<MouseBindingHook*> s_instance_;

    std::thread worker_;
    std::atomic<DWORD> threadId_{ 0 };
    std::atomic<bool> running_{ false };
    std::atomic<bool> hookInstalled_{ false };
    std::atomic<bool> suspended_{ false };

    // Written before the worker starts; read-only while it runs.
    HWND target_ = nullptr;
    UINT message_ = 0;
    std::array<InputBinding, 2> bindings_{};

    // Hook-thread-only state.
    MouseBindButton swallowedButton_ = MouseBindButton::None;
};

} // namespace wind
