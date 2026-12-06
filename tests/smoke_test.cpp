// Fast end-to-end smoke test for wind_core: DPI awareness, monitor lookup,
// graphics device lifecycle, on-demand capture and the FreezeCanvas
// activate/present/deactivate lifecycle (including OBS-visibility guardrails).
//
// Exit code 0 on success; non-zero with diagnostics on stderr on failure.

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "core/AppConfig.h"
#include "core/MonitorUtil.h"
#include "core/MouseSpeedHook.h"
#include "drawing/DrawingTypes.h"
#include "drawing/StrokeEngine.h"
#include "graphics/FreezeCanvas.h"
#include "graphics/GraphicsDevice.h"
#include "graphics/ScreenCapture.h"
#include "ui/ConfigPanel.h"
#include "ui/CursorManager.h"
#include "ui/FloatingToolbox.h"
#include "ui/RadialMenu.h"

namespace {

int g_failures = 0;
int g_dismissCount = 0; // outlives the canvas callback

bool Check(bool condition, const char* expression, int line)
{
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL (line %d): %s\n", line, expression);
        std::fflush(stderr);
    }
    return condition;
}

// Records a failure but lets the test continue.
#define CHECK(cond) Check((cond), #cond, __LINE__)

// Records a failure and aborts the test (later steps depend on this one).
#define REQUIRE(cond)                    \
    do {                                 \
        if (!CHECK(cond)) {              \
            return false;                \
        }                                \
    } while (false)

void Section(const char* name)
{
    std::printf("[ RUN  ] %s\n", name);
    std::fflush(stdout);
}

std::string ToUtf8(const std::wstring& text)
{
    if (text.empty()) {
        return {};
    }
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                                         nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string result(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), result.data(), size,
                        nullptr, nullptr);
    return result;
}

const char* CaptureMethodName(wind::CaptureMethod method)
{
    switch (method) {
    case wind::CaptureMethod::DxgiDesktopDuplication:
        return "DxgiDesktopDuplication";
    case wind::CaptureMethod::GdiBitBltFallback:
        return "GdiBitBltFallback";
    case wind::CaptureMethod::None:
        return "None";
    }
    return "Unknown";
}

unsigned long long ToULL(uint64_t value)
{
    return static_cast<unsigned long long>(value);
}

// Simulates a mouse drag on the canvas window: down, moves along the path, up.
void MouseDrag(HWND hwnd, const std::vector<POINT>& path, WPARAM keys = 0)
{
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON | keys, MAKELPARAM(path.front().x, path.front().y));
    for (size_t i = 1; i < path.size(); ++i) {
        SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON | keys, MAKELPARAM(path[i].x, path[i].y));
    }
    SendMessageW(hwnd, WM_LBUTTONUP, keys, MAKELPARAM(path.back().x, path.back().y));
}

void MouseClick(HWND hwnd, int x, int y, WPARAM keys = 0)
{
    MouseDrag(hwnd, { POINT{ x, y } }, keys);
}

void PrintRect(const char* label, const RECT& rect)
{
    std::fprintf(stderr, "  %s = {%ld, %ld, %ld, %ld}\n", label, rect.left, rect.top, rect.right,
                 rect.bottom);
}

bool RectsEqual(const RECT& a, const RECT& b)
{
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

// Pumps pending Win32 messages without blocking, for roughly `totalMs`.
void PumpMessagesFor(DWORD totalMs)
{
    constexpr DWORD kSliceMs = 10;
    const ULONGLONG deadline = GetTickCount64() + totalMs;
    while (GetTickCount64() < deadline) {
        MSG msg{};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(kSliceMs);
    }
}

bool CheckAllGetters(const wind::GraphicsDevice& graphics)
{
    bool ok = true;
    ok &= CHECK(graphics.IsInitialized());
    ok &= CHECK(graphics.GetD3DDevice() != nullptr);
    ok &= CHECK(graphics.GetD3DContext() != nullptr);
    ok &= CHECK(graphics.GetDXGIDevice() != nullptr);
    ok &= CHECK(graphics.GetDXGIFactory() != nullptr);
    ok &= CHECK(graphics.GetD2DFactory() != nullptr);
    ok &= CHECK(graphics.GetD2DDevice() != nullptr);
    ok &= CHECK(graphics.GetD2DContext() != nullptr);
    ok &= CHECK(graphics.GetDCompDevice() != nullptr);
    ok &= CHECK(graphics.GetDCompDevice3() != nullptr);
    return ok;
}

bool IsDesktopInputAccessible()
{
    POINT pt{};
    if (GetCursorPos(&pt) != FALSE) {
        return true;
    }
    return GetLastError() != ERROR_ACCESS_DENIED;
}

wind::CapturedFrame CreateSyntheticFrame(wind::GraphicsDevice& graphics,
                                         const wind::MonitorInfo& monitor)
{
    wind::CapturedFrame frame;
    const UINT width = static_cast<UINT>(monitor.Width());
    const UINT height = static_cast<UINT>(monitor.Height());

    std::vector<uint32_t> pixels(static_cast<size_t>(width) * static_cast<size_t>(height),
                                 0xFF1E293Bu);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc = { 1, 0 };
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    const D3D11_SUBRESOURCE_DATA initData{ pixels.data(), width * 4u, 0 };
    wind::ComPtr<ID3D11Texture2D> texture;
    if (FAILED(graphics.GetD3DDevice()->CreateTexture2D(&desc, &initData, &texture))) {
        return frame;
    }
    wind::ComPtr<IDXGISurface> surface;
    if (FAILED(texture.As(&surface))) {
        return frame;
    }
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE), 96.0f, 96.0f);
    wind::ComPtr<ID2D1Bitmap1> bitmap;
    if (FAILED(graphics.GetD2DContext()->CreateBitmapFromDxgiSurface(surface.Get(), &props,
                                                                     &bitmap))) {
        return frame;
    }

    frame.texture = std::move(texture);
    frame.bitmap = std::move(bitmap);
    frame.width = width;
    frame.height = height;
    frame.dpiX = monitor.dpiX;
    frame.dpiY = monitor.dpiY;
    frame.method = wind::CaptureMethod::GdiBitBltFallback;
    return frame;
}

bool CaptureAndValidate(wind::GraphicsDevice& graphics, const wind::MonitorInfo& monitor,
                        wind::CapturedFrame& outFrame)
{
    outFrame = wind::ScreenCapture::CaptureMonitor(graphics, monitor);
    if (!outFrame.IsValid() && !IsDesktopInputAccessible()) {
        std::printf("         [SKIP] live desktop capture unavailable (workstation locked / "
                    "non-interactive desktop); using synthetic GPU frame for canvas tests\n");
        outFrame = CreateSyntheticFrame(graphics, monitor);
        REQUIRE(outFrame.IsValid());
        return true;
    }
    REQUIRE(outFrame.IsValid());
    if (!CHECK(outFrame.width == static_cast<UINT>(monitor.Width())) ||
        !CHECK(outFrame.height == static_cast<UINT>(monitor.Height()))) {
        std::fprintf(stderr, "  frame = %ux%u, monitor = %dx%d\n", outFrame.width, outFrame.height,
                     monitor.Width(), monitor.Height());
        return false;
    }
    CHECK(outFrame.method == wind::CaptureMethod::DxgiDesktopDuplication ||
          outFrame.method == wind::CaptureMethod::GdiBitBltFallback);
    std::printf("         captured %ux%u via %s\n", outFrame.width, outFrame.height,
                CaptureMethodName(outFrame.method));
    return true;
}

// Validates everything that must hold while the canvas is active.
bool CheckActiveState(const wind::FreezeCanvas& canvas, HWND hwnd, const wind::MonitorInfo& monitor)
{
    bool ok = true;
    ok &= CHECK(canvas.IsActive());
    ok &= CHECK(canvas.GetInkTarget() != nullptr);
    ok &= CHECK(canvas.GetFrameLatencyWaitableObject() != nullptr);
    ok &= CHECK(canvas.GetPresentCount() == 1);
    if (canvas.GetPresentCount() != 1) {
        std::fprintf(stderr, "  present count = %llu\n", ToULL(canvas.GetPresentCount()));
    }
    ok &= CHECK(IsWindowVisible(hwnd) != FALSE);
    ok &= CHECK(canvas.GetActiveMonitor().handle == monitor.handle);

    RECT windowRect{};
    ok &= CHECK(GetWindowRect(hwnd, &windowRect) != FALSE);
    if (!CHECK(RectsEqual(windowRect, monitor.bounds))) {
        PrintRect("window rect", windowRect);
        PrintRect("monitor bounds", monitor.bounds);
        ok = false;
    }
    return ok;
}

// Validates everything that must hold once the canvas is idle.
bool CheckIdleState(const wind::FreezeCanvas& canvas, HWND hwnd)
{
    bool ok = true;
    ok &= CHECK(!canvas.IsActive());
    ok &= CHECK(!IsWindowVisible(hwnd));
    ok &= CHECK(canvas.GetInkTarget() == nullptr);
    ok &= CHECK(canvas.GetFrameLatencyWaitableObject() == nullptr);
    ok &= CHECK(canvas.GetPresentCount() == 0);
    return ok;
}

bool TestDpiAwareness()
{
    Section("DPI awareness (per-monitor v2)");
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        // ERROR_ACCESS_DENIED means it was already set (e.g. via manifest);
        // the equality check below is the real gate.
        std::fprintf(stderr, "  SetProcessDpiAwarenessContext failed: GetLastError() = %lu\n",
                     GetLastError());
    }
    REQUIRE(AreDpiAwarenessContextsEqual(GetThreadDpiAwarenessContext(),
                                         DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2) != FALSE);
    return true;
}

bool TestMonitor(wind::MonitorInfo& monitor)
{
    Section("GetMonitorAtCursor");
    monitor = wind::GetMonitorAtCursor();
    REQUIRE(monitor.IsValid());
    REQUIRE(monitor.Width() > 0);
    REQUIRE(monitor.Height() > 0);
    CHECK(monitor.dpiX >= 96);
    CHECK(monitor.dpiY >= 96);
    std::printf("         monitor '%s' bounds {%ld, %ld, %ld, %ld} (%dx%d) dpi %ux%u\n",
                ToUtf8(monitor.deviceName).c_str(), monitor.bounds.left, monitor.bounds.top,
                monitor.bounds.right, monitor.bounds.bottom, monitor.Width(), monitor.Height(),
                monitor.dpiX, monitor.dpiY);
    return true;
}

bool TestGraphicsDevice(wind::GraphicsDevice& graphics)
{
    Section("GraphicsDevice::Initialize");
    REQUIRE(graphics.Initialize());
    REQUIRE(CheckAllGetters(graphics));

    Section("GraphicsDevice::RecoverFromDeviceLost");
    REQUIRE(graphics.RecoverFromDeviceLost());
    REQUIRE(CheckAllGetters(graphics));
    return true;
}

