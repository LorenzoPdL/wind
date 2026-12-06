#pragma once

#include <windows.h>

#include <cstdint>

namespace wind {

// Central hardware-cursor cache and Win32 window-cursor utilities.
//
// Design:
//   - Every window class registers wc.hCursor = nullptr and sets cursors
//     exclusively inside WM_SETCURSOR via live hit-testing.
//   - System shared cursors (arrow, hand, I-beam, native Windows OCR_PEN) are
//     loaded once and reused without repeated LoadCursorW/LoadImageW calls.
//   - The Eraser cursor is rendered into a 32-bit ARGB hardware HCURSOR via
//     CreateIconIndirect (outer antialiased ring + center dot, matching
//     StrokeEngine's colors and whole-stroke dashed style) up to 128x128 px.
//     That keeps eraser hover on the GPU hardware cursor plane (zero lag, zero
//     canvas Present1() calls). Sizes exceeding 128x128 px automatically fall
//     back to a small hardware center dot paired with StrokeEngine's D2D ring.
class CursorManager final {
public:
    static constexpr int kMaxHardwareEraserDim = 128;

    CursorManager() = default;
    ~CursorManager();

    CursorManager(const CursorManager&) = delete;
    CursorManager& operator=(const CursorManager&) = delete;

    // Process-shared system cursors (never destroyed).
    static HCURSOR Arrow();
    static HCURSOR Hand();
    static HCURSOR IBeam();
    static HCURSOR Move();     // IDC_SIZEALL: over / dragging a Lasso selection
    static HCURSOR SizeNWSE(); // IDC_SIZENWSE: TopLeft / BottomRight Lasso scale handle
    static HCURSOR SizeNESW(); // IDC_SIZENESW: TopRight / BottomLeft Lasso scale handle
    static HCURSOR Cross();    // IDC_CROSS: Lasso tool elsewhere on the canvas
    static HCURSOR NativePen();

    // True when the current Win32 mouse message was synthesized from pen/touch.
    static bool IsPenOrTouchMouseMessage() noexcept;

    // Toggles WS_EX_TRANSPARENT so dismissing DComp popups immediately become
    // click-through to Win32 hit-testing and WM_SETCURSOR on frame 0.
    static void SetWindowClickThrough(HWND hwnd, bool clickThrough) noexcept;

    // Ensures the cached hardware eraser cursor matches (radiusPx, dpiScale,
    // wholeStroke). Only rebuilds the HCURSOR when parameters actually change.
    void EnsureEraserCursor(float radiusPx, float dpiScale, bool wholeStroke);

    // Returns the cached eraser HCURSOR (full ARGB ring+dot if <= 128px, else
    // ARGB center dot; falls back to Arrow() if creation ever fails).
    HCURSOR GetEraserCursor() const noexcept;

    // True when GetEraserCursor() already includes the outer eraser ring on the
    // hardware cursor plane (so StrokeEngine can skip its software ring).
    bool HasHardwareEraserRing() const noexcept { return eraserHasRing_ && eraserCursor_ != nullptr; }

    // Releases owned dynamic HCURSOR resources (idempotent).
    void Reset() noexcept;

private:
    static HCURSOR CreateArgbEraserCursor(float ringRadiusPx,
                                          float dpiScale,
                                          bool wholeStroke,
                                          bool includeRing);

    HCURSOR eraserCursor_ = nullptr; // owned (DestroyIcon)
    int cachedRadiusQuarterPx_ = -1;
    int cachedScaleQuarter_ = -1;
    bool cachedWholeStroke_ = false;
    bool eraserHasRing_ = false;
};

} // namespace wind
