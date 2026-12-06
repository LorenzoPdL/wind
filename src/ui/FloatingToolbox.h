#pragma once

#include "../core/ComUtil.h"

#include <windows.h>

#include <d2d1_1.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_3.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>

#include "../core/AppConfig.h"
#include "../core/MonitorUtil.h"
#include "../drawing/DrawingTypes.h"

namespace wind {

class GraphicsDevice;

struct ToolboxCallbacks {
    std::function<void(ToolType)> onSelectTool;
    std::function<void(int)> onSelectColor;
    std::function<void(BrushSize)> onSelectSize;
    std::function<void()> onUndo;
    std::function<void()> onRedo;
    std::function<void()> onClear;
    // Lasso Row 2 actions.
    std::function<void()> onDuplicateSelection;
    std::function<void()> onCopySelection;
    std::function<void()> onPasteSelection;
    std::function<void()> onDeleteSelection;
    std::function<void()> onSelectAll;
    std::function<void()> onToggleConfig; // Settings (slider.horizontal.3) button
    std::function<void()> onClose;
    // Contextual Row 2 edits (toggles, opacity pill, scroll-wheel size tweaks).
    // Both fire for every discrete edit, onConfigChanged first: apply live, then
    // persist. The toolbox already shows the edit; echoing the same config back
    // through UpdateConfig() is a no-op.
    std::function<void(const AppConfig&)> onConfigChanged;
    std::function<void(const AppConfig&)> onConfigCommitted;
    std::function<void()> onCursorRefresh;
    // Forwards native Windows Ink pen updates to an active RadialMenu hold if
    // the user flicks over the dock.
    std::function<bool(POINT, bool)> onPenHoldUpdate;
    std::function<bool()> onPenHoldLeave;
    bool* sharedPenBarrelDown = nullptr;
};

// Floating two-row drawing bar pinned to the top-center of the frozen monitor.
//
// * Excluded from every capture path (WDA_EXCLUDEFROMCAPTURE): OBS never sees
//   it, the user does.
// * Never activates (WS_EX_NOACTIVATE + MA_NOACTIVATE), so clicking a tool
//   cannot steal focus from or minimize a borderless fullscreen game.
// * Shares the process-wide GraphicsDevice. Its swap chain and DirectComposition
//   visuals exist only while it is visible; hiding releases them and trims VRAM.
// * Event-driven: one present on Show(), afterwards only when hover / pressed /
//   ToolState / AppConfig actually change. Slide + fade animations run inside
//   DWM via DirectComposition, so they cost no presents and no CPU frames.
// * macOS Liquid Glass HUD: one continuous-squircle shell (16 DIP corners) of
//   fixed width holding two rows.
//     Row 1 (44 DIP): 8 tools | 5 global actions, uniform 34 x 34 DIP squircles.
//     Row 2 (42 DIP): contextual controls for the active tool (swatches, size
//       dots, style toggles, live readouts), 32 x 32 DIP squircle chips,
//       centred; size controls and readouts respond to the mouse wheel.
//   The frosted backdrop (blur + saturation of the frozen desktop behind the
//   bar), the layered elevation shadow and a 64x64 frost-grain tile are created
//   once per Show() as activation-scoped bitmaps, so re-renders never run an
//   effect graph and hiding frees them along with the swap chain.
class FloatingToolbox {
public:
    FloatingToolbox() = default;
    ~FloatingToolbox();
    FloatingToolbox(const FloatingToolbox&) = delete;
    FloatingToolbox& operator=(const FloatingToolbox&) = delete;

    bool Initialize(HINSTANCE hInstance, GraphicsDevice* graphics, ToolboxCallbacks callbacks);
    void Shutdown();

    // backdropBitmap: optional frozen desktop of `monitor` (physical pixels,
    // monitor-relative, created on the shared D2D device). When present the
    // bar shows a blurred vibrancy sample of it; otherwise a denser tint.
    bool Show(const MonitorInfo& monitor,
              const ToolState& state,
              ID2D1Bitmap1* backdropBitmap = nullptr);
    void Dismiss();        // Plays smooth ~185 ms reverse slide/fade animation, then hides & frees resources
    void HideImmediate();  // Immediately hides & frees resources (used on Shutdown or instant reset)