bool TestFreezeCanvas(wind::GraphicsDevice& graphics, wind::FreezeCanvas& canvas,
                      const wind::MonitorInfo& monitor)
{
    Section("ScreenCapture::CaptureMonitor");
    wind::CapturedFrame frame;
    REQUIRE(CaptureAndValidate(graphics, monitor, frame));

    Section("FreezeCanvas::Initialize");
    REQUIRE(canvas.Initialize(GetModuleHandleW(nullptr), &graphics, []() { ++g_dismissCount; }));
    const HWND hwnd = canvas.GetHwnd();
    REQUIRE(hwnd != nullptr);
    REQUIRE(IsWindow(hwnd) != FALSE);
    CHECK(!IsWindowVisible(hwnd));

    Section("FreezeCanvas window styles");
    const auto style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
    const auto exStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
    CHECK((style & WS_POPUP) != 0);
    CHECK((exStyle & WS_EX_TOPMOST) != 0);
    CHECK((exStyle & WS_EX_NOREDIRECTIONBITMAP) != 0);
    CHECK((exStyle & WS_EX_TOOLWINDOW) == 0);
    // Never foreground: a foreground borderless-fullscreen window makes
    // FreeSync/VRR panels drop to the canvas's idle present rate.
    CHECK((exStyle & WS_EX_NOACTIVATE) != 0);

    Section("FreezeCanvas keyboard window");
    const HWND keyboardHwnd = canvas.GetKeyboardHwnd();
    REQUIRE(keyboardHwnd != nullptr);
    CHECK(keyboardHwnd != hwnd);
    CHECK(!IsWindowVisible(keyboardHwnd));
    CHECK((static_cast<DWORD>(GetWindowLongPtrW(keyboardHwnd, GWL_EXSTYLE)) & WS_EX_TOOLWINDOW) != 0);

    Section("FreezeCanvas OBS visibility (display affinity)");
    DWORD affinity = 0xFFFFFFFFu;
    CHECK(GetWindowDisplayAffinity(hwnd, &affinity) != FALSE);
    if (!CHECK(affinity == WDA_NONE)) {
        std::fprintf(stderr, "  display affinity = 0x%08lX (window would be hidden from capture)\n",
                     affinity);
    }

    Section("FreezeCanvas idle state before activation");
    CHECK(!canvas.IsActive());
    CHECK(canvas.GetInkTarget() == nullptr);
    CHECK(canvas.GetFrameLatencyWaitableObject() == nullptr);

    Section("FreezeCanvas::Activate (cycle 1)");
    REQUIRE(canvas.Activate(monitor, std::move(frame)));
    REQUIRE(CheckActiveState(canvas, hwnd, monitor));

    Section("FreezeCanvas zero idle redraws (~250 ms message pump)");
    PumpMessagesFor(250);
    if (!CHECK(canvas.GetPresentCount() == 1)) {
        std::fprintf(stderr, "  present count after idle pump = %llu (expected 1)\n",
                     ToULL(canvas.GetPresentCount()));
    }
    CHECK(canvas.IsActive());

    Section("FreezeCanvas::PresentDirtyRect");
    CHECK(canvas.PresentDirtyRect(RECT{ 16, 16, 128, 128 }));
    if (!CHECK(canvas.GetPresentCount() == 2)) {
        std::fprintf(stderr, "  present count after dirty present = %llu (expected 2)\n",
                     ToULL(canvas.GetPresentCount()));
    }

    Section("FreezeCanvas hover wake-up present after idle stillness");
    {
        canvas.SetTool(wind::ToolType::Pen);
        Sleep(180);
        const uint64_t beforeWake = canvas.GetPresentCount();
        SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(180, 180));
        CHECK(canvas.GetPresentCount() == beforeWake + 1);
        // Immediate follow-up hover move must NOT trigger another wake present.
        SendMessageW(hwnd, WM_MOUSEMOVE, 0, MAKELPARAM(184, 182));
        CHECK(canvas.GetPresentCount() == beforeWake + 1);
    }

    Section("FreezeCanvas batched drawing + vector undo + clear");
    const uint64_t countBeforeDraw = canvas.GetPresentCount();
    canvas.SetTool(wind::ToolType::Pen);
    canvas.SetColorIndex(1);
    canvas.SetBrushSize(wind::BrushSize::Medium);

    // Simulate a burst of high-polling-rate mouse messages without presenting inside WndProc.
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(120, 120));
    for (int i = 1; i <= 20; ++i) {
        SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(120 + i * 8, 120 + i * 4));
    }
    CHECK(canvas.GetPresentCount() == countBeforeDraw); // Zero presents inside WM_MOUSEMOVE!
    CHECK(canvas.HasPendingRender());
    CHECK(canvas.FlushPendingRender(false));
    CHECK(canvas.GetPresentCount() == countBeforeDraw + 1);
    CHECK(!canvas.HasPendingRender());

    SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(280, 200));
    CHECK(canvas.GetStrokeCount() == 1);
    CHECK(canvas.GetToolState().canUndo);
    CHECK(canvas.GetToolState().canClear);
    CHECK(canvas.FlushPendingRender(false, false));
    CHECK(!canvas.HasLatencyTokenHeld());

    // Add a second stroke (Arrow) and verify Undo + ClearAll vector replay.
    canvas.SetTool(wind::ToolType::Arrow);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(300, 300));
    SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(420, 360));
    SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(420, 360));
    CHECK(canvas.FlushPendingRender(false));
    CHECK(canvas.GetStrokeCount() == 2);

    // Add a third stroke (Ellipse) with custom AppConfig (smoothing, fill, dash, rounded, double arrow).
    wind::AppConfig customCfg = wind::AppConfig::Default();
    customCfg.smoothingEnabled = true;
    customCfg.smoothingStrength = 0.75f;
    customCfg.shapeFilled = true;
    customCfg.shapeFillAlpha = 0.30f;
    customCfg.shapeDashed = true;
    customCfg.rectCornerRadiusDip = 12.0f;
    customCfg.arrowDoubleHeaded = true;
    customCfg.palette[1] = D2D1::ColorF(0.20f, 0.90f, 0.60f, 1.0f);
    customCfg.bottomGlowIntensity = 0.65f;
    canvas.SetConfig(customCfg);

    canvas.SetTool(wind::ToolType::Ellipse);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(440, 200));
    SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON | MK_SHIFT, MAKELPARAM(560, 310));
    SendMessageW(hwnd, WM_LBUTTONUP, MK_SHIFT, MAKELPARAM(560, 310));
    CHECK(canvas.FlushPendingRender(false));
    CHECK(canvas.GetStrokeCount() == 3);

    CHECK(!canvas.GetToolState().canRedo);
    CHECK(canvas.Undo());
    CHECK(canvas.GetStrokeCount() == 2);
    CHECK(canvas.GetToolState().canRedo);
    CHECK(canvas.Undo());
    CHECK(canvas.GetStrokeCount() == 1);
    CHECK(canvas.GetToolState().canUndo);
    CHECK(canvas.GetToolState().canRedo);

    // Redo restores undone strokes in LIFO order.
    CHECK(canvas.Redo());
    CHECK(canvas.GetStrokeCount() == 2);
    CHECK(canvas.GetToolState().canRedo);
    CHECK(canvas.Redo());
    CHECK(canvas.GetStrokeCount() == 3);
    CHECK(!canvas.GetToolState().canRedo);
    CHECK(!canvas.Redo()); // nothing left to redo

    // Undo once, then draw a new stroke: redo stack must clear.
    CHECK(canvas.Undo());
    CHECK(canvas.GetStrokeCount() == 2);
    CHECK(canvas.GetToolState().canRedo);
    canvas.SetTool(wind::ToolType::Pen);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(180, 180));
    SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(190, 190));
    CHECK(canvas.FlushPendingRender(false));
    CHECK(canvas.GetStrokeCount() == 3);
    CHECK(!canvas.GetToolState().canRedo);

    // Whole-stroke eraser: swiping across the (180,180)->(190,190) pen trace
    // removes the entire stroke, and Undo / Redo restore & re-erase it cleanly.
    customCfg.eraserWholeStroke = true;
    canvas.SetConfig(customCfg);
    canvas.SetTool(wind::ToolType::Eraser);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(175, 185));
    SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(195, 185));
    SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(195, 185));
    CHECK(canvas.FlushPendingRender(false));
    CHECK(canvas.GetStrokeCount() == 2);
    CHECK(canvas.GetToolState().canUndo);
    CHECK(canvas.Undo());
    CHECK(canvas.GetStrokeCount() == 3);
    CHECK(canvas.GetToolState().canRedo);
    CHECK(canvas.Redo());
    CHECK(canvas.GetStrokeCount() == 2);

    // Shortcuts reach the canvas through its hidden keyboard window ('C' = clear).
    SendMessageW(keyboardHwnd, WM_KEYDOWN, 'C', 0);
    CHECK(canvas.GetStrokeCount() == 0);
    CHECK(!canvas.GetToolState().canUndo);
    CHECK(!canvas.GetToolState().canRedo);
    CHECK(!canvas.GetToolState().canClear);

    // Restore default config (rememberCanvasState = true), then draw 2 strokes
    // and undo 1 so we can verify canvas memory survives close & reopen.
    canvas.SetConfig(wind::AppConfig::Default());
    canvas.SetTool(wind::ToolType::Pen);
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(100, 100));
    SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(140, 120));
    CHECK(canvas.FlushPendingRender(false));
    SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(200, 100));
    SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(240, 120));
    CHECK(canvas.FlushPendingRender(false));
    CHECK(canvas.GetStrokeCount() == 2);
    CHECK(canvas.Undo());
    CHECK(canvas.GetStrokeCount() == 1);
    CHECK(canvas.GetToolState().canUndo);
    CHECK(canvas.GetToolState().canRedo);

    // Alt+F4 on the keyboard window dismisses but must not destroy it.
    const int dismissalsBeforeClose = g_dismissCount;
    SendMessageW(keyboardHwnd, WM_CLOSE, 0, 0);
    constexpr int kExpectedDismissals = 1;
    CHECK(g_dismissCount == dismissalsBeforeClose + kExpectedDismissals);
    CHECK(IsWindow(keyboardHwnd) != FALSE);
    CHECK(canvas.GetKeyboardHwnd() == keyboardHwnd);

    Section("FreezeCanvas::Deactivate (cycle 1)");
    canvas.Deactivate();
    CHECK(CheckIdleState(canvas, hwnd));
    CHECK(canvas.GetHwnd() == hwnd); // window is reused, not destroyed
    CHECK(!canvas.PresentDirtyRect(RECT{ 16, 16, 128, 128 })); // no swap chain while idle

    // Re-binds a DirectComposition target to the same HWND. Activate() calls
    // ReleaseFullscreenResources() (which resets the present counter) and then
    // replays remembered strokes before presenting once (count must be 1).
    Section("ScreenCapture::CaptureMonitor (cycle 2)");
    wind::CapturedFrame frame2;
    REQUIRE(CaptureAndValidate(graphics, monitor, frame2));

    Section("FreezeCanvas::Activate (cycle 2, same HWND + canvas memory)");
    REQUIRE(canvas.Activate(monitor, std::move(frame2)));
    CHECK(canvas.GetHwnd() == hwnd);
    REQUIRE(CheckActiveState(canvas, hwnd, monitor));
    CHECK(canvas.GetStrokeCount() == 1);
    CHECK(canvas.GetToolState().canUndo);
    CHECK(canvas.GetToolState().canRedo);
    CHECK(canvas.GetToolState().canClear);
    CHECK(canvas.Redo());
    CHECK(canvas.GetStrokeCount() == 2);
    CHECK(!canvas.GetToolState().canRedo);
    CHECK(canvas.ClearAll());
    CHECK(canvas.GetStrokeCount() == 0);

    Section("FreezeCanvas Lasso: loop, click, Shift-toggle, Select All, Esc");
    {
        // Two strokes close together (A, B) and one far away (C).
        canvas.SetTool(wind::ToolType::Pen);
        MouseDrag(hwnd, { { 100, 100 }, { 150, 100 }, { 200, 100 } });
        MouseDrag(hwnd, { { 100, 160 }, { 150, 160 }, { 200, 160 } });
        MouseDrag(hwnd, { { 600, 500 }, { 650, 500 }, { 700, 500 } });
        CHECK(canvas.FlushPendingRender(false));
        CHECK(canvas.GetStrokeCount() == 3);

        canvas.SetTool(wind::ToolType::Lasso);
        CHECK(canvas.GetToolState().tool == wind::ToolType::Lasso);
        CHECK(canvas.GetToolState().selectedCount == 0);
        MouseDrag(hwnd, { { 80, 80 }, { 220, 80 }, { 220, 180 }, { 80, 180 }, { 80, 82 } });
        CHECK(canvas.FlushPendingRender(false));
        CHECK(canvas.HasSelection());
        CHECK(canvas.GetToolState().selectedCount == 2);

        // A plain click replaces the selection; Shift+click toggles membership.
        MouseClick(hwnd, 650, 500);
        CHECK(canvas.GetToolState().selectedCount == 1);
        MouseClick(hwnd, 150, 100, MK_SHIFT);
        CHECK(canvas.GetToolState().selectedCount == 2);
        MouseClick(hwnd, 150, 100, MK_SHIFT);
        CHECK(canvas.GetToolState().selectedCount == 1);
        MouseClick(hwnd, 400, 330); // empty canvas
        CHECK(!canvas.HasSelection());

        CHECK(canvas.SelectAllStrokes());
        CHECK(canvas.GetToolState().selectedCount == 3);

        // Esc clears the selection first; only a second Esc dismisses.
        const int dismissalsBeforeEsc = g_dismissCount;
        SendMessageW(keyboardHwnd, WM_KEYDOWN, VK_ESCAPE, 0);
        CHECK(!canvas.HasSelection());
        CHECK(g_dismissCount == dismissalsBeforeEsc);

        // Switching away from the Lasso drops the selection.
        CHECK(canvas.SelectAllStrokes());
        canvas.SetTool(wind::ToolType::Pen);
        CHECK(!canvas.HasSelection());
        canvas.SetTool(wind::ToolType::Lasso);
        canvas.FlushPendingRender(false);
        CHECK(!canvas.HasPendingRender());
    }

    Section("FreezeCanvas Lasso: move drag + Undo/Redo");
    {
        MouseClick(hwnd, 150, 100);
        CHECK(canvas.GetToolState().selectedCount == 1);
        MouseDrag(hwnd, { { 150, 100 }, { 160, 110 }, { 175, 125 }, { 190, 130 } });
        CHECK(canvas.FlushPendingRender(false));
        CHECK(canvas.GetStrokeCount() == 3);
        CHECK(canvas.GetToolState().selectedCount == 1); // moved group stays selected
        CHECK(canvas.GetToolState().canUndo);
        MouseClick(hwnd, 400, 330);
        MouseClick(hwnd, 150, 100); // A no longer lives there
        CHECK(!canvas.HasSelection());
        MouseClick(hwnd, 190, 130);
        CHECK(canvas.GetToolState().selectedCount == 1);

        CHECK(canvas.Undo());
        CHECK(!canvas.HasSelection()); // history steps drop the selection
        MouseClick(hwnd, 190, 130);
        CHECK(!canvas.HasSelection());
        MouseClick(hwnd, 150, 100);
        CHECK(canvas.GetToolState().selectedCount == 1);
        CHECK(canvas.Redo());
        MouseClick(hwnd, 190, 130);
        CHECK(canvas.GetToolState().selectedCount == 1);
        CHECK(canvas.Undo());
        CHECK(canvas.GetToolState().canRedo);
    }

    Section("FreezeCanvas Lasso: Duplicate + Undo/Redo");
    {
        MouseClick(hwnd, 150, 100);
        CHECK(canvas.GetToolState().selectedCount == 1);
        CHECK(canvas.DuplicateSelection());
        CHECK(canvas.GetStrokeCount() == 4);
        CHECK(canvas.GetToolState().selectedCount == 1); // the copy is selected
        CHECK(canvas.Undo());
        CHECK(canvas.GetStrokeCount() == 3);
        CHECK(canvas.Redo());
        CHECK(canvas.GetStrokeCount() == 4);
        CHECK(canvas.Undo());
        CHECK(canvas.GetStrokeCount() == 3);
    }

    Section("FreezeCanvas Lasso: Copy / Cut / Paste + Undo/Redo");
    {
        CHECK(!canvas.CopySelection()); // nothing selected
        MouseClick(hwnd, 650, 500);
        CHECK(canvas.CopySelection());
        CHECK(canvas.GetToolState().hasClipboard);
        CHECK(canvas.GetStrokeCount() == 3);
        CHECK(canvas.CutSelection());
        CHECK(canvas.GetStrokeCount() == 2);
        CHECK(!canvas.HasSelection());
        CHECK(canvas.Undo());
        CHECK(canvas.GetStrokeCount() == 3);

        canvas.SetTool(wind::ToolType::Pen);
        CHECK(canvas.PasteSelection(false));
        CHECK(canvas.GetToolState().tool == wind::ToolType::Lasso); // paste switches tools
        CHECK(canvas.GetStrokeCount() == 4);
        CHECK(canvas.GetToolState().selectedCount == 1);
        CHECK(canvas.PasteSelection(false));
        CHECK(canvas.GetStrokeCount() == 5);
        CHECK(canvas.Undo());
        CHECK(canvas.Undo());
        CHECK(canvas.GetStrokeCount() == 3);
        CHECK(canvas.Redo());
        CHECK(canvas.GetStrokeCount() == 4);
        CHECK(canvas.Undo());
        CHECK(canvas.GetStrokeCount() == 3);
    }

    Section("FreezeCanvas Lasso: Delete (button + Del key) + Undo/Redo");
    {
        CHECK(canvas.SelectAllStrokes());
        CHECK(canvas.DeleteSelection());
        CHECK(canvas.GetStrokeCount() == 0);
        CHECK(!canvas.HasSelection());
        CHECK(canvas.Undo());
        CHECK(canvas.GetStrokeCount() == 3);
        CHECK(canvas.Redo());
        CHECK(canvas.GetStrokeCount() == 0);
        CHECK(canvas.Undo());
        CHECK(canvas.GetStrokeCount() == 3);

        MouseClick(hwnd, 650, 500);
        SendMessageW(keyboardHwnd, WM_KEYDOWN, VK_DELETE, 0);
        CHECK(canvas.GetStrokeCount() == 2);
        CHECK(canvas.Undo());
        CHECK(canvas.GetStrokeCount() == 3);
    }

    Section("FreezeCanvas Lasso: idle after edits (zero continuous redraws)");
    {
        CHECK(canvas.SelectAllStrokes());
        canvas.FlushPendingRender(false);
        const uint64_t presentsBeforeIdle = canvas.GetPresentCount();
        PumpMessagesFor(150);
        CHECK(canvas.GetPresentCount() == presentsBeforeIdle);
        CHECK(canvas.ClearSelection());
        CHECK(!canvas.ClearSelection()); // second clear is a no-op
        CHECK(canvas.ClearAll());
        CHECK(canvas.GetStrokeCount() == 0);
        canvas.SetTool(wind::ToolType::Pen);
    }

    // Regression: a lasso move inside the bounds of the loop drawn so far
    // (the second half of every loop) queued no dirty rect, so the canvas froze
    // until the pointer left those bounds or the button was released.
    Section("FreezeCanvas Lasso: inward loop moves present every frame (no freeze)");
    {
        canvas.SetTool(wind::ToolType::Lasso);
        canvas.FlushPendingRender(false);
        const auto move = [hwnd](POINT p) { SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(p.x, p.y)); };
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(300, 300));
        for (const POINT p : { POINT{ 520, 300 }, POINT{ 520, 520 }, POINT{ 300, 520 } }) {
            move(p);
            canvas.FlushPendingRender(false);
        }
        int frozen = 0;
        for (const POINT p : { POINT{ 310, 505 }, POINT{ 330, 480 }, POINT{ 360, 450 }, POINT{ 400, 410 },
                               POINT{ 430, 380 }, POINT{ 470, 340 }, POINT{ 500, 320 } }) {
            move(p);
            const uint64_t before = canvas.GetPresentCount();
            const bool queued = canvas.HasPendingRender();
            CHECK(canvas.FlushPendingRender(false));
            frozen += (queued && canvas.GetPresentCount() == before + 1) ? 0 : 1;
        }
        CHECK(frozen == 0);
        move(POINT{ 500, 320 }); // a repeated sample changes nothing
        CHECK(!canvas.HasPendingRender());
        SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(500, 320));
        canvas.FlushPendingRender(false);
        const uint64_t presentsBeforeIdle = canvas.GetPresentCount();
        PumpMessagesFor(100);
        CHECK(canvas.GetPresentCount() == presentsBeforeIdle);
    }

    Section("FreezeCanvas Lasso: multi-stroke move drag presents every frame, idle when still");
    {
        canvas.SetTool(wind::ToolType::Pen);
        for (int i = 0; i < 6; ++i) {
            const int x = 200 + i * 40;
            MouseDrag(hwnd, { { x, 200 }, { x + 20, 260 }, { x + 35, 215 }, { x + 50, 280 } });
        }
        canvas.SetTool(wind::ToolType::Lasso);
        CHECK(canvas.SelectAllStrokes());
        canvas.FlushPendingRender(false);
        const size_t strokes = canvas.GetStrokeCount();
        CHECK(strokes == 6);

        const POINT start{ 320, 240 };
        SendMessageW(hwnd, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(start.x, start.y));
        int frozen = 0;
        POINT p = start;
        for (int k = 1; k <= 12; ++k) {
            p = POINT{ start.x + 20 * k, start.y + 9 * k };
            SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(p.x, p.y));
            const uint64_t before = canvas.GetPresentCount();
            const bool queued = canvas.HasPendingRender();
            CHECK(canvas.FlushPendingRender(false));
            frozen += (queued && canvas.GetPresentCount() == before + 1) ? 0 : 1;
        }
        CHECK(frozen == 0);
        SendMessageW(hwnd, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(p.x, p.y));
        CHECK(!canvas.HasPendingRender()); // holding still: zero redraws mid-drag
        SendMessageW(hwnd, WM_LBUTTONUP, 0, MAKELPARAM(p.x, p.y));
        CHECK(canvas.FlushPendingRender(false));
        CHECK(canvas.GetStrokeCount() == strokes);
        CHECK(canvas.GetToolState().selectedCount == strokes);
        const uint64_t presentsBeforeIdle = canvas.GetPresentCount();
        PumpMessagesFor(100);
        CHECK(canvas.GetPresentCount() == presentsBeforeIdle);
        CHECK(canvas.Undo());
        CHECK(canvas.ClearAll());
        canvas.SetTool(wind::ToolType::Pen);
    }

    // Direct StrokeEngine Windows Ink variable-width pressure test (Pen +
    // Highlighter + Replay + Undo/Redo + Whole-Stroke Erase).
    Section("StrokeEngine Windows Ink pressure rendering");
    {
        wind::StrokeEngine engine;
        engine.ResetSession(monitor.Width(), monitor.Height(), monitor.ScaleX());
        wind::AppConfig inkCfg = wind::AppConfig::Default();
        inkCfg.penPressureEnabled = true;
        engine.SetConfig(inkCfg);

        const D2D1_SIZE_U sz = D2D1::SizeU(static_cast<UINT>(monitor.Width()), static_cast<UINT>(monitor.Height()));
        const D2D1_PIXEL_FORMAT fmt =
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        wind::ComPtr<ID2D1BitmapRenderTarget> inkRt;
        REQUIRE(SUCCEEDED(graphics.GetD2DContext()->CreateCompatibleRenderTarget(
            nullptr, &sz, &fmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &inkRt)));

        engine.SetTool(wind::ToolType::Pen);
        engine.BeginStroke(D2D1::Point2F(100.0f, 100.0f), false, 0.15f);
        for (int i = 1; i <= 12; ++i) {
            const float p = std::clamp(0.15f + 0.07f * static_cast<float>(i), 0.0f, 1.0f);
            engine.AddStrokePoint(D2D1::Point2F(100.0f + i * 14.0f, 100.0f + i * 5.0f), false, p);
        }
        engine.EndStroke(D2D1::Point2F(280.0f, 165.0f), false, 0.25f);
        const wind::DirtyUpdate u1 = engine.FlushToInkTarget(graphics.GetD2DFactory(), inkRt.Get());
        CHECK(u1.needsRender);
        CHECK(engine.GetStrokeCount() == 1);

        engine.SetTool(wind::ToolType::Highlighter);
        engine.BeginStroke(D2D1::Point2F(100.0f, 220.0f), false, 0.35f);
        engine.AddStrokePoint(D2D1::Point2F(180.0f, 220.0f), false, 0.85f);
        engine.AddStrokePoint(D2D1::Point2F(260.0f, 225.0f), false, 0.50f);
        engine.EndStroke(D2D1::Point2F(300.0f, 225.0f), false, 0.30f);
        const wind::DirtyUpdate u2 = engine.FlushToInkTarget(graphics.GetD2DFactory(), inkRt.Get());
        CHECK(u2.needsRender);
        CHECK(engine.GetStrokeCount() == 2);

        // Undo + Redo replay variable-width strokes cleanly.
        CHECK(engine.Undo(graphics.GetD2DFactory(), inkRt.Get()));
        CHECK(engine.GetStrokeCount() == 1);
        CHECK(engine.Redo(graphics.GetD2DFactory(), inkRt.Get()));
        CHECK(engine.GetStrokeCount() == 2);

        // Whole-stroke eraser hits variable-width stroke cleanly.
        inkCfg.eraserWholeStroke = true;
        engine.SetConfig(inkCfg);
        engine.SetTool(wind::ToolType::Eraser);
        engine.BeginStroke(D2D1::Point2F(180.0f, 210.0f), false);
        engine.AddStrokePoint(D2D1::Point2F(180.0f, 235.0f), false);
        engine.EndStroke(D2D1::Point2F(180.0f, 235.0f), false);
        CHECK(engine.GetStrokeCount() == 1);
        engine.ClearDeviceResources();
    }


    // Alt cannot be injected through SendMessage (the canvas reads it with
    // GetKeyState), so Alt+drag cloning is exercised on the engine directly.
    Section("StrokeEngine Lasso: Alt+drag clone, Shift-constrained move, cancel");
    {
        wind::StrokeEngine engine;
        engine.ResetSession(monitor.Width(), monitor.Height(), monitor.ScaleX());
        engine.SetConfig(wind::AppConfig::Default());
        const D2D1_SIZE_U sz = D2D1::SizeU(static_cast<UINT>(monitor.Width()), static_cast<UINT>(monitor.Height()));
        const D2D1_PIXEL_FORMAT fmt =
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        wind::ComPtr<ID2D1BitmapRenderTarget> inkRt;
        REQUIRE(SUCCEEDED(graphics.GetD2DContext()->CreateCompatibleRenderTarget(
            nullptr, &sz, &fmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &inkRt)));
        ID2D1Factory1* factory = graphics.GetD2DFactory();

        engine.SetTool(wind::ToolType::Rectangle);
        engine.BeginStroke(D2D1::Point2F(100.0f, 100.0f), false);
        engine.AddStrokePoint(D2D1::Point2F(200.0f, 160.0f), false);
        engine.EndStroke(D2D1::Point2F(200.0f, 160.0f), false);
        engine.FlushToInkTarget(factory, inkRt.Get());
        CHECK(engine.GetStrokeCount() == 1);

        engine.SetTool(wind::ToolType::Lasso);
        CHECK(engine.SelectAll());
        CHECK(engine.IsPointInSelection(D2D1::Point2F(150.0f, 130.0f)));

        engine.BeginStroke(D2D1::Point2F(150.0f, 130.0f), false, -1.0f, /*altHeld=*/true);
        engine.AddStrokePoint(D2D1::Point2F(250.0f, 200.0f), false);
        CHECK(engine.IsDraggingSelection());
        CHECK(engine.FlushToInkTarget(factory, inkRt.Get()).needsRender);
        engine.AddStrokePoint(D2D1::Point2F(450.0f, 330.0f), false);
        engine.EndStroke(D2D1::Point2F(450.0f, 330.0f), false);
        engine.FlushToInkTarget(factory, inkRt.Get());
        CHECK(!engine.IsSelecting());
        CHECK(engine.GetStrokeCount() == 2);
        CHECK(engine.GetSelectedCount() == 1); // the clone
        CHECK(engine.IsPointInSelection(D2D1::Point2F(450.0f, 330.0f)));
        CHECK(!engine.IsPointInSelection(D2D1::Point2F(150.0f, 130.0f)));
        CHECK(engine.Undo(factory, inkRt.Get()));
        CHECK(engine.GetStrokeCount() == 1);
        CHECK(!engine.HasSelection());
        CHECK(engine.Redo(factory, inkRt.Get()));
        CHECK(engine.GetStrokeCount() == 2);

        // Shift locks a mostly-horizontal move to the horizontal axis.
        CHECK(!engine.HasSelection());
        engine.BeginStroke(D2D1::Point2F(150.0f, 100.0f), false);
        engine.EndStroke(D2D1::Point2F(150.0f, 100.0f), false);
        CHECK(engine.GetSelectedCount() == 1);
        engine.BeginStroke(D2D1::Point2F(150.0f, 130.0f), true);
        engine.AddStrokePoint(D2D1::Point2F(260.0f, 150.0f), true);
        engine.EndStroke(D2D1::Point2F(300.0f, 150.0f), true);
        engine.FlushToInkTarget(factory, inkRt.Get());
        CHECK(engine.GetStrokeCount() == 2);
        CHECK(engine.IsPointInSelection(D2D1::Point2F(300.0f, 130.0f)));
        CHECK(!engine.IsPointInSelection(D2D1::Point2F(300.0f, 190.0f))); // no vertical drift
        CHECK(engine.Undo(factory, inkRt.Get()));
        CHECK(engine.GetState().canRedo);

        // A cancelled drag restores the group in place and pushes no history.
        CHECK(engine.SelectAll());
        const bool canRedoBefore = engine.GetState().canRedo;
        engine.BeginStroke(D2D1::Point2F(150.0f, 130.0f), false);
        engine.AddStrokePoint(D2D1::Point2F(600.0f, 600.0f), false);
        engine.FlushToInkTarget(factory, inkRt.Get());
        engine.CancelActiveStroke();
        engine.FlushToInkTarget(factory, inkRt.Get());
        CHECK(!engine.IsSelecting());
        CHECK(engine.GetStrokeCount() == 2);
        CHECK(engine.GetState().canRedo == canRedoBefore);
        CHECK(engine.IsPointInSelection(D2D1::Point2F(150.0f, 130.0f)));

        // Arrow keys nudge in pixels; one MoveStrokes action each.
        CHECK(engine.NudgeSelection(10.0f, 0.0f));
        CHECK(engine.Undo(factory, inkRt.Get()));
        CHECK(engine.GetStrokeCount() == 2);
        engine.ClearDeviceResources();
    }

    Section("StrokeEngine Lasso: live loop tip + clone drag present every move, idle when still");
    {
        wind::StrokeEngine engine;
        engine.ResetSession(monitor.Width(), monitor.Height(), monitor.ScaleX());
        wind::AppConfig cfg = wind::AppConfig::Default();
        cfg.penPressureEnabled = true;
        engine.SetConfig(cfg);
        const D2D1_SIZE_U sz = D2D1::SizeU(static_cast<UINT>(monitor.Width()), static_cast<UINT>(monitor.Height()));
        const D2D1_PIXEL_FORMAT fmt =
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        wind::ComPtr<ID2D1BitmapRenderTarget> inkRt;
        REQUIRE(SUCCEEDED(graphics.GetD2DContext()->CreateCompatibleRenderTarget(
            nullptr, &sz, &fmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &inkRt)));
        ID2D1Factory1* factory = graphics.GetD2DFactory();
        const auto flush = [&] { return engine.FlushToInkTarget(factory, inkRt.Get()); };
        const auto contains = [](const RECT& r, D2D1_POINT_2F p) {
            return static_cast<float>(r.left) <= p.x && p.x < static_cast<float>(r.right) &&
                   static_cast<float>(r.top) <= p.y && p.y < static_cast<float>(r.bottom);
        };

        engine.SetTool(wind::ToolType::Pen);
        for (int i = 0; i < 5; ++i) {
            const float x = 250.0f + 40.0f * static_cast<float>(i);
            engine.BeginStroke(D2D1::Point2F(x, 300.0f), false, 0.3f);
            engine.AddStrokePoint(D2D1::Point2F(x + 15.0f, 340.0f), false, 0.8f);
            engine.AddStrokePoint(D2D1::Point2F(x + 5.0f, 380.0f), false, 0.5f);
            engine.EndStroke(D2D1::Point2F(x + 20.0f, 420.0f), false, 0.4f);
        }
        engine.SetTool(wind::ToolType::Lasso);
        flush();

        engine.BeginStroke(D2D1::Point2F(200.0f, 250.0f), false);
        for (const D2D1_POINT_2F p : { D2D1::Point2F(560.0f, 250.0f), D2D1::Point2F(560.0f, 480.0f),
                                       D2D1::Point2F(200.0f, 480.0f) }) {
            engine.AddStrokePoint(p, false);
            flush();
        }
        // Inward moves, including sub-pixel ones: the loop tip must follow each.
        for (const D2D1_POINT_2F p : { D2D1::Point2F(215.0f, 465.0f), D2D1::Point2F(260.0f, 420.0f),
                                       D2D1::Point2F(260.5f, 420.25f), D2D1::Point2F(330.0f, 360.0f),
                                       D2D1::Point2F(330.4f, 360.0f), D2D1::Point2F(450.0f, 290.0f) }) {
            CHECK(!engine.HasPendingUpdate());
            engine.AddStrokePoint(p, false);
            CHECK(engine.HasPendingUpdate());
            const wind::DirtyUpdate u = flush();
            CHECK(u.needsRender && !u.fullRedraw);
            CHECK(contains(u.dirtyRect, p));
        }
        engine.AddStrokePoint(D2D1::Point2F(450.0f, 290.0f), false);
        CHECK(!engine.HasPendingUpdate());
        engine.EndStroke(D2D1::Point2F(450.0f, 290.0f), false);
        flush();
        CHECK(engine.HasSelection()); // the loop crosses the rightmost strokes

        // Alt+drag clone of the whole group, one frame per move.
        engine.SelectAll();
        CHECK(engine.GetSelectedCount() == 5);
        flush();
        const D2D1_POINT_2F start = D2D1::Point2F(330.0f, 360.0f);
        CHECK(engine.IsPointInSelection(start));
        engine.BeginStroke(start, false, -1.0f, /*altHeld=*/true);
        int frozen = 0;
        D2D1_POINT_2F p = start;
        for (int k = 1; k <= 15; ++k) {
            p = D2D1::Point2F(start.x + 17.0f * static_cast<float>(k), start.y + 6.0f * static_cast<float>(k));
            engine.AddStrokePoint(p, false);
            frozen += engine.HasPendingUpdate() ? 0 : 1;
            CHECK(flush().needsRender);
        }
        CHECK(frozen == 0);
        engine.AddStrokePoint(p, false);
        CHECK(!engine.HasPendingUpdate());
        engine.AddStrokePoint(D2D1::Point2F(p.x + 0.2f, p.y + 0.2f), false); // same whole-pixel offset
        CHECK(!engine.HasPendingUpdate());
        engine.EndStroke(p, false);
        flush();
        CHECK(engine.GetStrokeCount() == 10);
        CHECK(engine.GetSelectedCount() == 5);
        CHECK(!engine.HasPendingUpdate());

        // A clone dropped back where it started adds nothing, and its overlay
        // copy must be erased even though the selection box did not move.
        const D2D1_POINT_2F back = p;
        engine.BeginStroke(back, false, -1.0f, /*altHeld=*/true);
        engine.AddStrokePoint(D2D1::Point2F(back.x + 80.0f, back.y + 40.0f), false);
        flush();
        engine.AddStrokePoint(back, false);
        flush();
        engine.EndStroke(back, false);
        CHECK(engine.HasPendingUpdate());
        CHECK(flush().needsRender);
        CHECK(engine.GetStrokeCount() == 10);
        engine.ClearDeviceResources();
    }

    Section("StrokeEngine smoothed freehand: provisional tip advances every move");
    {
        constexpr UINT kW = 800;
        constexpr UINT kH = 600;
        constexpr float kDpi = 1.5f;
        wind::StrokeEngine engine;
        engine.ResetSession(kW, kH, kDpi);
        wind::AppConfig cfg = wind::AppConfig::Default();
        cfg.smoothingEnabled = true;
        cfg.smoothingStrength = 0.50f;
        cfg.stylusSmoothingEnabled = true;
        cfg.stylusSmoothingStrength = 0.50f;
        cfg.penPressureEnabled = true;
        engine.SetConfig(cfg);

        const D2D1_SIZE_U sz = D2D1::SizeU(kW, kH);
        const D2D1_PIXEL_FORMAT fmt =
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        wind::ComPtr<ID2D1BitmapRenderTarget> inkRt;
        REQUIRE(SUCCEEDED(graphics.GetD2DContext()->CreateCompatibleRenderTarget(
            nullptr, &sz, &fmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &inkRt)));
        ID2D1Factory1* factory = graphics.GetD2DFactory();
        const auto flush = [&] { return engine.FlushToInkTarget(factory, inkRt.Get()); };
        const auto contains = [](const RECT& r, float x, float y) {
            return static_cast<float>(r.left) <= x && x < static_cast<float>(r.right) &&
                   static_cast<float>(r.top) <= y && y < static_cast<float>(r.bottom);
        };

        // 1. Mouse Pen with 1 px moves below the ~4.28 px spacing threshold:
        //    every distinct move must queue a dirty-rect render while keeping
        //    recorded points filtered at the original spacing.
        engine.SetTool(wind::ToolType::Pen);
        engine.BeginStroke(D2D1::Point2F(100.0f, 100.0f), false);
        CHECK(flush().needsRender);
        int mouseFrozen = 0;
        for (int i = 1; i <= 24; ++i) {
            const float x = 100.0f + static_cast<float>(i);
            const float y = 100.0f + 0.5f * static_cast<float>(i);
            engine.AddStrokePoint(D2D1::Point2F(x, y), false);
            mouseFrozen += engine.HasPendingUpdate() ? 0 : 1;
            const wind::DirtyUpdate u = flush();
            CHECK(u.needsRender && !u.fullRedraw);
        }
        CHECK(mouseFrozen == 0);
        // Repeating the exact same sample must remain idle (0 redundant presents).
        engine.AddStrokePoint(D2D1::Point2F(124.0f, 112.0f), false);
        CHECK(!engine.HasPendingUpdate());
        // Sub-threshold micro-drifts must accumulate against the last dirtied
        // tip rather than silently drifting without dirtying.
        int microUpdates = 0;
        for (int i = 1; i <= 15; ++i) {
            engine.AddStrokePoint(D2D1::Point2F(124.0f + 0.04f * static_cast<float>(i), 112.0f), false);
            if (engine.HasPendingUpdate()) {
                ++microUpdates;
                CHECK(flush().needsRender);
            }
        }
        CHECK(microUpdates > 0);
        engine.EndStroke(D2D1::Point2F(124.6f, 112.0f), false);
        CHECK(flush().needsRender);
        REQUIRE(engine.GetCompletedStrokes().size() == 1);
        // 24 px travel along (1, 0.5) is ~26.8 px; at 4.275 px spacing the
        // spacing filter keeps far fewer than 25 raw points.
        CHECK(engine.GetCompletedStrokes()[0].points.size() < 12);

        // 2. Stylus Pen with stylus smoothing + 0.4 px sub-pixel moves + pressure.
        engine.BeginStroke(D2D1::Point2F(200.0f, 200.0f), false, 0.4f, false, /*isStylus=*/true);
        CHECK(flush().needsRender);
        int stylusFrozen = 0;
        for (int i = 1; i <= 20; ++i) {
            const float x = 200.0f + 0.4f * static_cast<float>(i);
            const float y = 200.0f + 0.2f * static_cast<float>(i);
            engine.AddStrokePoint(D2D1::Point2F(x, y), false, 0.4f + 0.02f * static_cast<float>(i));
            stylusFrozen += engine.HasPendingUpdate() ? 0 : 1;
            const wind::DirtyUpdate u = flush();
            CHECK(u.needsRender && !u.fullRedraw);
        }
        CHECK(stylusFrozen == 0);
        engine.EndStroke(D2D1::Point2F(208.0f, 204.0f), false, 0.8f);
        CHECK(flush().needsRender);

        // 3. Smoothed Highlighter with 1 px moves + reversal: every move must
        //    update locally without dirtying the entire stroke.
        engine.SetTool(wind::ToolType::Highlighter);
        engine.BeginStroke(D2D1::Point2F(100.0f, 320.0f), false);
        CHECK(flush().needsRender);
        for (int i = 1; i <= 20; ++i) {
            engine.AddStrokePoint(D2D1::Point2F(100.0f + 15.0f * static_cast<float>(i), 320.0f), false);
            CHECK(flush().needsRender);
        }
        int hlFrozen = 0;
        for (int i = 1; i <= 12; ++i) {
            const float x = 400.0f + static_cast<float>(i);
            engine.AddStrokePoint(D2D1::Point2F(x, 320.0f), false);
            hlFrozen += engine.HasPendingUpdate() ? 0 : 1;
            const wind::DirtyUpdate u = flush();
            CHECK(u.needsRender && !u.fullRedraw);
            CHECK(contains(u.dirtyRect, x - 2.0f, 320.0f));
            // Must stay local near x ~ 400 rather than invalidating x = 100.
            CHECK(u.dirtyRect.left > 250);
        }
        // Reversal back past the last recorded point also updates locally.
        engine.AddStrokePoint(D2D1::Point2F(396.0f, 320.0f), false);
        CHECK(engine.HasPendingUpdate());
        CHECK(flush().needsRender);
        CHECK(hlFrozen == 0);
        engine.EndStroke(D2D1::Point2F(396.0f, 320.0f), false);
        CHECK(flush().needsRender);

        // 4. Pixel Eraser with smoothing enabled still uses 1 px raw spacing.
        engine.SetTool(wind::ToolType::Eraser);
        engine.BeginStroke(D2D1::Point2F(100.0f, 100.0f), false);
        flush();
        for (int i = 1; i <= 5; ++i) {
            engine.AddStrokePoint(D2D1::Point2F(100.0f + 1.5f * static_cast<float>(i), 100.0f), false);
            CHECK(engine.HasPendingUpdate());
            CHECK(flush().needsRender);
        }
        engine.EndStroke(D2D1::Point2F(107.5f, 100.0f), false);
        flush();
        engine.ClearDeviceResources();
    }

    Section("StrokeEngine Lasso: per-stroke aura, live pre-select aura, and dashed box");
    {
        constexpr UINT kW = 400;
        constexpr UINT kH = 300;
        wind::StrokeEngine engine;
        engine.ResetSession(kW, kH, 1.0f);
        wind::AppConfig cfg = wind::AppConfig::Default();
        cfg.penPressureEnabled = false;
        cfg.palette[0] = D2D1::ColorF(1.0f, 0.0f, 0.0f, 1.0f); // pure red so blue channel isolates aura/box
        cfg.penSizesDip[1] = 4.0f;
        engine.SetConfig(cfg);
        engine.SetColorIndex(0);
        engine.SetBrushSize(wind::BrushSize::Medium);

        const D2D1_SIZE_U sz = D2D1::SizeU(kW, kH);
        const D2D1_PIXEL_FORMAT fmt =
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        wind::ComPtr<ID2D1BitmapRenderTarget> inkRt;
        wind::ComPtr<ID2D1BitmapRenderTarget> frameRt;
        REQUIRE(SUCCEEDED(graphics.GetD2DContext()->CreateCompatibleRenderTarget(
            nullptr, &sz, &fmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &inkRt)));
        REQUIRE(SUCCEEDED(graphics.GetD2DContext()->CreateCompatibleRenderTarget(
            nullptr, &sz, &fmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &frameRt)));
        wind::ComPtr<ID2D1DeviceContext> frameCtx;
        REQUIRE(SUCCEEDED(frameRt->QueryInterface(IID_PPV_ARGS(&frameCtx))));
        const D2D1_BITMAP_PROPERTIES1 readProps =
            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, fmt);
        wind::ComPtr<ID2D1Bitmap1> staging;
        REQUIRE(SUCCEEDED(frameCtx->CreateBitmap(sz, nullptr, 0, readProps, &staging)));
        ID2D1Factory1* factory = graphics.GetD2DFactory();

        std::vector<uint8_t> pixels(static_cast<size_t>(kW) * kH * 4);
        const auto renderAndRead = [&]() -> bool {
            engine.FlushToInkTarget(factory, inkRt.Get());
            wind::ComPtr<ID2D1Bitmap> inkBmp;
            inkRt->GetBitmap(&inkBmp);
            if (!inkBmp) {
                return false;
            }
            const D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH));
            frameCtx->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
            frameCtx->SetTransform(D2D1::Matrix3x2F::Identity());
            frameCtx->BeginDraw();
            frameCtx->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
            frameCtx->DrawBitmap(inkBmp.Get(), &full, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr);
            engine.RenderLiveOverlay(factory, frameCtx.Get());
            if (FAILED(frameCtx->EndDraw())) {
                return false;
            }
            wind::ComPtr<ID2D1Bitmap> frameBmp;
            frameRt->GetBitmap(&frameBmp);
            if (!frameBmp || FAILED(staging->CopyFromBitmap(nullptr, frameBmp.Get(), nullptr))) {
                return false;
            }
            D2D1_MAPPED_RECT mapped{};
            if (FAILED(staging->Map(D2D1_MAP_OPTIONS_READ, &mapped))) {
                return false;
            }
            for (UINT y = 0; y < kH; ++y) {
                std::memcpy(pixels.data() + static_cast<size_t>(y) * kW * 4,
                            mapped.bits + static_cast<size_t>(y) * mapped.pitch, static_cast<size_t>(kW) * 4);
            }
            staging->Unmap();
            return true;
        };
        const auto blueAt = [&](UINT x, UINT y) -> int {
            return pixels[(static_cast<size_t>(y) * kW + x) * 4 + 0];
        };

        // Two separated horizontal red strokes (A at y=100, B at y=220).
        engine.SetTool(wind::ToolType::Pen);
        engine.BeginStroke(D2D1::Point2F(80.0f, 100.0f), false);
        engine.EndStroke(D2D1::Point2F(300.0f, 100.0f), false);
        engine.BeginStroke(D2D1::Point2F(80.0f, 220.0f), false);
        engine.EndStroke(D2D1::Point2F(300.0f, 220.0f), false);
        engine.SetTool(wind::ToolType::Lasso);

        // Live pre-select alpha outline while sweeping around A (before releasing LMB).
        engine.BeginStroke(D2D1::Point2F(60.0f, 65.0f), false);
        engine.AddStrokePoint(D2D1::Point2F(320.0f, 65.0f), false);
        engine.AddStrokePoint(D2D1::Point2F(320.0f, 135.0f), false);
        engine.AddStrokePoint(D2D1::Point2F(60.0f, 135.0f), false);
        REQUIRE(renderAndRead());
        CHECK(blueAt(190, 104) > 50); // crisp live pre-select outline hugs A
        CHECK(blueAt(190, 110) < 35); // tight outline (not a wide blurry glow; only lasso fill)
        CHECK(blueAt(190, 224) == 0); // B is untouched
        // Cancelling the lasso erases the live pre-select outline cleanly.
        engine.CancelActiveStroke();
        REQUIRE(renderAndRead());
        CHECK(blueAt(190, 104) == 0);

        // Selected per-stroke alpha outline + dashed selection box around A and B.
        CHECK(engine.SelectAll());
        REQUIRE(renderAndRead());
        CHECK(blueAt(190, 104) > 90); // crisp outline beside A
        CHECK(blueAt(190, 224) > 90); // crisp outline beside B
        CHECK(blueAt(190, 110) < 20); // crisp cutoff outside the outline band (no wide glow)
        CHECK(blueAt(190, 160) < 30); // empty interior between A and B has only faint box tint
        CHECK(blueAt(190, 100) < 30); // stroke interior is knocked out (pure red + faint box tint)

        // Left border of the selection box (between A and B, away from both
        // stroke auras and corner brackets) must hug the aura outline with zero
        // extra padding (80 - 2 half-width - 3.5 outline - 0.75 half-border = 73.75)
        // and alternate bright dashes and clear gaps.
        UINT borderX = 0;
        int bestBlue = 0;
        for (UINT x = 66; x <= 78; ++x) {
            int colMax = 0;
            for (UINT y = 125; y <= 195; ++y) {
                colMax = std::max(colMax, blueAt(x, y));
            }
            if (colMax > bestBlue) {
                bestBlue = colMax;
                borderX = x;
            }
        }
        CHECK(bestBlue > 120);
        CHECK(borderX == 73 || borderX == 74); // flush against the 3.5 px aura outline (no extra pad)
        CHECK(!engine.IsPointInSelection(D2D1::Point2F(71.0f, 160.0f))); // outside the tight box
        CHECK(engine.IsPointInSelection(D2D1::Point2F(75.0f, 160.0f)));  // inside the tight box
        int dashPx = 0;
        int gapPx = 0;
        for (UINT y = 125; y <= 195; ++y) {
            const int b = blueAt(borderX, y);
            if (b > 120) {
                ++dashPx;
            } else if (b < 20) {
                ++gapPx;
            }
        }
        CHECK(dashPx > 15);
        CHECK(gapPx > 15);
        engine.ClearDeviceResources();
    }

    Section("StrokeEngine Lasso: corner scaling, Shift aspect lock, constant stroke width, flip, undo/redo");
    {
        CHECK(wind::CursorManager::SizeNWSE() != nullptr);
        CHECK(wind::CursorManager::SizeNESW() != nullptr);

        constexpr UINT kW = 600;
        constexpr UINT kH = 500;
        wind::StrokeEngine engine;
        engine.ResetSession(kW, kH, 1.0f);
        wind::AppConfig cfg = wind::AppConfig::Default();
        cfg.penPressureEnabled = false;
        cfg.smoothingEnabled = false;
        cfg.palette[0] = D2D1::ColorF(1.0f, 0.0f, 0.0f, 1.0f);
        cfg.penSizesDip[1] = 4.0f;
        cfg.rectCornerRadiusDip = 0.0f;
        cfg.shapeFilled = false;
        cfg.shapeDashed = false;
        engine.SetConfig(cfg);
        engine.SetColorIndex(0);
        engine.SetBrushSize(wind::BrushSize::Medium);

        const D2D1_SIZE_U sz = D2D1::SizeU(kW, kH);
        const D2D1_PIXEL_FORMAT fmt =
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        wind::ComPtr<ID2D1BitmapRenderTarget> inkRt;
        wind::ComPtr<ID2D1BitmapRenderTarget> frameRt;
        REQUIRE(SUCCEEDED(graphics.GetD2DContext()->CreateCompatibleRenderTarget(
            nullptr, &sz, &fmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &inkRt)));
        REQUIRE(SUCCEEDED(graphics.GetD2DContext()->CreateCompatibleRenderTarget(
            nullptr, &sz, &fmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &frameRt)));
        wind::ComPtr<ID2D1DeviceContext> inkCtx;
        wind::ComPtr<ID2D1DeviceContext> frameCtx;
        REQUIRE(SUCCEEDED(inkRt->QueryInterface(IID_PPV_ARGS(&inkCtx))));
        REQUIRE(SUCCEEDED(frameRt->QueryInterface(IID_PPV_ARGS(&frameCtx))));
        const D2D1_BITMAP_PROPERTIES1 readProps =
            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, fmt);
        wind::ComPtr<ID2D1Bitmap1> staging;
        REQUIRE(SUCCEEDED(inkCtx->CreateBitmap(sz, nullptr, 0, readProps, &staging)));
        ID2D1Factory1* factory = graphics.GetD2DFactory();

        const auto readTargetPixels = [&](ID2D1BitmapRenderTarget* rt, std::vector<uint8_t>& out) -> bool {
            wind::ComPtr<ID2D1Bitmap> bmp;
            rt->GetBitmap(&bmp);
            if (!bmp || FAILED(staging->CopyFromBitmap(nullptr, bmp.Get(), nullptr))) {
                return false;
            }
            D2D1_MAPPED_RECT mapped{};
            if (FAILED(staging->Map(D2D1_MAP_OPTIONS_READ, &mapped))) {
                return false;
            }
            out.resize(static_cast<size_t>(kW) * kH * 4);
            for (UINT y = 0; y < kH; ++y) {
                std::memcpy(out.data() + static_cast<size_t>(y) * kW * 4,
                            mapped.bits + static_cast<size_t>(y) * mapped.pitch, static_cast<size_t>(kW) * 4);
            }
            staging->Unmap();
            return true;
        };
        const auto readInkPixels = [&](std::vector<uint8_t>& out) -> bool {
            engine.FlushToInkTarget(factory, inkRt.Get());
            return readTargetPixels(inkRt.Get(), out);
        };
        const auto renderFramePixels = [&](std::vector<uint8_t>& out) -> bool {
            engine.FlushToInkTarget(factory, inkRt.Get());
            wind::ComPtr<ID2D1Bitmap> inkBmp;
            inkRt->GetBitmap(&inkBmp);
            if (!inkBmp) {
                return false;
            }
            const D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH));
            frameCtx->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
            frameCtx->SetTransform(D2D1::Matrix3x2F::Identity());
            frameCtx->BeginDraw();
            frameCtx->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
            frameCtx->DrawBitmap(inkBmp.Get(), &full, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr);
            engine.RenderLiveOverlay(factory, frameCtx.Get());
            if (FAILED(frameCtx->EndDraw())) {
                return false;
            }
            return readTargetPixels(frameRt.Get(), out);
        };
        const auto countVerticalStrokePx = [&](const std::vector<uint8_t>& px, UINT x, UINT yLo, UINT yHi) -> int {
            int count = 0;
            for (UINT y = yLo; y <= yHi; ++y) {
                if (px[(static_cast<size_t>(y) * kW + x) * 4 + 3] > 128) {
                    ++count;
                }
            }
            return count;
        };

        // Tiny 1-dot selection still preserves an interior region for move drags.
        engine.SetTool(wind::ToolType::Pen);
        engine.BeginStroke(D2D1::Point2F(50.0f, 50.0f), false);
        engine.EndStroke(D2D1::Point2F(50.0f, 50.0f), false);
        engine.SetTool(wind::ToolType::Lasso);
        CHECK(engine.SelectAll());
        const D2D1_RECT_F dotBox = engine.GetSelectionBox();
        CHECK(engine.HitTestSelectionHandle(D2D1::Point2F(dotBox.left, dotBox.top)) ==
              wind::SelectionHandle::TopLeft);
        CHECK(engine.HitTestSelectionHandle(D2D1::Point2F(50.0f, 50.0f)) == wind::SelectionHandle::None);
        CHECK(engine.IsPointInSelection(D2D1::Point2F(50.0f, 50.0f)));
        engine.ClearAll(inkRt.Get());

        // Draw a 100x50 rectangle (4px border) + interior Pen stroke, then select all.
        engine.SetTool(wind::ToolType::Rectangle);
        engine.BeginStroke(D2D1::Point2F(100.0f, 100.0f), false);
        engine.AddStrokePoint(D2D1::Point2F(200.0f, 150.0f), false);
        engine.EndStroke(D2D1::Point2F(200.0f, 150.0f), false);
        engine.SetTool(wind::ToolType::Pen);
        engine.BeginStroke(D2D1::Point2F(120.0f, 125.0f), false);
        engine.EndStroke(D2D1::Point2F(180.0f, 125.0f), false);

        std::vector<uint8_t> beforeInk;
        REQUIRE(readInkPixels(beforeInk));
        const int beforeThick = countVerticalStrokePx(beforeInk, 150, 90, 110);
        CHECK(beforeThick >= 3 && beforeThick <= 5);

        engine.SetTool(wind::ToolType::Lasso);
        CHECK(engine.SelectAll());
        const D2D1_RECT_F box0 = engine.GetSelectionBox();
        CHECK(engine.HitTestSelectionHandle(D2D1::Point2F(box0.left, box0.top)) == wind::SelectionHandle::TopLeft);
        CHECK(engine.HitTestSelectionHandle(D2D1::Point2F(box0.right, box0.top)) == wind::SelectionHandle::TopRight);
        CHECK(engine.HitTestSelectionHandle(D2D1::Point2F(box0.right, box0.bottom)) ==
              wind::SelectionHandle::BottomRight);
        CHECK(engine.HitTestSelectionHandle(D2D1::Point2F(box0.left, box0.bottom)) ==
              wind::SelectionHandle::BottomLeft);
        CHECK(engine.HitTestSelectionHandle(D2D1::Point2F(150.0f, 125.0f)) == wind::SelectionHandle::None);

        // Short click on a corner leaves selection and geometry unchanged.
        engine.BeginStroke(D2D1::Point2F(box0.left, box0.top), false);
        engine.AddStrokePoint(D2D1::Point2F(box0.left + 2.0f, box0.top + 2.0f), false);
        engine.EndStroke(D2D1::Point2F(box0.left + 2.0f, box0.top + 2.0f), false);
        CHECK(engine.GetSelectedCount() == 2);
        CHECK(std::fabs(engine.GetSelectionBox().left - box0.left) < 0.01f);

        // Free asymmetric stretch from BottomRight (+150, +50 -> 2.5x width, 2.0x height).
        const D2D1_POINT_2F br0 = D2D1::Point2F(box0.right, box0.bottom);
        const D2D1_POINT_2F brFree = D2D1::Point2F(box0.right + 150.0f, box0.bottom + 50.0f);
        engine.BeginStroke(br0, false);
        CHECK(engine.IsScalingSelection());
        CHECK(engine.ActiveScaleHandle() == wind::SelectionHandle::BottomRight);
        engine.AddStrokePoint(brFree, false);
        CHECK(engine.IsScalingSelection());
        CHECK(!engine.IsDraggingSelection());
        CHECK(engine.FlushToInkTarget(factory, inkRt.Get()).needsRender);
        const D2D1_RECT_F liveFreeBox = engine.GetSelectionBox();
        CHECK(std::fabs(liveFreeBox.left - box0.left) < 0.01f);
        CHECK(std::fabs(liveFreeBox.top - box0.top) < 0.01f);
        CHECK(std::fabs(liveFreeBox.right - (box0.right + 150.0f)) < 0.01f);
        CHECK(std::fabs(liveFreeBox.bottom - (box0.bottom + 50.0f)) < 0.01f);
        // Live vector preview draws stretched bottom edge at y=200 on the overlay while ink is hidden.
        std::vector<uint8_t> liveOverlayFrame;
        REQUIRE(renderFramePixels(liveOverlayFrame));
        CHECK(countVerticalStrokePx(liveOverlayFrame, 225, 190, 210) >= 3);
        std::vector<uint8_t> hiddenInk;
        REQUIRE(readTargetPixels(inkRt.Get(), hiddenInk));
        CHECK(countVerticalStrokePx(hiddenInk, 150, 90, 110) == 0);
        engine.EndStroke(brFree, false);
        CHECK(!engine.IsSelecting());

        std::vector<uint8_t> afterFreeInk;
        REQUIRE(readInkPixels(afterFreeInk));
        const D2D1_RECT_F freeBox = engine.GetSelectionBox();
        CHECK(std::fabs(freeBox.right - (box0.right + 150.0f)) < 0.01f);
        CHECK(std::fabs(freeBox.bottom - (box0.bottom + 50.0f)) < 0.01f);
        // Stroke width stays constant on both top and stretched bottom horizontal edges.
        const int afterTopThick = countVerticalStrokePx(afterFreeInk, 225, 90, 110);
        const int afterBottomThick = countVerticalStrokePx(afterFreeInk, 225, 190, 210);
        CHECK(std::abs(afterTopThick - beforeThick) <= 1);
        CHECK(std::abs(afterBottomThick - beforeThick) <= 1);

        // Lossless Undo / Redo restores exact pre- and post-scale ink layers.
        CHECK(engine.Undo(factory, inkRt.Get()));
        CHECK(!engine.HasSelection());
        std::vector<uint8_t> undoInk;
        REQUIRE(readInkPixels(undoInk));
        CHECK(undoInk == beforeInk);
        CHECK(engine.Redo(factory, inkRt.Get()));
        std::vector<uint8_t> redoInk;
        REQUIRE(readInkPixels(redoInk));
        CHECK(redoInk == afterFreeInk);
        CHECK(engine.Undo(factory, inkRt.Get()));
        CHECK(engine.SelectAll());
        CHECK(std::fabs(engine.GetSelectionBox().right - box0.right) < 0.01f);

        // Shift locks aspect ratio proportionally and responds live to Shift toggles.
        engine.BeginStroke(br0, true);
        engine.AddStrokePoint(D2D1::Point2F(box0.right + 100.0f, box0.bottom), true);
        const D2D1_RECT_F shiftLive1 = engine.GetSelectionBox();
        const float dW1 = (shiftLive1.right - shiftLive1.left) - (box0.right - box0.left);
        const float dH1 = (shiftLive1.bottom - shiftLive1.top) - (box0.bottom - box0.top);
        CHECK(dW1 > 79.0f && dW1 < 81.0f);
        CHECK(std::fabs(dW1 - 2.0f * dH1) < 0.01f);
        // Toggle Shift off mid-drag -> snaps back to pure horizontal stretch.
        engine.AddStrokePoint(D2D1::Point2F(box0.right + 100.0f, box0.bottom), false);
        const D2D1_RECT_F unshiftLive = engine.GetSelectionBox();
        CHECK(std::fabs(unshiftLive.right - (box0.right + 100.0f)) < 0.01f);
        CHECK(std::fabs(unshiftLive.bottom - box0.bottom) < 0.01f);
        // Toggle Shift back on -> aspect ratio re-locks cleanly.
        engine.AddStrokePoint(D2D1::Point2F(box0.right + 100.0f, box0.bottom), true);
        const D2D1_RECT_F resLocked = engine.GetSelectionBox();
        const float dW2 = (resLocked.right - resLocked.left) - (box0.right - box0.left);
        const float dH2 = (resLocked.bottom - resLocked.top) - (box0.bottom - box0.top);
        CHECK(std::fabs(dW2 - 2.0f * dH2) < 0.01f);
        engine.EndStroke(D2D1::Point2F(box0.right + 100.0f, box0.bottom), true);
        engine.FlushToInkTarget(factory, inkRt.Get());
        const D2D1_RECT_F committedShift = engine.GetSelectionBox();
        const float dWc = (committedShift.right - committedShift.left) - (box0.right - box0.left);
        const float dHc = (committedShift.bottom - committedShift.top) - (box0.bottom - box0.top);
        CHECK(std::fabs(dWc - 2.0f * dHc) < 0.01f);

        // Cancel mid-scale restores exact pre-scale bounds and pushes no history.
        const bool canRedoBeforeCancel = engine.GetState().canRedo;
        engine.BeginStroke(D2D1::Point2F(committedShift.left, committedShift.top), false);
        engine.AddStrokePoint(D2D1::Point2F(committedShift.left - 30.0f, committedShift.top - 20.0f), false);
        engine.FlushToInkTarget(factory, inkRt.Get());
        engine.CancelActiveStroke();
        engine.FlushToInkTarget(factory, inkRt.Get());
        CHECK(!engine.IsSelecting());
        CHECK(engine.GetState().canRedo == canRedoBeforeCancel);
        CHECK(std::fabs(engine.GetSelectionBox().left - committedShift.left) < 0.01f);

        // Dragging across the anchor mirrors the active handle and clamps >= 4 DIP.
        engine.BeginStroke(D2D1::Point2F(committedShift.right, committedShift.bottom), false);
        engine.AddStrokePoint(D2D1::Point2F(40.0f, committedShift.bottom), false);
        CHECK(engine.ActiveScaleHandle() == wind::SelectionHandle::BottomLeft);
        // Dragging right onto the TopLeft anchor never collapses to zero span.
        engine.AddStrokePoint(D2D1::Point2F(100.0f, 100.0f), false);
        const D2D1_RECT_F minBox = engine.GetSelectionBox();
        CHECK(minBox.right - minBox.left >= 4.0f);
        CHECK(minBox.bottom - minBox.top >= 4.0f);
        engine.EndStroke(D2D1::Point2F(40.0f, committedShift.bottom), false);
        engine.FlushToInkTarget(factory, inkRt.Get());
        CHECK(!engine.IsSelecting());
        engine.ClearDeviceResources();
    }

    Section("StrokeEngine Lasso: 1200-stroke GPU bitmap scale preview + exact vector commit");
    {
        constexpr UINT kW = 600;
        constexpr UINT kH = 500;
        wind::StrokeEngine engine;
        engine.ResetSession(kW, kH, 1.0f);
        wind::AppConfig cfg = wind::AppConfig::Default();
        cfg.penPressureEnabled = false;
        cfg.smoothingEnabled = false;
        cfg.palette[0] = D2D1::ColorF(1.0f, 0.0f, 0.0f, 1.0f);
        cfg.penSizesDip[1] = 4.0f;
        cfg.rectCornerRadiusDip = 0.0f;
        cfg.shapeFilled = false;
        cfg.shapeDashed = false;
        engine.SetConfig(cfg);
        engine.SetColorIndex(0);
        engine.SetBrushSize(wind::BrushSize::Medium);

        const D2D1_SIZE_U sz = D2D1::SizeU(kW, kH);
        const D2D1_PIXEL_FORMAT fmt =
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);
        wind::ComPtr<ID2D1BitmapRenderTarget> inkRt;
        wind::ComPtr<ID2D1BitmapRenderTarget> frameRt;
        REQUIRE(SUCCEEDED(graphics.GetD2DContext()->CreateCompatibleRenderTarget(
            nullptr, &sz, &fmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &inkRt)));
        REQUIRE(SUCCEEDED(graphics.GetD2DContext()->CreateCompatibleRenderTarget(
            nullptr, &sz, &fmt, D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE, &frameRt)));
        wind::ComPtr<ID2D1DeviceContext> inkCtx;
        wind::ComPtr<ID2D1DeviceContext> frameCtx;
        REQUIRE(SUCCEEDED(inkRt->QueryInterface(IID_PPV_ARGS(&inkCtx))));
        REQUIRE(SUCCEEDED(frameRt->QueryInterface(IID_PPV_ARGS(&frameCtx))));
        const D2D1_BITMAP_PROPERTIES1 readProps =
            D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_CPU_READ | D2D1_BITMAP_OPTIONS_CANNOT_DRAW, fmt);
        wind::ComPtr<ID2D1Bitmap1> staging;
        REQUIRE(SUCCEEDED(inkCtx->CreateBitmap(sz, nullptr, 0, readProps, &staging)));
        ID2D1Factory1* factory = graphics.GetD2DFactory();

        const auto readTargetPixels = [&](ID2D1BitmapRenderTarget* rt, std::vector<uint8_t>& out) -> bool {
            wind::ComPtr<ID2D1Bitmap> bmp;
            rt->GetBitmap(&bmp);
            if (!bmp || FAILED(staging->CopyFromBitmap(nullptr, bmp.Get(), nullptr))) {
                return false;
            }
            D2D1_MAPPED_RECT mapped{};
            if (FAILED(staging->Map(D2D1_MAP_OPTIONS_READ, &mapped))) {
                return false;
            }
            out.resize(static_cast<size_t>(kW) * kH * 4);
            for (UINT y = 0; y < kH; ++y) {
                std::memcpy(out.data() + static_cast<size_t>(y) * kW * 4,
                            mapped.bits + static_cast<size_t>(y) * mapped.pitch, static_cast<size_t>(kW) * 4);
            }
            staging->Unmap();
            return true;
        };
        const auto renderFramePixels = [&](std::vector<uint8_t>& out) -> bool {
            engine.FlushToInkTarget(factory, inkRt.Get());
            wind::ComPtr<ID2D1Bitmap> inkBmp;
            inkRt->GetBitmap(&inkBmp);
            if (!inkBmp) {
                return false;
            }
            const D2D1_RECT_F full = D2D1::RectF(0.0f, 0.0f, static_cast<float>(kW), static_cast<float>(kH));
            frameCtx->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
            frameCtx->SetTransform(D2D1::Matrix3x2F::Identity());
            frameCtx->BeginDraw();
            frameCtx->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
            frameCtx->DrawBitmap(inkBmp.Get(), &full, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr);
            engine.RenderLiveOverlay(factory, frameCtx.Get());
            if (FAILED(frameCtx->EndDraw())) {
                return false;
            }
            return readTargetPixels(frameRt.Get(), out);
        };
        const auto countVerticalStrokePx = [&](const std::vector<uint8_t>& px, UINT x, UINT yLo, UINT yHi) -> int {
            int count = 0;
            for (UINT y = yLo; y <= yHi; ++y) {
                if (px[(static_cast<size_t>(y) * kW + x) * 4 + 3] > 128) {
                    ++count;
                }
            }
            return count;
        };

        // Outer reference rectangle + 1,199 interior strokes cleanly inside it.
        engine.SetTool(wind::ToolType::Rectangle);
        engine.BeginStroke(D2D1::Point2F(100.0f, 100.0f), false);
        engine.AddStrokePoint(D2D1::Point2F(200.0f, 150.0f), false);
        engine.EndStroke(D2D1::Point2F(200.0f, 150.0f), false);
        for (int i = 0; i < 1199; ++i) {
            const float x0 = 120.0f + static_cast<float>(i % 60);
            const float y0 = 115.0f + static_cast<float>((i / 60) % 25);
            engine.SetTool((i % 3 == 0) ? wind::ToolType::Line
                           : ((i % 3 == 1) ? wind::ToolType::Rectangle : wind::ToolType::Pen));
            engine.BeginStroke(D2D1::Point2F(x0, y0), false);
            engine.AddStrokePoint(D2D1::Point2F(x0 + 12.0f, y0 + 6.0f), false);
            engine.EndStroke(D2D1::Point2F(x0 + 12.0f, y0 + 6.0f), false);
            if ((i & 63) == 63) {
                engine.FlushToInkTarget(factory, inkRt.Get());
            }
        }
        REQUIRE(engine.GetStrokeCount() == 1200);
        engine.FlushToInkTarget(factory, inkRt.Get());
        std::vector<uint8_t> beforeInk;
        REQUIRE(readTargetPixels(inkRt.Get(), beforeInk));
        const int beforeThick = countVerticalStrokePx(beforeInk, 150, 92, 108);
        CHECK(beforeThick >= 3 && beforeThick <= 5);

        engine.SetTool(wind::ToolType::Lasso);
        CHECK(engine.SelectAll());
        CHECK(engine.GetSelectedCount() == 1200);
        const D2D1_RECT_F box0 = engine.GetSelectionBox();
        const D2D1_POINT_2F br0 = D2D1::Point2F(box0.right, box0.bottom);

        // Stretch via BottomRight (+150, +50 -> 2.5x X, 2.0x Y), hitting GPU bitmap preview.
        engine.BeginStroke(br0, false);
        engine.AddStrokePoint(D2D1::Point2F(br0.x + 150.0f, br0.y + 50.0f), false);
        CHECK(engine.IsScalingSelection());
        std::vector<uint8_t> liveScaledFrame;
        REQUIRE(renderFramePixels(liveScaledFrame));
        CHECK(countVerticalStrokePx(liveScaledFrame, 225, 190, 210) >= 3);
        std::vector<uint8_t> hiddenInk;
        REQUIRE(readTargetPixels(inkRt.Get(), hiddenInk));
        CHECK(countVerticalStrokePx(hiddenInk, 150, 92, 108) == 0);

        // Shrink back inside the old rect -> zero stale ghosts outside the shrunk bounds.
        engine.AddStrokePoint(D2D1::Point2F(br0.x - 40.0f, br0.y - 20.0f), false);
        std::vector<uint8_t> liveShrunkFrame;
        REQUIRE(renderFramePixels(liveShrunkFrame));
        CHECK(countVerticalStrokePx(liveShrunkFrame, 240, 140, 210) == 0);

        // Lock proportionally with Shift (+100 horiz on 100x50 -> +80 X, +40 Y) and commit.
        engine.AddStrokePoint(D2D1::Point2F(br0.x + 100.0f, br0.y), true);
        const D2D1_RECT_F shiftLive = engine.GetSelectionBox();
        const float dW = (shiftLive.right - shiftLive.left) - (box0.right - box0.left);
        const float dH = (shiftLive.bottom - shiftLive.top) - (box0.bottom - box0.top);
        CHECK(std::fabs(dW - 2.0f * dH) < 0.01f);

        // Re-stretch to 2.5x X, 2.0x Y and release: vector commit keeps stroke width constant.
        const D2D1_POINT_2F brFinal = D2D1::Point2F(br0.x + 150.0f, br0.y + 50.0f);
        engine.EndStroke(brFinal, false);
        CHECK(!engine.IsSelecting());
        engine.FlushToInkTarget(factory, inkRt.Get());
        std::vector<uint8_t> afterCommitInk;
        REQUIRE(readTargetPixels(inkRt.Get(), afterCommitInk));
        const int topThickAfter = countVerticalStrokePx(afterCommitInk, 225, 92, 108);
        const int bottomThickAfter = countVerticalStrokePx(afterCommitInk, 225, 192, 208);
        CHECK(std::abs(topThickAfter - beforeThick) <= 1);
        CHECK(std::abs(bottomThickAfter - beforeThick) <= 1);

        // Lossless Undo / Redo across all 1,200 strokes.
        CHECK(engine.Undo(factory, inkRt.Get()));
        std::vector<uint8_t> undoInk;
        REQUIRE(readTargetPixels(inkRt.Get(), undoInk));
        CHECK(undoInk == beforeInk);
        CHECK(engine.Redo(factory, inkRt.Get()));
        std::vector<uint8_t> redoInk;
        REQUIRE(readTargetPixels(inkRt.Get(), redoInk));
        CHECK(redoInk == afterCommitInk);
        engine.ClearDeviceResources();
    }

    Section("StrokeEngine Shape snapping: endpoints, corners, cardinals, Shift, Alt bypass, hover indicator");
    {
        wind::StrokeEngine engine;
        engine.ResetSession(800, 600, 1.0f);
        wind::AppConfig cfg = wind::AppConfig::Default();
        cfg.shapeSnapEnabled = true;
        cfg.shapeSnapRadiusDip = 12.0f;
        engine.SetConfig(cfg);

        // 1. Draw base Line from (100, 100) to (300, 100).
        engine.SetTool(wind::ToolType::Line);
        engine.BeginStroke(D2D1::Point2F(100.0f, 100.0f), false);
        engine.EndStroke(D2D1::Point2F(300.0f, 100.0f), false);
        REQUIRE(engine.GetStrokeCount() == 1);

        // Hover within 12px of tip (300, 100) -> snap indicator appears at exact tip.
        engine.UpdateCursor(D2D1::Point2F(306.0f, 104.0f), true);
        CHECK(engine.HasSnapIndicator());
        CHECK(engine.SnapIndicatorPosition().x == 300.0f);
        CHECK(engine.SnapIndicatorPosition().y == 100.0f);

        // Holding Alt suppresses hover snap indicator.
        engine.UpdateCursor(D2D1::Point2F(306.0f, 104.0f), true, /*altHeld=*/true);
        CHECK(!engine.HasSnapIndicator());
        engine.UpdateCursor(D2D1::Point2F(306.0f, 104.0f), true, /*altHeld=*/false);
        CHECK(engine.HasSnapIndicator());

        // 2. Second Line starting near (300, 100) and ending near (100, 100) via intermediate point.
        // First draw (305, 105) -> (200, 220): start snaps to (300, 100), end stays (200, 220).
        engine.BeginStroke(D2D1::Point2F(305.0f, 105.0f), false);
        engine.AddStrokePoint(D2D1::Point2F(302.0f, 102.0f), false); // self-snap guard: must not snap to own start
        CHECK(!engine.HasSnapIndicator());
        engine.AddStrokePoint(D2D1::Point2F(200.0f, 220.0f), false);
        engine.EndStroke(D2D1::Point2F(200.0f, 220.0f), false);
        REQUIRE(engine.GetStrokeCount() == 2);
        const auto& line2 = engine.GetCompletedStrokes()[1];
        REQUIRE(line2.points.size() == 2);
        CHECK(line2.points[0].x == 300.0f);
        CHECK(line2.points[0].y == 100.0f);
        CHECK(line2.points[1].x == 200.0f);
        CHECK(line2.points[1].y == 220.0f);

        // 3. Third Arrow closes the triangle: starts near (200, 220), ends near (100, 100).
        engine.SetTool(wind::ToolType::Arrow);
        engine.BeginStroke(D2D1::Point2F(204.0f, 217.0f), false);
        engine.AddStrokePoint(D2D1::Point2F(105.0f, 104.0f), false);
        CHECK(engine.HasSnapIndicator());
        CHECK(engine.SnapIndicatorPosition().x == 100.0f);
        CHECK(engine.SnapIndicatorPosition().y == 100.0f);
        engine.EndStroke(D2D1::Point2F(105.0f, 104.0f), false);
        REQUIRE(engine.GetStrokeCount() == 3);
        const auto& arrow3 = engine.GetCompletedStrokes()[2];
        CHECK(arrow3.points[0].x == 200.0f);
        CHECK(arrow3.points[0].y == 220.0f);
        CHECK(arrow3.points[1].x == 100.0f);
        CHECK(arrow3.points[1].y == 100.0f);

        // 4. Alt bypasses snapping on start & end.
        engine.SetTool(wind::ToolType::Line);
        engine.BeginStroke(D2D1::Point2F(305.0f, 105.0f), false, -1.0f, /*altHeld=*/true);
        engine.EndStroke(D2D1::Point2F(105.0f, 104.0f), false, -1.0f, /*altHeld=*/true);
        REQUIRE(engine.GetStrokeCount() == 4);
        const auto& altLine = engine.GetCompletedStrokes()[3];
        CHECK(altLine.points[0].x == 305.0f);
        CHECK(altLine.points[0].y == 105.0f);
        CHECK(altLine.points[1].x == 105.0f);
        CHECK(altLine.points[1].y == 104.0f);

        // 5. Shift preserves 15-degree angle constraint instead of pulling off-angle.
        engine.BeginStroke(D2D1::Point2F(100.0f, 300.0f), false);
        engine.EndStroke(D2D1::Point2F(205.0f, 223.0f), /*shiftHeld=*/true);
        REQUIRE(engine.GetStrokeCount() == 5);
        const auto& shiftLine = engine.GetCompletedStrokes()[4];
        CHECK(shiftLine.points[1].x != 200.0f || shiftLine.points[1].y != 220.0f);

        // 6. Rectangle normalized corners & Ellipse cardinal anchors.
        engine.SetTool(wind::ToolType::Rectangle);
        engine.BeginStroke(D2D1::Point2F(500.0f, 300.0f), false);
        engine.EndStroke(D2D1::Point2F(400.0f, 200.0f), false); // reverse drag
        // Top-right corner is (500, 200); snap a Line to it.
        engine.SetTool(wind::ToolType::Line);
        engine.BeginStroke(D2D1::Point2F(504.0f, 203.0f), false);
        engine.EndStroke(D2D1::Point2F(600.0f, 200.0f), false);
        const auto& rectSnapLine = engine.GetCompletedStrokes().back();
        CHECK(rectSnapLine.points[0].x == 500.0f);
        CHECK(rectSnapLine.points[0].y == 200.0f);

        engine.SetTool(wind::ToolType::Ellipse);
        engine.BeginStroke(D2D1::Point2F(400.0f, 400.0f), false);
        engine.EndStroke(D2D1::Point2F(500.0f, 500.0f), false); // top cardinal is (450, 400)
        engine.SetTool(wind::ToolType::Line);
        engine.BeginStroke(D2D1::Point2F(454.0f, 403.0f), false);
        engine.EndStroke(D2D1::Point2F(450.0f, 340.0f), false);
        const auto& ellipseSnapLine = engine.GetCompletedStrokes().back();
        CHECK(ellipseSnapLine.points[0].x == 450.0f);
        CHECK(ellipseSnapLine.points[0].y == 400.0f);

        // 7. Halfway (midpoint) anchor & continuous edge snapping (2/3 of a line, rect side, ellipse outline).
        engine.SetTool(wind::ToolType::Line);
        engine.BeginStroke(D2D1::Point2F(100.0f, 450.0f), false);
        engine.EndStroke(D2D1::Point2F(300.0f, 450.0f), false);
        // Midpoint is (200, 450).
        engine.UpdateCursor(D2D1::Point2F(204.0f, 454.0f), true);
        CHECK(engine.HasSnapIndicator());
        CHECK(engine.SnapIndicatorKind() == wind::SnapKind::Midpoint);
        CHECK(engine.SnapIndicatorPosition().x == 200.0f);
        CHECK(engine.SnapIndicatorPosition().y == 450.0f);

        // 2/3 along the line (~233, 450): outside midpoint/endpoint radius, snaps to edge.
        engine.UpdateCursor(D2D1::Point2F(233.0f, 455.0f), true);
        CHECK(engine.HasSnapIndicator());
        CHECK(engine.SnapIndicatorKind() == wind::SnapKind::Edge);
        CHECK(std::fabs(engine.SnapIndicatorPosition().x - 233.0f) < 0.01f);
        CHECK(std::fabs(engine.SnapIndicatorPosition().y - 450.0f) < 0.01f);
        engine.BeginStroke(D2D1::Point2F(233.0f, 455.0f), false);
        engine.EndStroke(D2D1::Point2F(233.0f, 520.0f), false);
        const auto& twoThirdsLine = engine.GetCompletedStrokes().back();
        CHECK(std::fabs(twoThirdsLine.points[0].x - 233.0f) < 0.01f);
        CHECK(std::fabs(twoThirdsLine.points[0].y - 450.0f) < 0.01f);

        // Rectangle (400, 200)-(500, 300): top edge midpoint is (450, 200), right edge at y=275 is (500, 275).
        engine.UpdateCursor(D2D1::Point2F(453.0f, 204.0f), true);
        CHECK(engine.HasSnapIndicator());
        CHECK(engine.SnapIndicatorKind() == wind::SnapKind::Midpoint);
        CHECK(engine.SnapIndicatorPosition().x == 450.0f);
        CHECK(engine.SnapIndicatorPosition().y == 200.0f);

        engine.UpdateCursor(D2D1::Point2F(504.0f, 275.0f), true);
        CHECK(engine.HasSnapIndicator());
        CHECK(engine.SnapIndicatorKind() == wind::SnapKind::Edge);
        CHECK(std::fabs(engine.SnapIndicatorPosition().x - 500.0f) < 0.01f);
        CHECK(std::fabs(engine.SnapIndicatorPosition().y - 275.0f) < 0.01f);

        // Circle (400, 400)-(500, 500) center (450, 450) r=50: point near 45 deg snaps onto perimeter.
        const float diag = 50.0f * 0.70710678f;
        engine.UpdateCursor(D2D1::Point2F(450.0f + diag + 3.0f, 450.0f + diag + 3.0f), true);
        CHECK(engine.HasSnapIndicator());
        CHECK(engine.SnapIndicatorKind() == wind::SnapKind::Edge);
        const float distFromCenter = std::hypot(engine.SnapIndicatorPosition().x - 450.0f,
                                                engine.SnapIndicatorPosition().y - 450.0f);
        CHECK(std::fabs(distFromCenter - 50.0f) < 0.05f);

        // 8. Freehand Pen stroke is NOT a snap target.
        engine.SetTool(wind::ToolType::Pen);
        engine.BeginStroke(D2D1::Point2F(700.0f, 500.0f), false);
        engine.EndStroke(D2D1::Point2F(750.0f, 500.0f), false);
        engine.SetTool(wind::ToolType::Line);
        engine.BeginStroke(D2D1::Point2F(703.0f, 502.0f), false);
        engine.EndStroke(D2D1::Point2F(703.0f, 560.0f), false);
        const auto& penNoSnap = engine.GetCompletedStrokes().back();
        CHECK(penNoSnap.points[0].x == 703.0f);
        CHECK(penNoSnap.points[0].y == 502.0f);

        // 8. Disabling shapeSnapEnabled turns off snapping and hover indicator.
        cfg.shapeSnapEnabled = false;
        engine.SetConfig(cfg);
        engine.UpdateCursor(D2D1::Point2F(302.0f, 102.0f), true);
        CHECK(!engine.HasSnapIndicator());
        engine.BeginStroke(D2D1::Point2F(302.0f, 102.0f), false);
        engine.EndStroke(D2D1::Point2F(350.0f, 150.0f), false);
        const auto& disabledSnap = engine.GetCompletedStrokes().back();
        CHECK(disabledSnap.points[0].x == 302.0f);
        CHECK(disabledSnap.points[0].y == 102.0f);
    }

    Section("FloatingToolbox click + immediate FreezeCanvas draw (IDCompositionSurface + DComp3)");
    {
        canvas.SetTool(wind::ToolType::Pen);
        const size_t strokesBefore = canvas.GetStrokeCount();
        wind::FloatingToolbox tb;
        wind::ToolboxCallbacks tbCb{};
        tbCb.onSelectTool = [&](wind::ToolType tool) {
            canvas.SetTool(tool);
            tb.UpdateState(canvas.GetToolState());
        };
        REQUIRE(tb.Initialize(GetModuleHandleW(nullptr), &graphics, std::move(tbCb)));

        wind::AppConfig uiCfg = canvas.GetConfig();
        uiCfg.showUiInCapture = true;
        tb.UpdateConfig(uiCfg);
        REQUIRE(tb.Show(monitor, canvas.GetToolState(), canvas.GetFrozenBitmap()));
        CHECK(tb.GetPresentCount() == 1);

        RECT tbRect{};
        REQUIRE(GetClientRect(tb.GetHwnd(), &tbRect) != FALSE);
        const int row1Y = static_cast<int>(std::lround(38.0f * monitor.ScaleY()));
        int firstHoverX = -1;
        for (int x = 0; x < tbRect.right; x += 6) {
            SendMessageW(tb.GetHwnd(), WM_MOUSEMOVE, 0, MAKELPARAM(x, row1Y));
            if (tb.GetPresentCount() > 1) {
                firstHoverX = x;
                break;
            }
        }
        REQUIRE(firstHoverX >= 0);

        const int highlighterX = firstHoverX + static_cast<int>(std::lround(40.0f * monitor.ScaleX()));
        const uint64_t beforeClick = tb.GetPresentCount();
        SendMessageW(tb.GetHwnd(), WM_MOUSEMOVE, 0, MAKELPARAM(highlighterX, row1Y));
        SendMessageW(tb.GetHwnd(), WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(highlighterX, row1Y));
        SendMessageW(tb.GetHwnd(), WM_LBUTTONUP, 0, MAKELPARAM(highlighterX, row1Y));
        SendMessageW(tb.GetHwnd(), WM_MOUSELEAVE, 0, 0);
        CHECK(tb.GetPresentCount() > beforeClick);
        CHECK(canvas.GetToolState().tool == wind::ToolType::Highlighter);

        MouseDrag(hwnd, { { 120, 420 }, { 220, 440 }, { 320, 420 } });
        CHECK(canvas.FlushPendingRender(false, false));
        CHECK(!canvas.HasLatencyTokenHeld());
        CHECK(canvas.GetStrokeCount() == strokesBefore + 1);

        tb.HideImmediate();
        tb.Shutdown();
    }

    Section("FreezeCanvas::Deactivate (cycle 2)");
    canvas.Deactivate();
    CHECK(CheckIdleState(canvas, hwnd));

    if (g_dismissCount != kExpectedDismissals) {
        std::printf("         note: dismiss callback fired %d unexpected time(s) during the test\n",
                    g_dismissCount - kExpectedDismissals);
    }
    return true;
}

