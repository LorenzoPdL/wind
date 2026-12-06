#pragma once

#include "../core/ComUtil.h"

#include <windows.h>

#include <d2d1_1.h>
#include <dcomp.h>
#include <dxgi1_3.h>

#include <array>
#include <cstdint>
#include <functional>
#include <vector>

#include "../core/AppConfig.h"
#include "../core/MonitorUtil.h"
#include "../core/MouseSpeedHook.h"
#include "../drawing/DrawingTypes.h"
#include "../drawing/StrokeEngine.h"
#include "../ui/CursorManager.h"
#include "ScreenCapture.h"

namespace wind {

class GraphicsDevice;

// Fullscreen, opaque, OBS-visible freeze canvas presented through
// DirectComposition. The window is created once and reused; all fullscreen
// GPU surfaces exist only between Activate() and Deactivate().
//
// Layers (bottom to top):
//   1. Frozen desktop bitmap, drawn 1:1 in physical pixels.
//   2. Cached offscreen ink layer (ID2D1BitmapRenderTarget) for Phase 4.
// Above the swap chain, a transient DirectComposition child visual carries the
// activation glow (see StartGlowAnimation()).
//
// Nothing redraws on its own: a frame is presented once on activation and
// afterwards only through PresentFull() / PresentDirtyRect(). The activation
// glow is rasterized once and animated by DWM, so it never presents.
//
// The canvas never becomes the foreground window (WS_EX_NOACTIVATE). A hidden
// keyboard window on the same thread takes foreground and focus instead and
// forwards keys to the canvas. A foreground borderless-fullscreen window makes
// FreeSync/VRR displays drop to the canvas's (near zero) present rate; see
// Activate() for the measurements.
class FreezeCanvas {
public:
    using DismissCallback = std::function<void()>;
    using StateChangedCallback = std::function<void(const ToolState&)>;
    // Takes physical screen coordinates; returns true if the point is over the
    // FloatingToolbox or the ConfigPanel.
    using PointOverUiCallback = std::function<bool(POINT)>;
    using ToggleConfigCallback = std::function<void()>;
    using RadialMenuCallback = std::function<void(POINT, RadialTrigger)>;
    using KeyUpCallback = std::function<bool(UINT)>;
    using PointerDownCallback = std::function<void()>;
    using CursorRefreshCallback = std::function<void()>;
    using PenHoldUpdateCallback = std::function<bool(POINT, bool)>;
    using PenHoldLeaveCallback = std::function<bool()>;

    FreezeCanvas() = default;
    ~FreezeCanvas();
    FreezeCanvas(const FreezeCanvas&) = delete;
    FreezeCanvas& operator=(const FreezeCanvas&) = delete;

    bool Initialize(HINSTANCE hInstance,
                    GraphicsDevice* graphics,
                    DismissCallback onDismiss,
                    StateChangedCallback onStateChanged = nullptr);
    void Shutdown();

    // Lets the scaled software cursor hand off to the native OS cursor over UI.
    void SetPointOverUiCallback(PointOverUiCallback cb);
    // Invoked by the in-freeze hotkeyToggleConfig shortcut.
    void SetToggleConfigCallback(ToggleConfigCallback cb);
    // Invoked when the user triggers the Quick Wheel action via its bound
    // mouse button or keyboard shortcut (or stylus barrel button).
    void SetRadialMenuCallback(RadialMenuCallback cb);
    // Invoked on WM_KEYUP / WM_SYSKEYUP so keyboard-triggered hold-to-flick
    // radial menus commit immediately on key release.
    void SetKeyUpCallback(KeyUpCallback cb);
    // Invoked when the user left-clicks the canvas (lets transient popups like
    // the radial menu dismiss immediately before the stroke begins).
    void SetLeftDownCallback(PointerDownCallback cb);
    // Routes non-motion cursor refreshes (tool/size/pen transitions) through
    // AppController's Z-order WM_SETCURSOR resolver.
    void SetCursorRefreshCallback(CursorRefreshCallback cb);
    // Forwards native Windows Ink pen updates to an active RadialMenu hold
    // when the stylus flicks outside the disc or is implicitly captured here.
    void SetPenHoldCallbacks(PenHoldUpdateCallback onUpdate, PenHoldLeaveCallback onLeave);
    // Shares one authoritative barrel-button state across canvas & overlay UI
    // so crossing between windows never desyncs press/release edges.
    void SetSharedPenBarrelState(bool* sharedBarrelDown) noexcept;
    // True while the ConfigPanel records a hotkey or a text field has focus:
    // in-freeze keyboard / mouse-button shortcuts are then not dispatched.
    void SetUiCapturingInput(bool capturing);

    bool Activate(const MonitorInfo& monitor, CapturedFrame&& frame);
    void Deactivate();

