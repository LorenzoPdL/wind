#pragma once

#include "../core/ComUtil.h"
#include "../core/AppConfig.h"
#include "../core/MonitorUtil.h"
#include "../drawing/DrawingTypes.h"

#include <windows.h>
#include <d2d1_1.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_3.h>

#include <array>
#include <cstdint>
#include <functional>

namespace wind {

class GraphicsDevice;

struct RadialMenuCallbacks {
    std::function<void(ToolType)> onSelectTool;
    std::function<void(int)> onSelectColor;
    std::function<void(BrushSize)> onSelectSize;
    // Mouse-wheel size edits. Both fire for every discrete edit, onConfigChanged
    // first: apply live, then persist. Echoing the same config back through
    // UpdateConfig() is a no-op.
    std::function<void(const AppConfig&)> onConfigChanged;
    std::function<void(const AppConfig&)> onConfigCommitted;
    std::function<void()> onCursorRefresh;
};

// Cursor-anchored radial quick menu in the same quiet smoked glass as the
// FloatingToolbox.
//
// * Excluded from every capture path (WDA_EXCLUDEFROMCAPTURE) and never
//   activates (WS_EX_NOACTIVATE + MA_NOACTIVATE).
// * One 224 DIP glass disc with three concentric zones:
//     outer ring (64..112 DIP)  8 tool wedges (45 deg), Pen at the top, clockwise;
//     inner ring (31..63 DIP)   6 colour swatches over the top, S / M / L
//                               size chips across the bottom;
//     hub (0..30 DIP)           hovered item name + live brush width.
// * Two input modes. Hold-and-flick (Show(..., holdToFlick = true)): the menu
//   captures the mouse while the right button is held; releasing over an item
//   picks it and dismisses (the outer wedges extend to infinity, so a quick
//   flick in a tool's direction is enough); releasing over the hub leaves the
//   menu open in tap-to-click mode. Tap-to-click: tools pick and dismiss,
//   colours and sizes pick and stay open, the hub (or a right click) closes,
//   and the wheel tunes the active brush width.
// * Event-driven: one present per Show() and afterwards only when the hovered
//   item, the ToolState or a displayed AppConfig field changes. Scale + fade
//   animations run inside DWM via DirectComposition.
// * The swap chain, baked glass layers and composition visuals exist only
//   while visible; hiding releases them and trims VRAM.
class RadialMenu {
public:
    RadialMenu() = default;
    ~RadialMenu();
    RadialMenu(const RadialMenu&) = delete;
    RadialMenu& operator=(const RadialMenu&) = delete;

    bool Initialize(HINSTANCE hInstance, GraphicsDevice* graphics, RadialMenuCallbacks callbacks);
    void Shutdown();

    // Centres the disc on `anchorScreenPt` (clamped so it stays fully inside
    // `monitor`) and plays the entrance. Calling it again while visible or
    // dismissing moves the menu and replays the entrance. backdropBitmap: the
    // optional frozen desktop of `monitor` (physical pixels, monitor-relative,
    // created on the shared D2D device) sampled once for the frosted glass.
    bool Show(const MonitorInfo& monitor,
              POINT anchorScreenPt,
              const ToolState& state,
              const AppConfig& config,
              ID2D1Bitmap1* backdropBitmap = nullptr,
              bool holdToFlick = false);
    bool Show(const MonitorInfo& monitor,
              POINT anchorScreenPt,
              const ToolState& state,
              const AppConfig& config,
              ID2D1Bitmap1* backdropBitmap,
              RadialTrigger trigger);
    // Called by the keyboard focus window on WM_KEYUP / WM_SYSKEYUP so a
    // keyboard-triggered hold-to-flick radial menu commits on release.
    bool NotifyTriggerKeyUp(UINT vk);
    // Called by sibling overlay windows (FreezeCanvas, FloatingToolbox) while
    // hold-to-flick is active and a Windows Ink pen moves outside the disc
    // (SetCapture does not capture WM_POINTER*, and a barrel+touch contact is
    // implicitly captured by FreezeCanvas).
    bool IsHoldTracking() const noexcept;
    bool IsPenHoldActive() const noexcept;
    bool NotifyPenPointerUpdate(POINT screenPt, bool barrelDown);
    bool NotifyPenPointerLeave();
    void SetSharedPenBarrelState(bool* sharedBarrelDown) noexcept;
    void Dismiss();       // ~110 ms scale-down + fade, then HideImmediate()
    void HideImmediate(); // hides and frees every GPU / composition resource