bool TestFloatingToolbox(wind::GraphicsDevice& graphics, wind::FloatingToolbox& toolbox,
                         const wind::MonitorInfo& monitor)
{
    Section("FloatingToolbox::Initialize");
    wind::ToolboxCallbacks callbacks{};
    REQUIRE(toolbox.Initialize(GetModuleHandleW(nullptr), &graphics, std::move(callbacks)));
    const HWND hwnd = toolbox.GetHwnd();
    REQUIRE(hwnd != nullptr);
    REQUIRE(IsWindow(hwnd) != FALSE);
    CHECK(!IsWindowVisible(hwnd));

    Section("FloatingToolbox window styles & OBS exclusion");
    const auto style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
    const auto exStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
    CHECK((style & WS_POPUP) != 0);
    CHECK((exStyle & WS_EX_NOACTIVATE) != 0);
    CHECK((exStyle & WS_EX_TOOLWINDOW) != 0);
    CHECK((exStyle & WS_EX_TOPMOST) != 0);
    CHECK((exStyle & WS_EX_NOREDIRECTIONBITMAP) != 0);

    DWORD affinity = 0;
    CHECK(GetWindowDisplayAffinity(hwnd, &affinity) != FALSE);
    if (!CHECK(affinity == WDA_EXCLUDEFROMCAPTURE)) {
        std::fprintf(stderr, "  toolbox display affinity = 0x%08lX (expected WDA_EXCLUDEFROMCAPTURE = 0x11)\n",
                     affinity);
    }

    Section("FloatingToolbox::Show with frosted backdrop & zero idle redraws");
    wind::CapturedFrame backdropFrame = CreateSyntheticFrame(graphics, monitor);
    REQUIRE(backdropFrame.IsValid());
    wind::ToolState state{};
    REQUIRE(toolbox.Show(monitor, state, backdropFrame.bitmap.Get()));
    CHECK(toolbox.IsVisible());
    CHECK(!toolbox.IsDismissing());
    CHECK(toolbox.GetPresentCount() == 1);
    PumpMessagesFor(220);
    CHECK(toolbox.GetPresentCount() == 1);

    // Unchanged state must not present; changed state must present once.
    toolbox.UpdateState(state);
    CHECK(toolbox.GetPresentCount() == 1);
    state.tool = wind::ToolType::Highlighter;
    state.canUndo = true;
    state.canClear = true;
    toolbox.UpdateState(state);
    CHECK(toolbox.GetPresentCount() == 2);

    Section("FloatingToolbox Lasso row: presents only on selection/clipboard change");
    state.tool = wind::ToolType::Lasso;
    toolbox.UpdateState(state);
    CHECK(toolbox.GetPresentCount() == 3);
    state.selectedCount = 2;
    toolbox.UpdateState(state);
    CHECK(toolbox.GetPresentCount() == 4);
    state.hasClipboard = true;
    toolbox.UpdateState(state);
    CHECK(toolbox.GetPresentCount() == 5);
    toolbox.UpdateState(state);
    PumpMessagesFor(150);
    CHECK(toolbox.GetPresentCount() == 5);
    state.selectedCount = 12; // "12 items" readout widens the pill
    toolbox.UpdateState(state);
    CHECK(toolbox.GetPresentCount() == 6);
    state.selectedCount = 0;
    state.hasClipboard = false;
    state.tool = wind::ToolType::Highlighter;
    toolbox.UpdateState(state);
    CHECK(toolbox.GetPresentCount() == 7);

    Section("FloatingToolbox::Dismiss animation & re-Show");
    toolbox.Dismiss();
    CHECK(toolbox.IsDismissing());
    PumpMessagesFor(260);
    CHECK(!toolbox.IsVisible());
    CHECK(!toolbox.IsDismissing());

    // Second Show verifies DirectComposition target re-binding on the same HWND.
    REQUIRE(toolbox.Show(monitor, state, backdropFrame.bitmap.Get()));
    CHECK(toolbox.IsVisible());
    CHECK(toolbox.GetPresentCount() == 1);
    toolbox.HideImmediate();
    CHECK(!toolbox.IsVisible());
    backdropFrame.Reset();

    // Third Show after RecoverFromDeviceLost verifies icon geometries rebuild on new D2D factory.
    Section("FloatingToolbox::Show after RecoverFromDeviceLost");
    REQUIRE(graphics.RecoverFromDeviceLost());
    REQUIRE(toolbox.Show(monitor, state));
    CHECK(toolbox.IsVisible());
    CHECK(toolbox.GetPresentCount() == 1);
    toolbox.HideImmediate();
    CHECK(!toolbox.IsVisible());
    return true;
}