    void UpdateState(const ToolState& state); // Re-renders only if state changed while visible
    // Live custom palette for the swatches and the Pen / Highlighter ink
    // accents. Re-renders only if a swatch actually changed while visible.
    void UpdatePalette(const std::array<D2D1_COLOR_F, kColorPaletteCount>& palette);
    // Syncs palette + contextual toggles / sizes / opacity. Re-renders only if
    // something the bar displays changed while visible. Call before Show() so
    // Row 2 edits start from the live configuration.
    void UpdateConfig(const AppConfig& config);

    bool IsVisible() const;
    bool IsDismissing() const;
    HWND GetHwnd() const;
    // Presents issued since the most recent resource allocation in Show().
    uint64_t GetPresentCount() const;
    // Monitor-relative resting bottom edge of the bar in DIPs (top offset +
    // bar height). Valid before the first Show() (nominal layout).
    float GetBottomEdgeDip() const noexcept;
    // True when visible, not dismissing, and `screenPt` lies inside the
    // resting squircle bar.
    bool ContainsScreenPoint(POINT screenPt) const;

private:
    // Tools: Pen, Highlighter, Line, Arrow, Rectangle, Ellipse, Eraser, Lasso (ToolType order).
    static constexpr size_t kToolCount = 8;
    static constexpr size_t kSizeCount = 3;
    // Actions: Undo, Redo, Clear, Settings, Close.
    static constexpr size_t kActionCount = 5;
    static constexpr size_t kRow1Count = kToolCount + kActionCount;
    // Largest contextual row: Rectangle = 6 swatches + 3 toggles + 3 sizes.
    static constexpr size_t kMaxRow2Controls = kColorPaletteCount + 3 + kSizeCount;
    static constexpr size_t kMaxControls = kRow1Count + kMaxRow2Controls;
    static constexpr size_t kMaxRow2Dividers = 2;
    // Lasso Row 2: Clone, Copy, Paste, Delete, Select All.
    static constexpr size_t kSelectionActionCount = 5;
    // 8 tools + 5 actions + smoothing, dashed, double arrow, fill square,
    // fill circle, rounded corners, whole-stroke eraser + the Lasso actions.
    static constexpr size_t kIconCount = kToolCount + kActionCount + 7 + kSelectionActionCount;
    static_assert(kToolCount == kToolTypeCount, "one toolbox button per ToolType");

    enum class ControlKind : uint8_t {
        Tool,        // id = ToolType
        Action,      // id = 0 Undo, 1 Redo, 2 Clear, 3 Settings, 4 Close
        Color,       // id = palette index
        Size,        // id = BrushSize
        Toggle,      // id = ToggleKind
        SizeReadout, // live "6 px" pill (wheel only)
        OpacityPill, // live "35%" pill (click cycles, wheel adjusts)
        SelectionReadout, // live "3 items" pill (display only)
        SelectionAction,  // id = SelectionActionKind
    };

    enum class SelectionActionKind : uint8_t {
        Duplicate,
        Copy,
        Paste,
        Delete,
        SelectAll,
    };

    enum class ToggleKind : uint8_t {
        Smoothing,
        Dashed,
        DoubleArrow,
        Fill,
        Rounded,
        WholeStroke,
    };

    struct Control {
        ControlKind kind = ControlKind::Tool;
        uint8_t id = 0;
        D2D1_RECT_F rect{}; // hit + chip rect, swap-chain pixels
    };

    struct IconGeometry {
        ComPtr<ID2D1Geometry> stroke;  // outlined with the icon color
        ComPtr<ID2D1Geometry> fill;    // filled with the icon color * fillAlpha
        ComPtr<ID2D1Geometry> accent;  // optional ink-color accent (nib tip / underline / fill well)
        float fillAlpha = 0.0f;
        float accentWidth = 0.0f;      // accent stroke width in icon-grid units (0 = fill only)
        bool accentFilled = false;     // accent is also filled (solid nib tip)
    };

