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
    wind::DisableProcessPowerThrottling();
    wind::DisableThreadPowerThrottling();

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
        double accumulatedWaitMs = 0.0;
        while (running) {
            if (!app.HasPendingCanvasRender()) {
                accumulatedWaitMs = 0.0;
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
            // Cap each batch so continuous 4k-8k Hz input cannot starve rendering
            // once the swap chain is ready to present.
            constexpr int kMaxMessagesPerBatch = 32;
            int drained = 0;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    exitCode = static_cast<int>(msg.wParam);
                    running = false;
                    break;
                }
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                if (++drained >= kMaxMessagesPerBatch) {
                    drained = 0;
                    if (app.HasPendingCanvasRender()) {
                        if (app.HasLatencyTokenHeld()) {
                            break;
                        }
                        if (HANDLE waitable = app.GetFrameLatencyWaitableObject();
                            waitable != nullptr && WaitForSingleObject(waitable, 0) == WAIT_OBJECT_0) {
                            app.FlushPendingCanvasRender(true, true, accumulatedWaitMs, false);
                            accumulatedWaitMs = 0.0;
                        }
                    }
                }
            }
            if (!running || !app.HasPendingCanvasRender()) {
                continue;
            }

            if (app.HasLatencyTokenHeld()) {
                app.FlushPendingCanvasRender(true, true, accumulatedWaitMs, false);
                accumulatedWaitMs = 0.0;
            } else if (HANDLE waitable = app.GetFrameLatencyWaitableObject(); waitable != nullptr) {
                // Sized cleanly above one 60 Hz refresh (~16.7 ms) so 60-75 Hz displays
                // never spuriously time out between vblanks.
                constexpr DWORD kFrameLatencySafetyTimeoutMs = 34;
                const int64_t waitStartQpc = wind::NowQpc();
                const DWORD waitResult = MsgWaitForMultipleObjectsEx(
                    1, &waitable, kFrameLatencySafetyTimeoutMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
                accumulatedWaitMs += wind::QpcTicksToMs(wind::NowQpc() - waitStartQpc);
                if (waitResult == WAIT_OBJECT_0 + 1) {
                    // More high-polling-rate input arrived before VSync; drain it first.
                    continue;
                }
                if (waitResult == WAIT_OBJECT_0) {
                    app.FlushPendingCanvasRender(true, true, accumulatedWaitMs, false);
                } else {
                    app.FlushPendingCanvasRender(false, false, accumulatedWaitMs, waitResult == WAIT_TIMEOUT);
                }
                accumulatedWaitMs = 0.0;
            } else {
                app.FlushPendingCanvasRender(false, false, accumulatedWaitMs, false);
                accumulatedWaitMs = 0.0;
            }
        }

        app.Shutdown();
    }
    return exitCode;
}