bool TestAppConfigPersistence()
{
    Section("AppConfig save/load round-trip");
    wchar_t tempDir[MAX_PATH]{};
    REQUIRE(GetTempPathW(MAX_PATH, tempDir) > 0);
    const std::wstring cfgPath = std::wstring(tempDir) + L"wind_smoke_test_config.ini";
    DeleteFileW(cfgPath.c_str());

    wind::AppConfig saved = wind::AppConfig::Default();
    saved.smoothingEnabled = false;
    saved.smoothingStrength = 0.82f;
    saved.stylusSmoothingEnabled = true;
    saved.stylusSmoothingStrength = 0.34f;
    saved.drawingSensitivity = 0.45f;
    saved.sensitivityAlwaysWhileFrozen = true;
    saved.eraserWholeStroke = true;
    saved.highlighterOpacity = 0.48f;
    saved.penSizesDip = { 2.5f, 7.5f, 14.0f };
    saved.shapeFilled = true;
    saved.shapeFillAlpha = 0.33f;
    saved.shapeDashed = true;
    saved.rectCornerRadiusDip = 14.0f;
    saved.arrowDoubleHeaded = true;
    saved.hotkeyToggleFreeze = wind::ActionBinding::Pair(
        wind::InputBinding::Mouse(wind::MouseBindButton::XButton2, MOD_CONTROL),
        wind::InputBinding::Key(VK_F8, MOD_ALT));
    saved.hotkeyRadialMenu = wind::ActionBinding::Pair(
        wind::InputBinding::Mouse(wind::MouseBindButton::Right, 0),
        wind::InputBinding::Key('Q', 0));
    saved.hotkeyUndo = wind::ActionBinding::Pair(
        wind::InputBinding::Mouse(wind::MouseBindButton::XButton1, 0),
        wind::InputBinding::Key('Z', MOD_CONTROL));
    saved.hotkeyRedo = wind::ActionBinding::Pair(
        wind::InputBinding::Key('Y', MOD_CONTROL | MOD_SHIFT),
        wind::InputBinding::Key('Z', MOD_CONTROL | MOD_SHIFT));
    saved.hotkeyClear = wind::ActionBinding::Pair(
        wind::InputBinding::Key('X', MOD_SHIFT),
        wind::InputBinding::Key(VK_DELETE, MOD_CONTROL));
    saved.hotkeyToggleEraser = wind::ActionBinding::Pair(
        wind::InputBinding::Mouse(wind::MouseBindButton::Middle, 0),
        wind::InputBinding::Key('E', 0));
    saved.hotkeyToggleConfig = wind::ActionBinding::Pair(
        wind::InputBinding::Key(VK_F2, 0),
        wind::InputBinding::Key(VK_OEM_COMMA, MOD_CONTROL));
    saved.palette[2] = D2D1::ColorF(0.25f, 0.50f, 0.75f, 1.0f);
    saved.showBottomGlow = false;
    saved.bottomGlowIntensity = 1.25f;
    saved.rememberCanvasState = false;
    saved.penPressureEnabled = false;
    saved.showUiInCapture = true;

    REQUIRE(wind::SaveConfig(saved, cfgPath));
    wind::AppConfig loaded = wind::AppConfig::Default();
    REQUIRE(wind::LoadConfig(loaded, cfgPath));
    DeleteFileW(cfgPath.c_str());

    CHECK(loaded.smoothingEnabled == saved.smoothingEnabled);
    CHECK(wind::FloatNearlyEqual(loaded.smoothingStrength, saved.smoothingStrength));
    CHECK(loaded.stylusSmoothingEnabled == saved.stylusSmoothingEnabled);
    CHECK(wind::FloatNearlyEqual(loaded.stylusSmoothingStrength, saved.stylusSmoothingStrength));
    CHECK(wind::FloatNearlyEqual(loaded.drawingSensitivity, saved.drawingSensitivity));
    CHECK(loaded.sensitivityAlwaysWhileFrozen == saved.sensitivityAlwaysWhileFrozen);
    CHECK(loaded.eraserWholeStroke == saved.eraserWholeStroke);
    CHECK(wind::FloatNearlyEqual(loaded.highlighterOpacity, saved.highlighterOpacity));
    CHECK(wind::FloatNearlyEqual(loaded.penSizesDip[1], saved.penSizesDip[1]));
    CHECK(loaded.shapeFilled == saved.shapeFilled);
    CHECK(loaded.shapeDashed == saved.shapeDashed);
    CHECK(loaded.arrowDoubleHeaded == saved.arrowDoubleHeaded);
    CHECK(loaded.hotkeyToggleFreeze == saved.hotkeyToggleFreeze);
    CHECK(loaded.hotkeyRadialMenu == saved.hotkeyRadialMenu);
    CHECK(loaded.hotkeyUndo == saved.hotkeyUndo);
    CHECK(loaded.hotkeyRedo == saved.hotkeyRedo);
    CHECK(loaded.hotkeyClear == saved.hotkeyClear);
    CHECK(loaded.hotkeyToggleEraser == saved.hotkeyToggleEraser);
    CHECK(loaded.hotkeyToggleConfig == saved.hotkeyToggleConfig);
    CHECK(loaded.showBottomGlow == saved.showBottomGlow);
    CHECK(wind::FloatNearlyEqual(loaded.bottomGlowIntensity, saved.bottomGlowIntensity));
    CHECK(loaded.rememberCanvasState == saved.rememberCanvasState);
    CHECK(loaded.penPressureEnabled == saved.penPressureEnabled);
    CHECK(loaded.showUiInCapture == saved.showUiInCapture);
    CHECK(std::fabs(loaded.palette[2].r - saved.palette[2].r) < 0.01f);
    CHECK(std::fabs(loaded.palette[2].g - saved.palette[2].g) < 0.01f);
    CHECK(std::fabs(loaded.palette[2].b - saved.palette[2].b) < 0.01f);
    return true;
}