    // Analytic mirror of the DirectComposition animation currently running, so
    // an interrupted entrance/exit can be reversed from its live position.
    struct Motion {
        double startSec = 0.0;
        double duration = 0.0;
        float fromY = 0.0f;
        float toY = 0.0f;
        float fromOpacity = 0.0f;
        float toOpacity = 0.0f;
        bool easeOut = true;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool EnsureWindow();
    bool CreateIconGeometries();
    void ComputeLayout(const MonitorInfo& monitor);
    void LayoutRow2();
    bool AllocateResources();
    bool CreateTextResources();
    void ReleaseResources();
    bool BakeShadow();
    bool BakeBackdrop(ID2D1Bitmap1* source);

    bool StartMotion(float toY, float toOpacity, bool easeOut, bool fromCurrent);
    void CurrentMotionValues(float& y, float& opacity) const;

    bool Render(bool commit = true);
    void DrawIcon(ID2D1DeviceContext* context, size_t icon, D2D1_POINT_2F center, float iconDip,
                  const D2D1_COLOR_F& color, const D2D1_COLOR_F* accentColor);
    // Square controls share cached squircle geometries (34 DIP tools/actions,
    // 32 DIP Row 2 chips), drawn translated.
    void FillButtonSquircle(ID2D1DeviceContext* context, const D2D1_RECT_F& rect, const D2D1_COLOR_F& color);
    void DrawActiveChip(ID2D1DeviceContext* context, const D2D1_RECT_F& rect, float boost);
    void DrawReadout(ID2D1DeviceContext* context, const D2D1_RECT_F& hitRect, const wchar_t* text,
                     bool emphasized, bool hovered, bool pressed);
    bool CreateGrainBrush(ID2D1DeviceContext* context);

    bool IsToggleOn(ToggleKind toggle) const;
    float ActiveSizeDip() const;
    int HitTestControl(POINT clientPt) const;
    bool IsPointInPill(POINT clientPt) const;
    bool IsControlInteractive(size_t index) const;
    bool IsControlClickable(size_t index) const;
    bool IsWheelTarget(size_t index) const;
    void RefreshHoverFromCursor();
    void SetInteraction(int hovered, int pressed);
    void ActivateControl(size_t index);
    bool ApplyWheelSteps(size_t index, int steps, bool fast);
    void CommitConfig(const AppConfig& next);
    void FinishDismiss();

    HINSTANCE hInstance_ = nullptr;
    GraphicsDevice* graphics_ = nullptr;
    ToolboxCallbacks callbacks_;
    HWND hwnd_ = nullptr;
    bool classRegistered_ = false;

    bool visible_ = false;
    bool dismissing_ = false;
    bool trackingMouse_ = false;
    int hoveredIndex_ = -1;
    int pressedIndex_ = -1;
    int wheelAccum_ = 0;
    ToolState state_{};
    AppConfig config_{}; // palette always opaque
    CaptureAffinity captureAffinity_; // showUiInCapture applied to hwnd_
    MonitorInfo monitor_{};
    uint64_t presentCount_ = 0;
    Motion motion_{};

    // Layout in physical pixels (swap-chain coordinates unless noted).
    float scale_ = 1.0f;
    float shadowPadSide_ = 0.0f;   // left & right swap-chain apron
    float shadowPadTop_ = 0.0f;
    float shadowPadBottom_ = 0.0f; // fits the ambient shadow's 3-sigma + drop
    float pillHeight_ = 0.0f;      // whole bar (Row 1 + Row 2)
    float pillWidth_ = 0.0f;       // fixed by Row 1; never changes with the tool
    float row1Height_ = 0.0f;
    float row2Height_ = 0.0f;
    float buttonPx_ = 0.0f;        // Row 1 square control edge
    float chipPx_ = 0.0f;          // Row 2 square chip edge
    float readoutWidthPx_ = 0.0f;
    float readoutHeightPx_ = 0.0f; // visual pill height (hit height = chipPx_)
    float topOffset_ = 0.0f;
    float visualRestY_ = 0.0f;   // content visual offset at rest (client coords)
    float visualHiddenY_ = 0.0f; // content visual offset when slid out
    float row1Divider_ = 0.0f;
    float rowSplitY_ = 0.0f;     // horizontal hairline between the rows
    D2D1_RECT_F pillRect_{};
    std::array<Control, kMaxControls> controls_{};
    size_t controlCount_ = 0;
    std::array<float, kMaxRow2Dividers> row2Dividers_{};
    size_t row2DividerCount_ = 0;
    UINT swapWidth_ = 0;
    UINT swapHeight_ = 0;
    int windowWidth_ = 0;
    int windowHeight_ = 0;