    void UpdateState(const ToolState& state);   // re-renders only on a visible change
    void UpdateConfig(const AppConfig& config); // palette + size presets

    bool IsVisible() const;
    bool IsDismissing() const;
    HWND GetHwnd() const;
    // Presents issued since the most recent resource allocation in Show().
    uint64_t GetPresentCount() const;
    // True when visible, not dismissing, and `screenPt` lies on the resting disc.
    bool ContainsScreenPoint(POINT screenPt) const;

private:
    static constexpr size_t kToolCount = 8;
    static constexpr size_t kSizeCount = 3;
    static_assert(kToolCount == kToolTypeCount, "one wedge per ToolType");

    enum class HitKind : uint8_t {
        None,
        Hub,
        Tool,  // id = ToolType
        Color, // id = palette index
        Size,  // id = BrushSize
    };

    struct Hit {
        HitKind kind = HitKind::None;
        uint8_t id = 0;
        bool operator==(const Hit&) const = default;
    };

    struct IconGeometry {
        ComPtr<ID2D1Geometry> stroke;
        ComPtr<ID2D1Geometry> fill;
        ComPtr<ID2D1Geometry> accent;
        float fillAlpha = 0.0f;
        float accentWidth = 0.0f;
        bool accentFilled = false;
    };

    // Analytic mirror of the running DirectComposition animation, so a dismiss
    // that interrupts the entrance starts from the live scale / opacity.
    struct Motion {
        double startSec = 0.0;
        double duration = 0.0;
        float fromScale = 1.0f;
        float toScale = 1.0f;
        float fromOpacity = 0.0f;
        float toOpacity = 0.0f;
        bool easeOut = true;
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool EnsureWindow();
    bool CreateIconGeometries();
    void ComputeLayout(const MonitorInfo& monitor);
    void PlaceAt(POINT anchorScreenPt);
    bool AllocateResources();
    bool BuildWedgeGeometries();
    bool CreateTextResources();
    bool CreateGrainBrush(ID2D1DeviceContext* context);
    void ReleaseResources();
    bool BakeShadow();
    bool BakeBackdrop(ID2D1Bitmap1* source);

    bool StartMotion(float fromScale, float toScale, float fromOpacity, float toOpacity, double duration,
                     bool easeOut);
    void CurrentMotionValues(float& scale, float& opacity) const;

    bool Render(bool commit = true);
    void DrawIcon(ID2D1DeviceContext* context, size_t icon, D2D1_POINT_2F center, const D2D1_COLOR_F& color,
                  const D2D1_COLOR_F* accentColor);
    void DrawRimmed(ID2D1DeviceContext* context, ID2D1Geometry* geometry, ID2D1Geometry* rim, float fillAlpha);
    void DrawHubText(ID2D1DeviceContext* context);

    D2D1_POINT_2F PolarPoint(float angleDeg, float radiusDip) const;
    Hit HitTest(POINT clientPt, bool flick) const;
    bool IsOnDisc(POINT clientPt) const;
    float ActiveSizeDip() const;
    void SetInteraction(Hit hovered, Hit pressed);
    void Activate(Hit hit, bool fromFlick);
    void FinishHoldRelease(POINT clientPt);
    bool IsHoldTriggerStillDown() const;
    bool ApplyWheelSteps(int steps, bool fast);
    void CommitConfig(const AppConfig& next);
    void TrackLeave();
    void FinishDismiss();
    bool HandlePointerMessage(UINT msg, WPARAM wParam);

    HINSTANCE hInstance_ = nullptr;
    GraphicsDevice* graphics_ = nullptr;
    RadialMenuCallbacks callbacks_;
    HWND hwnd_ = nullptr;
    bool classRegistered_ = false;

