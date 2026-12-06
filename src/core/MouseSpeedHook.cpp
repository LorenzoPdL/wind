#include "MouseSpeedHook.h"

#include "ComUtil.h"

#include <algorithm>
#include <cmath>

namespace wind {

std::atomic<MouseSpeedHook*> MouseSpeedHook::s_instance_{ nullptr };

namespace {

// True when the window under the cursor belongs to this process (canvas,
// toolbox, wheel, settings). The hook thread owns no windows, so this never
// sends a message and cannot block.
bool IsOwnWindowAt(POINT pt) noexcept {
    static const DWORD ownPid = GetCurrentProcessId();
    const HWND under = WindowFromPoint(pt);
    if (under == nullptr) {
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(under, &pid);
    return pid == ownPid;
}

} // namespace

MouseSpeedHook::~MouseSpeedHook() {
    Disable();
}

void MouseSpeedHook::UpdateParams(const RECT& bounds, float gain) noexcept {
    boundsLeft_.store(bounds.left, std::memory_order_relaxed);
    boundsTop_.store(bounds.top, std::memory_order_relaxed);
    boundsRight_.store(bounds.right, std::memory_order_relaxed);
    boundsBottom_.store(bounds.bottom, std::memory_order_relaxed);
    gain_.store(gain, std::memory_order_release);
}

void MouseSpeedHook::SetPenActive(bool penInRange) noexcept {
    penActive_.store(penInRange, std::memory_order_release);
    wakePending_.store(true, std::memory_order_release);
}

void MouseSpeedHook::NotifyPenActivity() noexcept {
    wakePending_.store(true, std::memory_order_release);
}

bool MouseSpeedHook::Enable(HINSTANCE hInstance, const RECT& bounds, float gain) {
    UpdateParams(bounds, gain);
    active_.store(true, std::memory_order_release);

    if (worker_.joinable() && running_.load(std::memory_order_acquire)) {
        return hookInstalled_.load(std::memory_order_acquire);
    }
    if (worker_.joinable()) {
        worker_.join();
    }

    UniqueHandle readyEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!readyEvent) {
        DebugLogHr(L"MouseSpeedHook: CreateEventW", HRESULT_FROM_WIN32(GetLastError()));
        active_.store(false, std::memory_order_release);
        return false;
    }

    hookInstalled_.store(false, std::memory_order_release);
    threadId_.store(0, std::memory_order_release);
    running_.store(true, std::memory_order_release);

    worker_ = std::thread(&MouseSpeedHook::ThreadMain, this, hInstance, readyEvent.Get());
    // ThreadMain signals on every path. A timeout here was unsafe: the event
    // handle would close while the worker could still SetEvent() it, and the
    // follow-up Disable() could join a thread whose id (and so WM_QUIT) was
    // not published yet.
    WaitForSingleObject(readyEvent.Get(), INFINITE);