    bool IsActive() const;
    // True while a stroke (mouse or pen) is in progress.
    bool IsDrawing() const noexcept;
    // True while a pen hovers over or touches the canvas.
    bool IsPenOverCanvas() const noexcept;
    HWND GetHwnd() const;
    // Hidden window that holds keyboard focus while the canvas is active.
    HWND GetKeyboardHwnd() const;
    const MonitorInfo& GetActiveMonitor() const;

    // Drawing & tool controls (Phase 4)
    const ToolState& GetToolState() const noexcept;
    void SetConfig(const AppConfig& config);
    const AppConfig& GetConfig() const noexcept;
    void SetTool(ToolType tool);
    void SetColorIndex(int colorIndex);
    void SetBrushSize(BrushSize size);
    bool Undo();
    bool Redo();
    bool ClearAll();
    size_t GetStrokeCount() const noexcept;

    // Lasso selection editing (each edit is one undoable step).
    bool DuplicateSelection();
    bool CopySelection();
    bool CutSelection();
    // atCursor: centre the paste on the pointer when it is over the canvas
    // (not over overlay UI); otherwise step it off the copied position.
    bool PasteSelection(bool atCursor);
    bool DeleteSelection();
    bool SelectAllStrokes();
    // Cancels a selection drag and drops the selection; true if anything changed.
    bool ClearSelection();
    bool HasSelection() const noexcept;

    // Batched frame-throttled rendering hooks
    bool HasPendingRender() const noexcept;
    bool HasLatencyTokenHeld() const noexcept;
    bool FlushPendingRender(bool alreadyWaitedForLatency = false,
                            bool waitForLatency = true,
                            double waitMs = 0.0,
                            bool waitTimedOut = false);
    ID2D1Bitmap1* GetFrozenBitmap() const;
    ID2D1BitmapRenderTarget* GetInkTarget() const;
    HANDLE GetFrameLatencyWaitableObject() const;
    uint64_t GetPresentCount() const;

    bool PresentFull();
    bool PresentDirtyRect(const RECT& dirtyRect);

    // CPU rasterization of the bottom-edge activation glow, exposed so offline
    // previews render exactly what the canvas shows. Rows run top to bottom;
    // the last `skirt` rows sit below the monitor's bottom edge at rest and
    // only show while the glow floats up. Pixels are premultiplied BGRA whose
    // color may slightly exceed alpha, so the glow adds light like an emitter.
    struct GlowRaster {
        UINT width = 0;
        UINT height = 0;
        UINT skirt = 0;
        std::vector<uint32_t> pixels;
    };
    static GlowRaster RasterizeActivationGlow(UINT width, float dipScale, float intensity);

private:
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK KeyboardWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
    bool HandleKey(UINT msg, WPARAM wParam, LPARAM lParam);
    // Dispatch hotkeyRadialMenu / hotkeyUndo / hotkeyRedo / hotkeyClear /
    // hotkeyToggleEraser / hotkeyToggleConfig (primary & secondary binds).
    bool DispatchKeyShortcut(UINT vk, bool isRepeat);
    bool DispatchMouseShortcut(MouseBindButton button, const POINT* screenPt = nullptr);
    bool DispatchSelectionShortcut(UINT vk, UINT mods, bool isRepeat);
    bool NudgeSelection(float dxDip, float dyDip);
    // Presents the result of a selection edit and syncs cursor + UI state.
    bool FinishSelectionEdit(bool changed);
    void ToggleEraser();
    void InvokeToggleConfig();
    void InvokeRadialMenu(POINT screenPt, RadialTrigger trigger);

    bool EnsureWindow();
    bool EnsureKeyboardWindow();
    void TakeKeyboardFocus();
    void RestorePreviousFocus();
    HCURSOR GetToolCursor() const;
    // The shape the canvas shows right now (nullptr under the scaled cursor).
    HCURSOR GetCanvasCursor() const;
    void EnforceCanvasCursor() const;
    // Screen position of the pointer the user is looking at: the software
    // cursor, a hovering pen, else the OS cursor.
    POINT CurrentPointerScreenPos() const;
    D2D1_POINT_2F ScreenToCanvas(POINT screenPt) const noexcept;
    void UpdateEraserCursorAndOverlay();
    void RequestCursorRefresh() const;
    bool CreateSwapChain(UINT width, UINT height);
    bool BindComposition();
    bool CreateSwapChainBitmap();
    bool CreateInkTarget(UINT width, UINT height);
    void ReleaseFullscreenResources();

    // Activation glow: rendered once into glowSurface_, then popped up and
    // faded out by DComp animations; a one-shot timer frees it afterwards.
    bool StartGlowAnimation();
    bool RenderGlowSurface(const GlowRaster& raster);
    void ReleaseGlowResources(bool commit);

