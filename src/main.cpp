#include "core/AppController.h"
#include "core/ComUtil.h"

int WINAPI wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int)
{
    // Must precede any window creation or DPI query.
    const BOOL dpiAwarenessSet = SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (!dpiAwarenessSet) {
        // ERROR_ACCESS_DENIED means awareness was already set (e.g. by a manifest).
        wind::DebugLogHr(L"SetProcessDpiAwarenessContext(PMv2)", HRESULT_FROM_WIN32(GetLastError()));
    }

    HANDLE mutexHandle = CreateMutexW(nullptr, FALSE, L"Local\\WindFreezeDrawOverlay_SingleInstance");
    const DWORD mutexError = GetLastError();
    const wind::UniqueHandle singleInstanceMutex(mutexHandle);
    if (mutexError == ERROR_ALREADY_EXISTS) {
        return 0; // Another instance already owns the tray icon and hotkey.
    }
    if (!singleInstanceMutex) {
        wind::DebugLogHr(L"CreateMutexW(single instance)", HRESULT_FROM_WIN32(mutexError));
    }

    int exitCode = 0;
    {
        wind::AppController app;
        if (!app.Initialize(hInstance)) {
            app.Shutdown();
            MessageBoxW(nullptr, L"Wind Freeze Draw could not start (window or overlay initialization failed).",
                        L"Wind Freeze Draw", MB_OK | MB_ICONERROR);
            return 1;
        }

        // Event-driven loop:
        // - Idle or frozen without pending ink updates: sleeps in GetMessageW (~0% CPU).
        // - Active drawing (including 1000-4000 Hz mice): drains all queued input
        //   via PeekMessageW and presents at most once per VSync / frame-latency signal.
        MSG msg{};
        bool running = true;
        while (running) {
            if (!app.HasPendingCanvasRender()) {
                const BOOL result = GetMessageW(&msg, nullptr, 0, 0);
                if (result == 0) {
                    exitCode = static_cast<int>(msg.wParam);
                    break;
                }
                if (result == -1) {
                    wind::DebugLogHr(L"GetMessageW", HRESULT_FROM_WIN32(GetLastError()));
                    exitCode = 1;
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            // Drain all queued pointer/input messages before rendering this frame.
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    exitCode = static_cast<int>(msg.wParam);
                    running = false;
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (!running || !app.HasPendingCanvasRender()) {
                continue;
            }

            if (app.HasLatencyTokenHeld()) {
                app.FlushPendingCanvasRender(true);
            } else if (HANDLE waitable = app.GetFrameLatencyWaitableObject(); waitable != nullptr) {
                // The waitable normally signals within one refresh (measured:
                // zero timeouts at 240 Hz with a 1 kHz mouse). The timeout is only
                // a safety net. Without timeBeginPeriod, Windows rounds it up to
                // the ~15.6 ms scheduler tick, so a smaller value would not wake
                // any sooner.
                constexpr DWORD kFrameLatencySafetyTimeoutMs = 16;
                const DWORD waitResult = MsgWaitForMultipleObjectsEx(
                    1, &waitable, kFrameLatencySafetyTimeoutMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                if (waitResult == WAIT_OBJECT_0 + 1) {
                    // More high-polling-rate input arrived before VSync; drain it first.
                    continue;
                }
                app.FlushPendingCanvasRender(waitResult == WAIT_OBJECT_0);
            } else {
                app.FlushPendingCanvasRender(false);
            }
        }

        app.Shutdown();
    }
    return exitCode;
}