bool TestConfigPanel(wind::GraphicsDevice& graphics, wind::ConfigPanel& panel,
                     const wind::MonitorInfo& monitor)
{
    Section("ConfigPanel::Initialize & OBS exclusion");
    wind::ConfigPanelCallbacks callbacks{};
    REQUIRE(panel.Initialize(GetModuleHandleW(nullptr), &graphics, std::move(callbacks)));
    const HWND hwnd = panel.GetHwnd();
    REQUIRE(hwnd != nullptr);
    REQUIRE(IsWindow(hwnd) != FALSE);
    CHECK(!IsWindowVisible(hwnd));

    const auto style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
    const auto exStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
    CHECK((style & WS_POPUP) != 0);
    CHECK((exStyle & WS_EX_NOACTIVATE) != 0);
    CHECK((exStyle & WS_EX_TOOLWINDOW) != 0);
    CHECK((exStyle & WS_EX_TOPMOST) != 0);
    CHECK((exStyle & WS_EX_NOREDIRECTIONBITMAP) != 0);

    DWORD affinity = 0;
    CHECK(GetWindowDisplayAffinity(hwnd, &affinity) != FALSE);
    CHECK(affinity == WDA_EXCLUDEFROMCAPTURE);

    Section("ConfigPanel::Show centered with frosted backdrop & zero idle redraws");
    wind::CapturedFrame backdrop = CreateSyntheticFrame(graphics, monitor);
    REQUIRE(backdrop.IsValid());
    wind::AppConfig cfg = wind::AppConfig::Default();
    REQUIRE(panel.Show(monitor, cfg, 0, 0.0f, backdrop.bitmap.Get(), wind::ConfigTab::Hotkeys));
    CHECK(panel.IsVisible());
    CHECK(!panel.IsDismissing());
    CHECK(!panel.IsCapturingInput());
    CHECK(panel.GetPresentCount() == 1);
    const POINT monitorCenter{ (monitor.bounds.left + monitor.bounds.right) / 2,
                               (monitor.bounds.top + monitor.bounds.bottom) / 2 };
    CHECK(panel.ContainsScreenPoint(monitorCenter));
    PumpMessagesFor(220);
    CHECK(panel.GetPresentCount() == 1);

    panel.UpdateConfig(cfg, 0);
    CHECK(panel.GetPresentCount() == 1);
    cfg.smoothingStrength = 0.70f;
    panel.UpdateConfig(cfg, 0);
    CHECK(panel.GetPresentCount() == 2);
    panel.SelectTab(wind::ConfigTab::Brush);
    CHECK(panel.GetPresentCount() == 3);

    Section("ConfigPanel::Dismiss & RecoverFromDeviceLost");
    panel.Dismiss();
    CHECK(panel.IsDismissing());
    PumpMessagesFor(260);
    CHECK(!panel.IsVisible());
    CHECK(!panel.IsDismissing());

    backdrop.Reset();
    REQUIRE(graphics.RecoverFromDeviceLost());
    REQUIRE(panel.Show(monitor, cfg, 1, 0.0f, nullptr));
    CHECK(panel.IsVisible());
    CHECK(panel.GetPresentCount() == 1);
    panel.HideImmediate();
    CHECK(!panel.IsVisible());
    return true;
}