    bool WaitForFrameLatency() const;
    bool RenderLayers(const D2D1_RECT_F* clipRect);
    bool PresentInternal(const RECT* dirtyRect, bool waitForLatency = true, bool isWakePresent = false);
    bool IsDisplayIdleForHoverWake() const noexcept;
    void MaybeWakeDisplayOnHover(bool wasIdle);
    void NoteRealInput(bool markPendingForTrace) noexcept;
    void SetFrozenThreadPriority(bool elevated) noexcept;
    void StartFrameTrace();
    void DumpFrameTrace();
    void InvokeDismiss();
    void NotifyStateChanged();
    void EnsureMouseTracking();
    void ReplayMouseMoveHistory(POINT screenPt, DWORD msgTime, bool shiftHeld, bool altHeld);

    // Native Windows Ink (WM_POINTER*) pen support: sub-pixel HiMetric coords,
    // coalesced history, 1024-level pressure, flip-to-erase, barrel button, and
    // palm rejection while the stylus is in range.
    D2D1_POINT_2F PointerToCanvasPoint(const POINTER_INFO& info);
    float ExtractPenPressure(const POINTER_PEN_INFO& penInfo) const noexcept;
    void UpdatePenInvertedState(const POINTER_PEN_INFO& penInfo);
    void HandlePenBarrelPress(UINT32 pointerId, const POINTER_PEN_INFO& penInfo);
    void ResetPenState(bool cancelStroke);
    bool HandlePointerMessage(UINT msg, WPARAM wParam);

    // Scaled drawing sensitivity (AppConfig::drawingSensitivity != 1.00x).
    //   "While Drawing": hides and clips the OS cursor on WM_LBUTTONDOWN, drives
    //   a software cursor via raw mouse deltas (WM_INPUT), and restores the OS
    //   cursor on WM_LBUTTONUP.
    //   "Always" (sensitivityAlwaysWhileFrozen): installs a lightweight
    //   WH_MOUSE_LL scaler for WM_MOUSEMOVE so the real OS cursor keeps the
    //   modified speed seamlessly across the frozen canvas, floating dock, and
    //   config panel (while leaving other monitors at native 1.00x).
    // Global mouse settings are only read, never written.
    // strokeEngine_.IsDrawing() stays the source of truth for a stroke.
    bool IsScaledSensitivity() const noexcept;
    bool IsScaledHoverEnabled() const noexcept;
    bool IsPointOverUi(POINT screenPt) const;
    bool BeginScaledCursor(D2D1_POINT_2F startPt);
    void EndScaledCursor(bool warpCursor);
    void EndScaledCursorIfIdle();
    bool TryEngageScaledHoverAtCursor();
    void RefreshScaledCursorMode();
    void PinHiddenCursor();
    void HandleRawInput(HRAWINPUT input);

    HINSTANCE hInstance_ = nullptr;
    GraphicsDevice* graphics_ = nullptr;
    DismissCallback onDismiss_;
    StateChangedCallback onStateChanged_;
    PointOverUiCallback onPointOverUi_;
    ToggleConfigCallback onToggleConfig_;
    RadialMenuCallback onRadialMenu_;
    KeyUpCallback onKeyUp_;
    PointerDownCallback onLeftDown_;
    CursorRefreshCallback onCursorRefresh_;
    PenHoldUpdateCallback onPenHoldUpdate_;
    PenHoldLeaveCallback onPenHoldLeave_;
    HWND hwnd_ = nullptr;
    HWND keyboardHwnd_ = nullptr;
    HWND previousForeground_ = nullptr;
    CursorManager cursorManager_;
    bool classRegistered_ = false;
    bool keyboardClassRegistered_ = false;
    bool active_ = false;
    bool trackingMouse_ = false;
    bool latencyTokenHeld_ = false;
    bool boostedThreadPriority_ = false;
    int64_t lastInputQpc_ = 0;
    int64_t lastPresentQpc_ = 0;
    D2D1_POINT_2F lastPointerPos_{};
    DWORD mouseStrokeStartTime_ = 0;
    DWORD lastMouseMoveTime_ = 0;
    POINT lastMouseMoveScreenPt_{};
    bool hasMouseMoveBaseline_ = false;
    bool mouseMoveBaselineMatched_ = false;

    // Scaled-sensitivity cursor state: dedicated worker-thread WH_MOUSE_LL for
    // "Always" mode, and raw-input software cursor fallback / "While Drawing".
    MouseSpeedHook speedHook_;
    bool scaledCursorActive_ = false;
    bool scaledCursorHandoffPending_ = false;
    bool rawInputRegistered_ = false;
    D2D1_POINT_2F virtualPos_{}; // canvas physical pixels, sub-pixel precise
    float winSpeedScale_ = 1.0f; // Windows pointer-speed multiplier latched on engage
    RECT clipRect_{};            // 1x1 screen rect under virtualPos_ the hidden OS cursor is clipped to
    ULONGLONG lastClipCheckTick_ = 0;
    // An absolute pointer (tablet, RDP, VM) was seen: no scaled hover until a
    // relative mouse delta arrives again, so engage / exit never thrashes.
    bool absolutePointerSeen_ = false;