    bool visible_ = false;
    bool dismissing_ = false;
    bool holdTracking_ = false; // trigger button/key/barrel held since Show(): flick mode
    RadialTrigger holdTrigger_{};
    bool trackingMouse_ = false;
    bool penInRange_ = false;
    bool penBarrelDown_ = false;
    bool* sharedPenBarrelDown_ = nullptr;
    bool& BarrelDown() noexcept { return sharedPenBarrelDown_ ? *sharedPenBarrelDown_ : penBarrelDown_; }
    bool BarrelDown() const noexcept { return sharedPenBarrelDown_ ? *sharedPenBarrelDown_ : penBarrelDown_; }
    bool penTrackingActive_ = false; // pen has driven hover during the current hold
    UINT32 activePenId_ = 0;
    POINT lastPenScreenPt_{};
    Hit hovered_{};
    Hit pressed_{};
    int wheelAccum_ = 0;
    ToolState state_{};
    AppConfig config_{}; // palette always opaque
    CaptureAffinity captureAffinity_; // showUiInCapture applied to hwnd_
    MonitorInfo monitor_{};
    uint64_t presentCount_ = 0;
    Motion motion_{};

    // Layout in physical pixels. The disc centre sits on the pixel corner
    // (centerX_, centerY_) of the swap chain / client area.
    float scale_ = 1.0f;
    float outerRadius_ = 0.0f;
    float centerX_ = 0.0f;
    float centerY_ = 0.0f;
    UINT swapWidth_ = 0;
    UINT swapHeight_ = 0;
    int windowX_ = 0; // screen position of the window's top-left corner
    int windowY_ = 0;

    // Factory-scoped tool icons (rebuilt automatically if GraphicsDevice recovers).
    ComPtr<ID2D1Factory1> iconFactory_;
    ComPtr<ID2D1StrokeStyle> strokeStyle_;
    std::array<IconGeometry, kToolCount> icons_;

    // Process-wide DirectWrite factory (CPU only) + activation-scoped formats.
    ComPtr<IDWriteFactory> dwriteFactory_;
    ComPtr<IDWriteTypography> tabularTypography_;
    ComPtr<IDWriteTextFormat> primaryFormat_;
    ComPtr<IDWriteTextFormat> secondaryFormat_;

    // Visible-only GPU / composition resources.
    ComPtr<IDCompositionSurface> surface_;
    ComPtr<ID2D1Bitmap1> backBitmap_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1GradientStopCollection> glassStops_;
    ComPtr<ID2D1LinearGradientBrush> glassBrush_;
    ComPtr<ID2D1GradientStopCollection> glassOpaqueStops_;
    ComPtr<ID2D1LinearGradientBrush> glassOpaqueBrush_;
    ComPtr<ID2D1GradientStopCollection> sheenStops_;
    ComPtr<ID2D1LinearGradientBrush> sheenBrush_;
    ComPtr<ID2D1GradientStopCollection> rimStops_;
    ComPtr<ID2D1LinearGradientBrush> rimBrush_;       // disc specular rim
    ComPtr<ID2D1GradientStopCollection> chipRimStops_;
    ComPtr<ID2D1LinearGradientBrush> chipRimBrush_;   // active wedge / chip inner rim
    ComPtr<ID2D1Bitmap1> grainBitmap_;
    ComPtr<ID2D1BitmapBrush1> grainBrush_;
    ComPtr<ID2D1EllipseGeometry> discGeometry_;       // glass clip, shadow silhouette, hit shape
    std::array<ComPtr<ID2D1Geometry>, kToolCount> wedgeGeometry_;
    std::array<ComPtr<ID2D1Geometry>, kToolCount> wedgeRimGeometry_;
    ComPtr<ID2D1Bitmap1> shadowBitmap_;
    ComPtr<ID2D1Bitmap1> backdropBitmap_;
    ComPtr<IDCompositionTarget> dcompTarget_;
    ComPtr<IDCompositionVisual> rootVisual_;
    ComPtr<IDCompositionVisual> contentVisual_;
    ComPtr<IDCompositionScaleTransform> scaleTransform_;
    ComPtr<IDCompositionEffectGroup> effectGroup_;
};

} // namespace wind