bool TestRadialMenu(wind::GraphicsDevice& graphics, wind::RadialMenu& menu,
                    const wind::MonitorInfo& monitor)
{
    Section("RadialMenu::Initialize & OBS exclusion");
    wind::ToolType pickedTool = wind::ToolType::Lasso;
    int toolPickCount = 0;
    wind::RadialMenuCallbacks callbacks{};
    callbacks.onSelectTool = [&](wind::ToolType tool) {
        pickedTool = tool;
        ++toolPickCount;
    };
    REQUIRE(menu.Initialize(GetModuleHandleW(nullptr), &graphics, std::move(callbacks)));
    const HWND hwnd = menu.GetHwnd();
    REQUIRE(hwnd != nullptr);
    REQUIRE(IsWindow(hwnd) != FALSE);
    CHECK(!IsWindowVisible(hwnd));

    const auto style = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_STYLE));
    const auto exStyle = static_cast<DWORD>(GetWindowLongPtrW(hwnd, GWL_EXSTYLE));
    CHECK((style & WS_POPUP) != 0);
    CHECK((exStyle & WS_EX_NOACTIVATE) != 0);
    CHECK((exStyle & WS_EX_TOOLWINDOW) != 0);
    CHECK((exStyle & WS_EX_TOPMOST) != 0);
    CHECK((exStyle & WS_EX_NOREDIRECTIONBITMAP) != 0);

    DWORD affinity = 0;
    CHECK(GetWindowDisplayAffinity(hwnd, &affinity) != FALSE);
    CHECK(affinity == WDA_EXCLUDEFROMCAPTURE);

    Section("RadialMenu::Show with frosted backdrop & zero idle redraws");
    wind::CapturedFrame backdrop = CreateSyntheticFrame(graphics, monitor);
    REQUIRE(backdrop.IsValid());
    const POINT anchor{ (monitor.bounds.left + monitor.bounds.right) / 2,
                        (monitor.bounds.top + monitor.bounds.bottom) / 2 };
    wind::ToolState state{};
    wind::AppConfig cfg = wind::AppConfig::Default();
    REQUIRE(menu.Show(monitor, anchor, state, cfg, backdrop.bitmap.Get(), false));
    CHECK(menu.IsVisible());
    CHECK(!menu.IsDismissing());
    CHECK(menu.GetPresentCount() == 1);
    CHECK(menu.ContainsScreenPoint(anchor));
    CHECK(!menu.ContainsScreenPoint(POINT{ monitor.bounds.left + 2, monitor.bounds.top + 2 }));
    PumpMessagesFor(200);
    CHECK(menu.GetPresentCount() == 1);

    // Unchanged state/config must not present; changed state presents once.
    menu.UpdateState(state);
    menu.UpdateConfig(cfg);
    CHECK(menu.GetPresentCount() == 1);
    state.tool = wind::ToolType::Arrow;
    menu.UpdateState(state);
    CHECK(menu.GetPresentCount() == 2);

    Section("RadialMenu Lasso wedge: hub selection count, zero idle redraws");
    state.tool = wind::ToolType::Lasso;
    menu.UpdateState(state);
    CHECK(menu.GetPresentCount() == 3);
    state.selectedCount = 3;
    menu.UpdateState(state);
    CHECK(menu.GetPresentCount() == 4);
    menu.UpdateState(state);
    PumpMessagesFor(150);
    CHECK(menu.GetPresentCount() == 4);
    state.selectedCount = 0;
    state.tool = wind::ToolType::Arrow;
    menu.UpdateState(state);
    CHECK(menu.GetPresentCount() == 5);

    Section("RadialMenu::Dismiss & RecoverFromDeviceLost");
    menu.Dismiss();
    CHECK(menu.IsDismissing());
    // Dismissing popups must immediately become click-through so WM_SETCURSOR
    // hands the cursor back to FreezeCanvas on frame 0 of the fade-out.
    CHECK((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) != 0);
    PumpMessagesFor(200);
    CHECK(!menu.IsVisible());
    CHECK(!menu.IsDismissing());
    CHECK((GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TRANSPARENT) == 0);

    backdrop.Reset();
    REQUIRE(graphics.RecoverFromDeviceLost());
    REQUIRE(menu.Show(monitor, anchor, state, cfg, nullptr, wind::RadialTrigger::Key('Q')));
    CHECK(menu.IsVisible());
    CHECK(menu.GetPresentCount() == 1);
    // Releasing the keyboard trigger on the hub transitions cleanly to tap mode.
    CHECK(menu.NotifyTriggerKeyUp('Q'));
    CHECK(menu.IsVisible());
    menu.HideImmediate();
    CHECK(!menu.IsVisible());

    Section("RadialMenu stylus PenBarrel hold-to-flick & right-click suppression");
    toolPickCount = 0;
    pickedTool = wind::ToolType::Lasso;
    REQUIRE(menu.Show(monitor, anchor, state, cfg, nullptr, wind::RadialTrigger::PenBarrel(42u)));
    CHECK(menu.IsVisible());
    CHECK(menu.IsHoldTracking());
    CHECK(menu.IsPenHoldActive());
    CHECK(GetCapture() != hwnd); // PenBarrel never steals mouse capture
    // A promoted or stray WM_RBUTTONDOWN during a pen barrel hold must not dismiss.
    SendMessageW(hwnd, WM_RBUTTONDOWN, MK_RBUTTON, MAKELPARAM(0, 0));
    CHECK(menu.IsVisible());
    CHECK(!menu.IsDismissing());
    CHECK(menu.IsPenHoldActive());
    // Flick far above the disc (outer Pen wedge extends to infinity) and release barrel.
    const POINT farTop{ anchor.x, anchor.y - 260 };
    CHECK(menu.NotifyPenPointerUpdate(farTop, true));
    CHECK(menu.IsPenHoldActive());
    CHECK(menu.NotifyPenPointerUpdate(farTop, false));
    CHECK(toolPickCount == 1);
    CHECK(pickedTool == wind::ToolType::Pen);
    CHECK(menu.IsDismissing());
    menu.HideImmediate();

    // Quick barrel tap over the hub stays open in tap-to-click mode.
    REQUIRE(menu.Show(monitor, anchor, state, cfg, nullptr, wind::RadialTrigger::PenBarrel(43u)));
    CHECK(menu.NotifyPenPointerUpdate(anchor, false));
    CHECK(menu.IsVisible());
    CHECK(!menu.IsDismissing());
    CHECK(!menu.IsHoldTracking());
    menu.HideImmediate();

    // Pen physically leaving range mid-flick finishes the hold at the last flick point.
    toolPickCount = 0;
    pickedTool = wind::ToolType::Lasso;
    REQUIRE(menu.Show(monitor, anchor, state, cfg, nullptr, wind::RadialTrigger::PenBarrel(44u)));
    CHECK(menu.NotifyPenPointerUpdate(farTop, true));
    CHECK(menu.NotifyPenPointerLeave());
    CHECK(toolPickCount == 1);
    CHECK(pickedTool == wind::ToolType::Pen);
    CHECK(menu.IsDismissing());
    menu.HideImmediate();

    // Keyboard-triggered hold + stylus flick: when 'Q' is not physically down,
    // NotifyPenPointerUpdate detects the missed key-up and commits at the stylus point.
    toolPickCount = 0;
    pickedTool = wind::ToolType::Lasso;
    REQUIRE(menu.Show(monitor, anchor, state, cfg, nullptr, wind::RadialTrigger::Key('Q')));
    CHECK(menu.NotifyPenPointerUpdate(farTop, false));
    CHECK(toolPickCount == 1);
    CHECK(pickedTool == wind::ToolType::Pen);
    CHECK(menu.IsDismissing());
    // Shared barrel state must stay in sync across repeated open/release/dismiss
    // cycles so consecutive barrel presses never drop every other press.
    bool sharedBarrel = false;
    menu.SetSharedPenBarrelState(&sharedBarrel);
    for (int i = 0; i < 4; ++i) {
        CHECK(!sharedBarrel);
        REQUIRE(menu.Show(monitor, anchor, state, cfg, nullptr,
                          wind::RadialTrigger::PenBarrel(static_cast<UINT32>(50 + i))));
        CHECK(sharedBarrel);
        CHECK(menu.NotifyPenPointerUpdate(farTop, false));
        CHECK(!sharedBarrel);
        CHECK(menu.IsDismissing());
        menu.HideImmediate();
    }
    // Dismissing while barrel is held (tap-mode barrel toggle) must NOT clear
    // sharedBarrel so the canvas won't immediately re-open on the next frame.
    sharedBarrel = true;
    REQUIRE(menu.Show(monitor, anchor, state, cfg, nullptr, wind::RadialTrigger::TapOnly()));
    menu.Dismiss();
    CHECK(sharedBarrel);
    menu.HideImmediate();
    menu.SetSharedPenBarrelState(nullptr);
    CHECK(!menu.IsVisible());
    return true;
}