    // In-freeze shortcuts.
    bool uiCapturingInput_ = false;
    ToolType lastNonEraserTool_ = ToolType::Pen;
    UINT swallowedButtonUps_ = 0; // bit per MouseBindButton whose button-down was consumed

    // Native Windows Ink pen state.
    bool penInRange_ = false;
    bool penCursorSuppressed_ = false; // true after pen activity until real mouse input wakes OS cursor
    UINT32 activePenId_ = 0;
    bool penInvertedEraser_ = false;
    ToolType penPreInvertedTool_ = ToolType::Pen;
    bool penBarrelDown_ = false;
    bool* sharedPenBarrelDown_ = nullptr;
    bool& BarrelDown() noexcept { return sharedPenBarrelDown_ ? *sharedPenBarrelDown_ : penBarrelDown_; }
    bool BarrelDown() const noexcept { return sharedPenBarrelDown_ ? *sharedPenBarrelDown_ : penBarrelDown_; }
    HANDLE cachedPenDevice_ = nullptr;
    RECT cachedPenDevRect_{};
    RECT cachedPenDispRect_{};
    bool cachedPenRectsValid_ = false;

    MonitorInfo activeMonitor_{};
    CapturedFrame frozenFrame_;
    AppConfig config_{};
    StrokeEngine strokeEngine_;
    UINT width_ = 0;
    UINT height_ = 0;
    uint64_t presentCount_ = 0;

    // Fullscreen resources: allocated in Activate(), released in Deactivate().
    ComPtr<IDXGISwapChain1> swapChain_;
    UniqueHandle frameLatencyWaitable_;
    ComPtr<IDCompositionTarget> dcompTarget_;
    ComPtr<IDCompositionVisual> rootVisual_;
    ComPtr<IDCompositionEffectGroup> dcompEffectGroup_;
    ComPtr<IDCompositionColorMatrixEffect> dcompColorEffect_;
    ComPtr<ID2D1Bitmap1> swapChainBitmap_;
    ComPtr<ID2D1BitmapRenderTarget> inkTarget_;

    // Opt-in frame timing trace (enabled only when WIND_FRAME_TRACE=1).
    struct FrameTraceRecord {
        uint64_t presentIdx = 0;
        double idleGapMs = 0.0;
        double firstQueueMs = 0.0;
        double inputAgeMs = 0.0;
        double waitMs = 0.0;
        double flushMs = 0.0;
        double renderMs = 0.0;
        double presentMs = 0.0;
        double gpuDoneMs = -1.0;
        double dwmRefreshMs = 0.0;
        int64_t dwmDeltaRefresh = 0;
        int64_t dwmDeltaFrame = 0;
        UINT dxgiSyncRefresh = 0;
        UINT dxgiPresentCount = 0;
        LONG dirtyW = 0;
        LONG dirtyH = 0;
        bool waitTimedOut = false;
        bool fullRedraw = false;
        bool wakePresent = false;
    };
    bool frameTraceEnabled_ = false;
    std::string traceAdapterAscii_;
    bool traceOutputMatched_ = false;
    std::vector<FrameTraceRecord> frameTrace_;
    size_t traceWriteIndex_ = 0;
    size_t traceCount_ = 0;
    bool traceHasPendingInput_ = false;
    int64_t traceFirstInputQpc_ = 0;
    double traceFirstInputQueueMs_ = 0.0;
    double tracePendingWaitMs_ = 0.0;
    bool tracePendingWaitTimedOut_ = false;
    double tracePendingFlushMs_ = 0.0;
    uint64_t tracePrevDwmRefresh_ = 0;
    uint64_t tracePrevDwmFrame_ = 0;
    bool tracePrevDwmValid_ = false;
    ComPtr<ID3D11Query> traceGpuQuery_;
    int64_t traceGpuQueryIssueQpc_ = 0;
    bool traceGpuQueryPending_ = false;

    // Activation glow, alive only for ~0.82 s after Activate() or a glow
    // config change; then released so nothing stays in VRAM while frozen.
    ComPtr<IDCompositionVisual> glowVisual_;
    ComPtr<IDCompositionSurface> glowSurface_;
    ComPtr<IDCompositionEffectGroup> glowEffectGroup_;
    ComPtr<IDCompositionScaleTransform> glowScale_;
    UINT glowSurfaceHeight_ = 0;
    bool glowTimerArmed_ = false;
};

} // namespace wind
