#include "MouseBindingHook.h"

#include "ComUtil.h"

namespace wind {

namespace {

UINT QueryCurrentModifiers() noexcept
{
    UINT mods = 0;
    if ((GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0) {
        mods |= MOD_CONTROL;
    }
    if ((GetAsyncKeyState(VK_MENU) & 0x8000) != 0) {
        mods |= MOD_ALT;
    }
    if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0) {
        mods |= MOD_SHIFT;
    }
    return mods;
}

MouseBindButton ButtonFromMessage(WPARAM message, const MSLLHOOKSTRUCT& info) noexcept
{
    switch (message) {
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
        return MouseBindButton::Middle;
    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP: {
        const WORD xbutton = HIWORD(info.mouseData);
        if (xbutton == XBUTTON1) {
            return MouseBindButton::XButton1;
        }
        return xbutton == XBUTTON2 ? MouseBindButton::XButton2 : MouseBindButton::None;
    }
    default:
        // Right Click is never a global shortcut (AppConfig::Sanitize strips it).
        return MouseBindButton::None;
    }
}

} // namespace

std::atomic<MouseBindingHook*> MouseBindingHook::s_instance_{ nullptr };

MouseBindingHook::~MouseBindingHook()
{
    Stop();
}

bool MouseBindingHook::Start(HINSTANCE hInstance, HWND target, UINT message,
                             const std::array<InputBinding, 2>& bindings)
{
    Stop();

    bool anyMouse = false;
    for (const InputBinding& binding : bindings) {
        anyMouse = anyMouse || (binding.kind == BindingKind::MouseButton && !binding.IsEmpty());
    }
    if (!anyMouse || target == nullptr) {
        return false;
    }

    target_ = target;
    message_ = message;
    bindings_ = bindings;
    swallowedButton_ = MouseBindButton::None;
    suspended_.store(false, std::memory_order_release);

    UniqueHandle readyEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!readyEvent) {
        DebugLogHr(L"MouseBindingHook: CreateEventW", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }

    running_.store(true, std::memory_order_release);
    worker_ = std::thread(&MouseBindingHook::ThreadMain, this, hInstance, readyEvent.Get());
    // ThreadMain signals on every path, so this cannot hang; waiting without a
    // timeout also guarantees the event outlives the worker's SetEvent call.
    WaitForSingleObject(readyEvent.Get(), INFINITE);

    if (!hookInstalled_.load(std::memory_order_acquire)) {
        Stop();
        return false;
    }
    return true;
}

void MouseBindingHook::Stop()
{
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
}

void MouseBindingHook::ThreadMain(HINSTANCE hInstance, HANDLE readyEvent)
{
    // Every mouse event in the system waits on this thread: never let normal
    // priority work delay it.
    DisableThreadPowerThrottling();
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);

    // Create the message queue before publishing the id, so Stop()'s WM_QUIT
    // can never be lost.
    MSG msg{};
    PeekMessageW(&msg, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    threadId_.store(GetCurrentThreadId(), std::memory_order_release);
    s_instance_.store(this, std::memory_order_release);

    HHOOK hook = SetWindowsHookExW(WH_MOUSE_LL, &MouseBindingHook::HookProc, hInstance, 0);
    if (hook == nullptr) {
        DebugLogHr(L"MouseBindingHook: SetWindowsHookExW(WH_MOUSE_LL)", HRESULT_FROM_WIN32(GetLastError()));
        MouseBindingHook* expected = this;
        s_instance_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
        running_.store(false, std::memory_order_release);
        SetEvent(readyEvent);
        return;
    }
    hookInstalled_.store(true, std::memory_order_release);
    SetEvent(readyEvent);

    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    UnhookWindowsHookEx(hook);
    MouseBindingHook* expected = this;
    s_instance_.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    running_.store(false, std::memory_order_release);
}

LRESULT CALLBACK MouseBindingHook::HookProc(int nCode, WPARAM wParam, LPARAM lParam)
{
    MouseBindingHook* self = s_instance_.load(std::memory_order_acquire);
    if (nCode == HC_ACTION && self != nullptr && lParam != 0 && wParam != WM_MOUSEMOVE &&
        self->HandleButton(wParam, *reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam))) {
        return 1; // swallowed
    }
    return CallNextHookEx(nullptr, nCode, wParam, lParam);
}

bool MouseBindingHook::HandleButton(WPARAM message, const MSLLHOOKSTRUCT& info)
{
    if ((info.flags & LLMHF_INJECTED) != 0) {
        return false;
    }
    const MouseBindButton button = ButtonFromMessage(message, info);
    if (button == MouseBindButton::None) {
        return false;
    }

    const bool isUp = message == WM_MBUTTONUP || message == WM_XBUTTONUP;
    if (isUp) {
        if (button == swallowedButton_) {
            swallowedButton_ = MouseBindButton::None;
            return true; // eat the matching release so browser Back / Forward never fires
        }
        return false;
    }

    if (suspended_.load(std::memory_order_acquire)) {
        return false;
    }
    const UINT mods = QueryCurrentModifiers();
    for (const InputBinding& binding : bindings_) {
        if (binding.kind == BindingKind::MouseButton && !binding.IsEmpty() &&
            binding.code == static_cast<UINT>(button) && binding.modifiers == mods) {
            swallowedButton_ = button;
            PostMessageW(target_, message_, 0, 0);
            return true;
        }
    }
    return false;
}

} // namespace wind