bool TestCursorArchitecture(const wind::MonitorInfo& monitor)
{
    Section("CursorManager hardware cursors & caching");
    CHECK(wind::CursorManager::Arrow() != nullptr);
    CHECK(wind::CursorManager::Hand() != nullptr);
    CHECK(wind::CursorManager::IBeam() != nullptr);
    CHECK(wind::CursorManager::NativePen() != nullptr);

    wind::CursorManager cm;
    cm.EnsureEraserCursor(16.0f, 1.0f, false);
    const HCURSOR ring1 = cm.GetEraserCursor();
    CHECK(ring1 != nullptr);
    CHECK(cm.HasHardwareEraserRing());

    // Identical parameters must reuse the exact cached HCURSOR (zero GDI churn).
    cm.EnsureEraserCursor(16.0f, 1.0f, false);
    CHECK(cm.GetEraserCursor() == ring1);

    // Switching to whole-stroke dashed mode rebuilds the hardware cursor.
    cm.EnsureEraserCursor(16.0f, 1.0f, true);
    CHECK(cm.GetEraserCursor() != nullptr);
    CHECK(cm.HasHardwareEraserRing());

    // Giant radius (> 128 px dim) cleanly falls back to dot cursor + D2D ring.
    cm.EnsureEraserCursor(80.0f, 1.0f, false);
    CHECK(cm.GetEraserCursor() != nullptr);
    CHECK(!cm.HasHardwareEraserRing());
    cm.Reset();

    Section("StrokeEngine hardware eraser ring suppresses hover dirty rects");
    wind::StrokeEngine engine;
    engine.ResetSession(400, 300, 1.0f);
    engine.SetTool(wind::ToolType::Eraser);
    engine.SetHardwareEraserRing(true);
    engine.UpdateCursor(D2D1::Point2F(100.0f, 100.0f), true);
    CHECK(!engine.HasPendingUpdate());
    engine.SetHardwareEraserRing(false);
    CHECK(engine.HasPendingUpdate());

    Section("MouseSpeedHook worker-thread lifecycle");
    wind::MouseSpeedHook hook;
    CHECK(!hook.IsRunning());
    if (hook.Enable(GetModuleHandleW(nullptr), monitor.bounds, 0.75f)) {
        CHECK(hook.IsRunning());
        hook.UpdateParams(monitor.bounds, 0.50f);
        hook.SetPenActive(true);
        hook.SetPenActive(false);
        hook.Disable();
    }
    CHECK(!hook.IsRunning());
    return true;
}

} // namespace