    if (!hookInstalled_.load(std::memory_order_acquire)) {
        Disable();
        return false;
    }
    return true;
}

void MouseSpeedHook::Disable() {
    active_.store(false, std::memory_order_release);
    const DWORD tid = threadId_.load(std::memory_order_acquire);
    if (tid != 0) {
        PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    if (worker_.joinable()) {
        worker_.join();
    }
    threadId_.store(0, std::memory_order_release);
    running_.store(false, std::memory_order_release);
    hookInstalled_.store(false, std::memory_order_release);
    penActive_.store(false, std::memory_order_release);
    wakePending_.store(false, std::memory_order_release);
}

void MouseSpeedHook::ThreadMain(HINSTANCE hInstance, HANDLE readyEvent) {
    // Keep cursor scaling responsive even when the UI/GPU thread is busy.
    DisableThreadPowerThrottling();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    // Force creation of this thread's message queue before signalling ready so
    // PostThreadMessageW(WM_QUIT) from Disable() is guaranteed to be delivered.
    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    fracX_ = 0.0;
    fracY_ = 0.0;
    lastSetPos_ = POINT{};
    hasLastPos_ = false;
    lastOwnCheckTick_ = 0;
    lastOwnWindow_ = false;
    lastCursorInfoTick_ = 0;
    lastCursorHidden_ = false;

    threadId_.store(GetCurrentThreadId(), std::memory_order_release);
    s_instance_.store(this, std::memory_order_release);

    HHOOK hook = SetWindowsHookExW(WH_MOUSE_LL, &MouseSpeedHook::HookProc, hInstance, 0);
    if (!hook) {
        DebugLogHr(L"MouseSpeedHook: SetWindowsHookExW (WH_MOUSE_LL)", HRESULT_FROM_WIN32(GetLastError()));
        MouseSpeedHook* expected = this;
        s_instance_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
        hookInstalled_.store(false, std::memory_order_release);
        running_.store(false, std::memory_order_release);
        if (readyEvent) {
            SetEvent(readyEvent);
        }
        return;
    }

    hookInstalled_.store(true, std::memory_order_release);
    if (readyEvent) {
        SetEvent(readyEvent);
    }

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    UnhookWindowsHookEx(hook);
    MouseSpeedHook* expected = this;
    s_instance_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    running_.store(false, std::memory_order_release);
}

LRESULT CALLBACK MouseSpeedHook::HookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    MouseSpeedHook* self = s_instance_.load(std::memory_order_acquire);
    if (nCode == HC_ACTION && wParam == WM_MOUSEMOVE && self &&
        self->active_.load(std::memory_order_acquire)) {
        const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
        constexpr DWORD kPenOrTouchMask = 0xFFFFFF00u;
        constexpr DWORD kPenOrTouchSig = 0xFF515700u;
        const bool injected = (ms->flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED)) != 0;
        const bool penOrTouch = (static_cast<DWORD>(ms->dwExtraInfo) & kPenOrTouchMask) == kPenOrTouchSig;
        if (penOrTouch && !injected) {
            self->hasLastPos_ = false;
            self->lastCursorInfoTick_ = 0;
        }
        if (!injected && !penOrTouch) {
            const ULONGLONG nowTick = GetTickCount64();
            // If Windows suppressed the mouse cursor after pen/touch use, pass
            // this hardware mouse packet through unconsumed so Win32k exits
            // CURSOR_SUPPRESSED immediately on the frozen monitor.
            const bool wake = self->wakePending_.exchange(false, std::memory_order_acq_rel);
            const bool penNow = self->penActive_.exchange(false, std::memory_order_acq_rel);
            if (wake || penNow || !self->hasLastPos_ || self->lastCursorHidden_ ||
                (nowTick - self->lastCursorInfoTick_) >= 50u) {
                CURSORINFO ci{};
                ci.cbSize = sizeof(ci);
                self->lastCursorHidden_ =
                    GetCursorInfo(&ci) != FALSE &&
                    ((ci.flags & CURSOR_SUPPRESSED) != 0 || (ci.flags & CURSOR_SHOWING) == 0);
                self->lastCursorInfoTick_ = nowTick;
            }
            if (self->lastCursorHidden_ || wake || penNow) {
                self->hasLastPos_ = false;
                return CallNextHookEx(nullptr, nCode, wParam, lParam);
            }

            POINT cur{};
            if (GetCursorPos(&cur)) {
                const RECT bounds{
                    self->boundsLeft_.load(std::memory_order_relaxed),
                    self->boundsTop_.load(std::memory_order_relaxed),
                    self->boundsRight_.load(std::memory_order_relaxed),
                    self->boundsBottom_.load(std::memory_order_relaxed),
                };
                if (!PtInRect(&bounds, cur)) {
                    self->hasLastPos_ = false;
                    self->lastOwnWindow_ = false;
                } else {
                    const bool needOwnCheck = !self->hasLastPos_ || !self->lastOwnWindow_ ||
                                              cur.x != self->lastSetPos_.x || cur.y != self->lastSetPos_.y ||
                                              (nowTick - self->lastOwnCheckTick_) >= 32u;
                    if (needOwnCheck) {
                        // Cache briefly so 1k-8k Hz packets avoid walking the desktop window tree every packet.
                        self->lastOwnWindow_ = IsOwnWindowAt(cur);
                        self->lastOwnCheckTick_ = nowTick;
                    }
                    if (!self->lastOwnWindow_) {
                        // Another app's window is on top (Snipping Tool, toast, Task Manager...):
                        // leave the hardware move untouched so its input isn't starved.
                        self->hasLastPos_ = false;
                    } else {
                        const LONG dx = ms->pt.x - cur.x;
                        const LONG dy = ms->pt.y - cur.y;
                        if (dx != 0 || dy != 0) {
                            if (!self->hasLastPos_ || cur.x != self->lastSetPos_.x ||
                                cur.y != self->lastSetPos_.y) {
                                self->fracX_ = 0.0;
                                self->fracY_ = 0.0;
                            }
                            const double gain = static_cast<double>(self->gain_.load(std::memory_order_acquire));
                            self->fracX_ += static_cast<double>(dx) * gain;
                            self->fracY_ += static_cast<double>(dy) * gain;
                            const LONG stepX = static_cast<LONG>(std::lround(self->fracX_));
                            const LONG stepY = static_cast<LONG>(std::lround(self->fracY_));
                            self->fracX_ -= static_cast<double>(stepX);
                            self->fracY_ -= static_cast<double>(stepY);

                            if (stepX == 0 && stepY == 0) {
                                self->lastSetPos_ = cur;
                                self->hasLastPos_ = true;
                                return 1;
                            }

                            POINT target{ cur.x + stepX, cur.y + stepY };
                            if (!PtInRect(&bounds, target) &&
                                MonitorFromPoint(target, MONITOR_DEFAULTTONULL) == nullptr) {
                                const LONG clampedX = std::clamp(target.x, bounds.left, bounds.right - 1);
                                const LONG clampedY = std::clamp(target.y, bounds.top, bounds.bottom - 1);
                                if (clampedX != target.x) {
                                    self->fracX_ = 0.0;
                                }
                                if (clampedY != target.y) {
                                    self->fracY_ = 0.0;
                                }
                                target.x = clampedX;
                                target.y = clampedY;
                            }

                            SetCursorPos(target.x, target.y);
                            self->lastSetPos_ = target;
                            self->hasLastPos_ = true;
                            return 1;
                        }
                    }
                }
            }
        }
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

} // namespace wind