    // Factory-scoped geometry resources (rebuilt automatically if GraphicsDevice recovers).
    ComPtr<ID2D1Factory1> iconFactory_;
    ComPtr<ID2D1StrokeStyle> strokeStyle_;
    std::array<IconGeometry, kIconCount> icons_;

    // Process-wide DirectWrite factory (CPU only) + activation-scoped format.
    ComPtr<IDWriteFactory> dwriteFactory_;
    ComPtr<IDWriteTypography> tabularTypography_;
    ComPtr<IDWriteTextFormat> readoutFormat_;

    // Visible-only GPU / composition resources.
    ComPtr<IDCompositionSurface> surface_;
    ComPtr<ID2D1Bitmap1> backBitmap_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1GradientStopCollection> glassStops_;
    ComPtr<ID2D1LinearGradientBrush> glassBrush_;          // vertical graphite tint over the backdrop
    ComPtr<ID2D1GradientStopCollection> glassOpaqueStops_;
    ComPtr<ID2D1LinearGradientBrush> glassOpaqueBrush_;    // denser tint when no backdrop exists
    ComPtr<ID2D1Bitmap1> grainBitmap_;                     // 64x64 frost micro-grain tile
    ComPtr<ID2D1BitmapBrush1> grainBrush_;                 // wraps grainBitmap_ (EXTEND_MODE_WRAP)
    ComPtr<ID2D1GradientStopCollection> sheenStops_;
    ComPtr<ID2D1LinearGradientBrush> sheenBrush_;          // top glass sheen
    ComPtr<ID2D1GradientStopCollection> rimStops_;
    ComPtr<ID2D1LinearGradientBrush> rimBrush_;            // bar specular bevel
    ComPtr<ID2D1GradientStopCollection> chipRimStops_;
    ComPtr<ID2D1LinearGradientBrush> chipRimBrush_;        // active chip inner rim (button-local)
    ComPtr<ID2D1PathGeometry> pillGeometry_;               // continuous squircle shell & single glass clip
    ComPtr<ID2D1PathGeometry> pillInnerGeometry_;          // inset -0.75 px for specular bevel
    ComPtr<ID2D1PathGeometry> pillOuterGeometry_;          // outset +0.25 px for outer dark hairline
    ComPtr<ID2D1PathGeometry> buttonGeometry_;             // 34x34 DIP squircle at the origin
    ComPtr<ID2D1PathGeometry> buttonRimGeometry_;          // inset -0.5 px chip rim at the origin
    ComPtr<ID2D1PathGeometry> chipGeometry_;               // 32x32 DIP Row 2 squircle at the origin
    ComPtr<ID2D1PathGeometry> chipRimGeometry_;            // inset -0.5 px Row 2 chip rim
    ComPtr<ID2D1PathGeometry> readoutGeometry_;            // readout capsule at the origin
    ComPtr<ID2D1Bitmap1> shadowBitmap_;                    // baked elevation shadow (swap-chain sized)
    ComPtr<ID2D1Bitmap1> backdropBitmap_;                  // baked blurred vibrancy (bar sized)
    ComPtr<IDCompositionTarget> dcompTarget_;
    ComPtr<IDCompositionVisual> rootVisual_;
    ComPtr<IDCompositionVisual> contentVisual_;
    ComPtr<IDCompositionEffectGroup> effectGroup_;
};

} // namespace wind