int main()
{
    const auto start = std::chrono::steady_clock::now();

    if (!TestDpiAwareness()) {
        std::fprintf(stderr, "SMOKE TEST FAILED: DPI awareness (%d failure(s))\n", g_failures);
        return 1;
    }

    wind::MonitorInfo monitor;
    if (!TestMonitor(monitor)) {
        std::fprintf(stderr, "SMOKE TEST FAILED: monitor lookup (%d failure(s))\n", g_failures);
        return 1;
    }

    {
        // Declaration order guarantees the canvas is destroyed before the
        // graphics device even on early exit; the explicit Shutdown() calls
        // below enforce the same order on the normal path.
        wind::GraphicsDevice graphics;
        wind::FreezeCanvas canvas;
        wind::FloatingToolbox toolbox;
        wind::RadialMenu radialMenu;
        wind::ConfigPanel configPanel;

        bool ok = TestAppConfigPersistence();
        if (ok) {
            ok = TestCursorArchitecture(monitor);
        }
        if (ok) {
            ok = TestGraphicsDevice(graphics);
        }
        if (ok) {
            ok = TestFreezeCanvas(graphics, canvas, monitor);
        }
        if (ok) {
            ok = TestFloatingToolbox(graphics, toolbox, monitor);
        }
        if (ok) {
            ok = TestRadialMenu(graphics, radialMenu, monitor);
        }
        if (ok) {
            ok = TestConfigPanel(graphics, configPanel, monitor);
        }

        Section("Shutdown (configPanel, radialMenu, toolbox & canvas before graphics)");
        configPanel.Shutdown();
        CHECK(configPanel.GetHwnd() == nullptr);
        radialMenu.Shutdown();
        CHECK(radialMenu.GetHwnd() == nullptr);
        toolbox.Shutdown();
        CHECK(toolbox.GetHwnd() == nullptr);
        canvas.Shutdown();
        CHECK(canvas.GetHwnd() == nullptr);
        CHECK(!canvas.IsActive());
        graphics.Shutdown();
        CHECK(!graphics.IsInitialized());

        if (!ok) {
            std::fprintf(stderr, "SMOKE TEST FAILED: aborted after a required check (%d failure(s))\n",
                         g_failures);
            return 1;
        }
    }

    const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - start)
                               .count();

    if (g_failures != 0) {
        std::fprintf(stderr, "SMOKE TEST FAILED: %d failure(s) in %lld ms\n", g_failures,
                     static_cast<long long>(elapsedMs));
        return 1;
    }

    std::printf("SMOKE TEST PASSED in %lld ms\n", static_cast<long long>(elapsedMs));
    return 0;
}
