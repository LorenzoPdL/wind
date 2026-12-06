#pragma once

#include <windows.h>

#include <atomic>
#include <thread>

namespace wind {

// Dedicated lightweight worker thread that owns the WH_MOUSE_LL hook used for
// "Always" scaled drawing sensitivity while frozen.
//
// Running the low-level mouse hook on its own high-priority message pump
// isolates OS hardware cursor motion from UI-thread D2D rendering, backdrop
// blurs, and DXGI Present() calls—so switching tools or opening popups can
// never stutter or lag the cursor.
//
// The thread exists only between Enable() and Disable(): zero threads and zero
// hooks remain alive while idle or at 1.00x sensitivity.
class MouseSpeedHook final {
public:
    MouseSpeedHook() = default;
    ~MouseSpeedHook();

    MouseSpeedHook(const MouseSpeedHook&) = delete;
    MouseSpeedHook& operator=(const MouseSpeedHook&) = delete;

    // Starts the hook thread if needed and enables scaling inside `bounds`.
    // Returns false only if SetWindowsHookExW fails.
    bool Enable(HINSTANCE hInstance, const RECT& bounds, float gain);

    // Updates bounds and gain lock-free while running.
    void UpdateParams(const RECT& bounds, float gain) noexcept;

    // Signals stylus activity so the next real hardware mouse packet passes
    // through unconsumed and wakes Windows out of CURSOR_SUPPRESSED immediately.
    void SetPenActive(bool penInRange) noexcept;
    void NotifyPenActivity() noexcept;

    // Unhooks and joins the worker thread cleanly (idempotent).
    void Disable();

    bool IsRunning() const noexcept { return running_.load(std::memory_order_acquire); }

private:
    static LRESULT CALLBACK HookProc(int nCode, WPARAM wParam, LPARAM lParam);
    void ThreadMain(HINSTANCE hInstance, HANDLE readyEvent);

    static std::atomic<MouseSpeedHook*> s_instance_;

    std::thread worker_;
    std::atomic<DWORD> threadId_{ 0 };
    std::atomic<bool> running_{ false };
    std::atomic<bool> hookInstalled_{ false };

    // Lock-free configuration updated by the UI thread, read by the hook thread.
    std::atomic<bool> active_{ false };
    std::atomic<float> gain_{ 1.0f };
    std::atomic<LONG> boundsLeft_{ 0 };
    std::atomic<LONG> boundsTop_{ 0 };
    std::atomic<LONG> boundsRight_{ 0 };
    std::atomic<LONG> boundsBottom_{ 0 };
    std::atomic<bool> penActive_{ false };
    std::atomic<bool> wakePending_{ false };

    // Hook-thread-only accumulator state (never touched by the UI thread).
    double fracX_ = 0.0;
    double fracY_ = 0.0;
    POINT lastSetPos_{};
    bool hasLastPos_ = false;
    ULONGLONG lastOwnCheckTick_ = 0;
    bool lastOwnWindow_ = false;
    ULONGLONG lastCursorInfoTick_ = 0;
    bool lastCursorHidden_ = false;
};

} // namespace wind
