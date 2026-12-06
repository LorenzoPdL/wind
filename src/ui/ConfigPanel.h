#pragma once

#include "../core/AppConfig.h"
#include "../core/ComUtil.h"
#include "../core/MonitorUtil.h"
#include "../drawing/DrawingTypes.h"

#include <windows.h>

#include <d2d1_1.h>
#include <dcomp.h>
#include <dwrite.h>
#include <dxgi1_3.h>

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace wind {

class GraphicsDevice;

enum class ConfigTab : size_t {
    Brush = 0,
    Shapes = 1,
    Colors = 2,
    Hotkeys = 3,
    Overlay = 4,
};

struct ConfigPanelCallbacks {
    std::function<void(const AppConfig&)> onConfigChanged;  // Fired live while dragging/toggling
    std::function<void(const AppConfig&)> onConfigCommitted;// Fired on drag end / toggle / reset (for disk save)
    std::function<void(int)> onSelectColorSlot;             // Fired when user clicks a palette slot in Colors tab
    std::function<void()> onClosed;                         // Fired when user closes panel (X button)
    std::function<void(bool)> onCaptureInputActiveChanged;  // True while recording a hotkey or typing in a field
    std::function<void()> onCursorRefresh;
};

// macOS Liquid Glass preferences panel (376 x 436 DIP continuous squircle).
//
// * Same window contract as FloatingToolbox: excluded from capture
//   (WDA_EXCLUDEFROMCAPTURE), never activates (WS_EX_NOACTIVATE +
//   MA_NOACTIVATE), shares the process-wide GraphicsDevice.
// * Zero idle VRAM: the swap chain, baked shadow / frosted backdrop, brushes,
//   text formats and DirectComposition tree exist only while visible.
// * Event-driven: one present on Show(), afterwards only on hover, drag,
//   click, wheel, keystroke, tab switch or config update. Slide + fade run
//   inside DWM.
// * Five tabs (Brush, Shapes, Colors, Hotkeys, Overlay) edit a private
//   AppConfig copy; every edit is reported live through onConfigChanged and
//   persisted through onConfigCommitted on drag end / toggle / commit / reset.
// * Typeable readouts and the hotkey recorder never take focus: while a field
//   is being edited or a binding recorded, temporary WH_KEYBOARD_LL /
//   WH_MOUSE_LL hooks feed input to the panel and swallow it. The hooks exist
//   only for that interaction and are removed the moment it ends.
class ConfigPanel {
public:
    ConfigPanel() = default;
    ~ConfigPanel();
    ConfigPanel(const ConfigPanel&) = delete;
    ConfigPanel& operator=(const ConfigPanel&) = delete;

    bool Initialize(HINSTANCE hInstance, GraphicsDevice* graphics, ConfigPanelCallbacks callbacks);
    void Shutdown();

    // Centered desktop settings window (or anchored at `anchorTopYDip` when > 0).
    // `backdropBitmap` is optional (frozen desktop bitmap when open in freeze mode; nullptr when opened from tray).
    // When `dismissOnOutsideClick` is true (standalone tray mode), clicking outside closes the window without consuming the click.
    bool Show(const MonitorInfo& monitor,
              const AppConfig& config,
              int activeColorIndex,
              float anchorTopYDip = 0.0f,
              ID2D1Bitmap1* backdropBitmap = nullptr,
              ConfigTab initialTab = ConfigTab::Brush,
              bool dismissOnOutsideClick = false);
    void Dismiss();       // Smooth reverse scale/fade animation, then hides & frees GPU resources
    void HideImmediate(); // Immediately hides & frees GPU resources

    void UpdateConfig(const AppConfig& config, int activeColorIndex);
    void SelectTab(ConfigTab tab);

    bool IsVisible() const;
    bool IsDismissing() const;
    bool IsCapturingInput() const;                 // Typing in a field or recording a hotkey
    bool ContainsScreenPoint(POINT screenPt) const;// Inside the visible glass shell
    HWND GetHwnd() const;
    uint64_t GetPresentCount() const;

private:
    static constexpr size_t kControlCount = 85;
    static constexpr size_t kTabCount = 5;
    static constexpr size_t kHotkeyActionCount = 7;
    static constexpr size_t kHotkeySlotCount = kHotkeyActionCount * 2; // Primary + Secondary per action

    // Analytic mirror of the running DirectComposition animation, so an
    // interrupted entrance / exit reverses from its live position.
    struct Motion {
        double startSec = 0.0;
        double duration = 0.0;
        float fromScale = 1.0f;
        float toScale = 1.0f;
        float fromOpacity = 0.0f;
        float toOpacity = 0.0f;
        bool easeOut = true;
    };

    enum class DragKind { None, Control, Window };

    // Who the low-level hooks currently serve. Draining: the interaction is
    // over but a swallowed key / button release is still pending.
    enum class HookPhase { Idle, Editing, Recording, Draining };

    enum class RecordHint { None, NeedsModifier, InUseByFreeze, NoGlobalRightClick };

    struct SliderSpec {
        float* value = nullptr;
        float minValue = 0.0f;
        float maxValue = 1.0f;
        float step = 0.01f;
        int format = 0;
        bool enabled = true;
        float tickValue = -1.0f; // Hairline detent drawn on the track; outside [min, max] disables it
    };

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK KeyboardHookProc(int code, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK MouseHookProc(int code, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK OutsideDismissHookProc(int code, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool EnsureWindow();
    bool EnsureFactoryResources();
    bool CreateTextFormats();
    void ComputeLayout(const MonitorInfo& monitor, float anchorTopYDip);
    bool AllocateResources();
    void ReleaseResources();
    bool CreateGrainBrush(ID2D1DeviceContext* context);
    bool BakeGlowPreview(ID2D1DeviceContext* context);
    bool BakeShadow();
    bool BakeBackdrop(ID2D1Bitmap1* source);

    bool StartMotion(float toScale, float toOpacity, bool easeOut, bool fromCurrent);
    void CurrentMotionValues(float& scale, float& opacity) const;

    bool Render(bool commit = true);
    void DrawScene(ID2D1DeviceContext* context);
    void DrawGlass(ID2D1DeviceContext* context);
    void DrawSidebar(ID2D1DeviceContext* context);
    void DrawSidebarIcon(ID2D1DeviceContext* context, size_t tab, D2D1_POINT_2F center, const D2D1_COLOR_F& color);
    void DrawHeader(ID2D1DeviceContext* context);
    void DrawBrushTab(ID2D1DeviceContext* context);
    void DrawShapesTab(ID2D1DeviceContext* context);
    void DrawColorsTab(ID2D1DeviceContext* context);
    void DrawHotkeysTab(ID2D1DeviceContext* context);
    void DrawOverlayTab(ID2D1DeviceContext* context);

    ComPtr<IDWriteTextLayout> MakeTextLayout(const wchar_t* text, IDWriteTextFormat* format, float width,
                                             float height, DWRITE_TEXT_ALIGNMENT align, bool tabular,
                                             bool wrap) const;
    void DrawLabel(ID2D1DeviceContext* context, const wchar_t* text, IDWriteTextFormat* format,
                   const D2D1_RECT_F& rect, const D2D1_COLOR_F& color, DWRITE_TEXT_ALIGNMENT align,
                   bool tabular = false, bool wrap = false);
    void FillSquircle(ID2D1DeviceContext* context, const D2D1_RECT_F& rect, float radius, ID2D1Brush* brush);
    void DrawSquircle(ID2D1DeviceContext* context, const D2D1_RECT_F& rect, float radius, ID2D1Brush* brush,
                      float strokeWidth);
    void DrawSegmented(ID2D1DeviceContext* context, const D2D1_RECT_F& track, float radiusDip,
                       const wchar_t* const* labels, size_t count, size_t active, int firstControl,
                       IDWriteTextFormat* format);
    void DrawToggle(ID2D1DeviceContext* context, int control, const wchar_t* label, bool on);
    void DrawSlider(ID2D1DeviceContext* context, int control, const wchar_t* label);
    void DrawReadoutField(ID2D1DeviceContext* context, int control, const wchar_t* text, bool enabled);
    void DrawBindingPill(ID2D1DeviceContext* context, int slot);
    void DrawClearButton(ID2D1DeviceContext* context, int slot);
    void DrawPillButton(ID2D1DeviceContext* context, int control, const wchar_t* label);
    void DrawKnob(ID2D1DeviceContext* context, D2D1_POINT_2F center, float radius, const D2D1_COLOR_F& fill,
                  bool pressed);

    D2D1_RECT_F Px(float left, float top, float right, float bottom) const;
    D2D1_RECT_F ToggleSwitchRect(int control) const;
    D2D1_RECT_F SliderTrackRect(int control) const;
    bool GetSlider(int control, SliderSpec& out);
    bool* GetToggle(int control);
    InputBinding* GetBinding(int slot);
    bool IsControlEnabled(int control);

    int HitTest(POINT clientPt);
    bool IsPointInPanel(POINT clientPt) const;
    void SetHover(int control);
    void BeginControlDrag(int control, POINT clientPt);
    bool UpdateControlDrag(POINT clientPt);
    void EndDrag(bool commit);
    void ActivateControl(int control);
    bool HandleWheel(int control, int delta, bool shift);
    void NotifyConfig(bool commit);
    void SyncHsvFromPalette(bool force);
    void ApplyHsvToPalette();
    void FinishDismiss();

    // Typeable readouts (slider values and the #RRGGBB badge).
    bool BeginEdit(int field);
    void EndEdit(bool commit);
    void EditInsertText(const std::wstring& text);
    void EditPaste();
    bool ApplyEditValue(int field, const std::wstring& text);

    // Hotkey / mouse-button recorder.
    bool BeginRecording(int slot);
    void EndRecording();
    void OnRecordedInput(WPARAM op, LPARAM payload);

    // Low-level hook plumbing shared by both interactions.
    bool EnsureInputHooks();
    void ReleaseInputHooks();
    void RemoveInputHooks();
    void InstallOutsideDismissHook();
    void RemoveOutsideDismissHook();
    void CancelInputCapture();
    void UpdateCaptureNotification();
    bool OnKeyboardHook(WPARAM msg, const KBDLLHOOKSTRUCT& info);
    bool OnMouseHook(WPARAM msg, const MSLLHOOKSTRUCT& info);
    void PostIfDrained();

    HINSTANCE hInstance_ = nullptr;
    GraphicsDevice* graphics_ = nullptr;
    ConfigPanelCallbacks callbacks_;
    HWND hwnd_ = nullptr;
    bool classRegistered_ = false;

    bool visible_ = false;
    bool dismissing_ = false;
    bool trackingMouse_ = false;
    int hovered_ = -1;
    int pressed_ = -1;
    DragKind drag_ = DragKind::None;
    POINT dragCursorStart_{};
    POINT dragWindowStart_{};
    AppConfig dragStartConfig_{};
    AppConfig config_{};
    CaptureAffinity captureAffinity_; // showUiInCapture applied to hwnd_
    int editSlot_ = 0;
    size_t activeTab_ = 0;
    size_t smoothSource_ = 0; // 0 = Mouse, 1 = Stylus
    size_t presetTool_ = 0;
    float hue_ = 0.0f;
    float sat_ = 0.0f;
    float val_ = 1.0f;
    MonitorInfo monitor_{};
    float anchorTopYDip_ = 0.0f;
    uint64_t presentCount_ = 0;
    Motion motion_{};

    // Text entry / hotkey recording state.
    int editField_ = -1;          // Readout / hex control being typed into (-1: none)
    std::wstring editBuffer_;
    bool editSelectAll_ = false;  // Whole value selected: the first keystroke replaces it
    int recordingSlot_ = -1;      // Hotkey row being recorded (0..4, -1: none)
    RecordHint recordHint_ = RecordHint::None;
    HHOOK keyboardHook_ = nullptr;
    HHOOK mouseHook_ = nullptr;
    HHOOK outsideDismissHook_ = nullptr;
    bool dismissOnOutsideClick_ = false;
    HookPhase hookPhase_ = HookPhase::Idle;
    std::bitset<256> swallowedKeys_;  // Key-downs we ate whose key-up must be eaten too
    UINT swallowedMouseUps_ = 0;      // Same for XButton1 (1) / XButton2 (2) / Middle (4)
    bool captureNotified_ = false;
    int wheelTarget_ = -1;
    int wheelAccum_ = 0;

    // Layout in physical pixels (swap-chain coordinates unless noted).
    float scale_ = 1.0f;
    float shadowPadSide_ = 0.0f;
    float shadowPadTop_ = 0.0f;
    float shadowPadBottom_ = 0.0f;
    float panelWidth_ = 0.0f;
    float panelHeight_ = 0.0f;
    float visualRestY_ = 0.0f;
    float visualHiddenY_ = 0.0f;
    D2D1_RECT_F panelRect_{};
    std::array<D2D1_RECT_F, kControlCount> hitRects_{};
    UINT swapWidth_ = 0;
    UINT swapHeight_ = 0;
    int windowWidth_ = 0;
    int windowHeight_ = 0;
    int windowX_ = 0; // monitor-relative physical pixels
    int windowY_ = 0;

    // Process-lifetime DirectWrite / factory-scoped resources.
    ComPtr<IDWriteFactory> dwriteFactory_;
    ComPtr<IDWriteTypography> tabularTypography_;
    ComPtr<ID2D1Factory1> factory_;
    ComPtr<ID2D1StrokeStyle> roundStroke_;
    ComPtr<ID2D1StrokeStyle> dashStroke_;

    // Visible-only resources.
    ComPtr<IDWriteTextFormat> titleFormat_;
    ComPtr<IDWriteTextFormat> tabFormat_;
    ComPtr<IDWriteTextFormat> labelFormat_;
    ComPtr<IDWriteTextFormat> readoutFormat_;
    ComPtr<IDWriteTextFormat> captionFormat_;
    ComPtr<IDWriteTextFormat> miniFormat_;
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
    ComPtr<ID2D1LinearGradientBrush> rimBrush_;
    ComPtr<ID2D1GradientStopCollection> chipRimStops_;
    ComPtr<ID2D1LinearGradientBrush> chipRimBrush_;   // re-pointed per control
    ComPtr<ID2D1GradientStopCollection> svWhiteStops_;
    ComPtr<ID2D1LinearGradientBrush> svWhiteBrush_;
    ComPtr<ID2D1GradientStopCollection> svBlackStops_;
    ComPtr<ID2D1LinearGradientBrush> svBlackBrush_;
    ComPtr<ID2D1GradientStopCollection> hueStops_;
    ComPtr<ID2D1LinearGradientBrush> hueBrush_;
    ComPtr<ID2D1Bitmap1> glowPreviewBitmap_;          // Gemini activation glow, authored at 150%
    ComPtr<ID2D1Bitmap1> grainBitmap_;
    ComPtr<ID2D1BitmapBrush1> grainBrush_;
    ComPtr<ID2D1PathGeometry> panelGeometry_;
    ComPtr<ID2D1PathGeometry> panelInnerGeometry_;
    ComPtr<ID2D1PathGeometry> panelOuterGeometry_;
    ComPtr<ID2D1Bitmap1> shadowBitmap_;
    ComPtr<ID2D1Bitmap1> backdropBitmap_;
    ComPtr<IDCompositionTarget> dcompTarget_;
    ComPtr<IDCompositionVisual> rootVisual_;
    ComPtr<IDCompositionVisual> contentVisual_;
    ComPtr<IDCompositionScaleTransform> scaleTransform_;
    ComPtr<IDCompositionEffectGroup> effectGroup_;
};

} // namespace wind
