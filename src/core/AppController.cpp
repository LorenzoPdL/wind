#include "core/AppController.h"

#include "graphics/ScreenCapture.h"

#include <shellapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <utility>
#include <vector>

namespace wind {

namespace {

constexpr wchar_t kWindowClassName[] = L"WindFreezeDrawControllerWindow";
constexpr wchar_t kAppTitle[] = L"Wind Freeze Draw";

constexpr UINT kTrayIconId = 1;
constexpr int kTrayIconSize = 32;
constexpr UINT kTrayCallbackMessage = WM_APP + 1;
constexpr UINT kDismissFreezeMessage = WM_APP + 2;
constexpr UINT kToggleFreezeMessage = WM_APP + 3;

constexpr int kHotkeyBaseId = 0x5749; // Application hotkey ids must be in [0x0000, 0xBFFF].
constexpr int kEscapeHotkeyId = 0x5760;
constexpr wchar_t kPrimaryHotkeyLabel[] = L"Alt + `";
constexpr wchar_t kFallbackHotkeyLabel[] = L"F9";
constexpr wchar_t kNoHotkeyLabel[] = L"Unavailable";

constexpr UINT kCmdToggleFreeze = 1001;
constexpr UINT kCmdSettings = 1002;
constexpr UINT kCmdHotkeys = 1003;
constexpr UINT kCmdHotkeyInfo = 1004;
constexpr UINT kCmdExit = 1005;

// Activation chosen from the tray menu is deferred briefly so the menu's
// fade-out animation is gone before the screen is captured.
constexpr UINT_PTR kDeferredActivateTimerId = 1;
constexpr UINT_PTR kDeferredSaveConfigTimerId = 2;
constexpr UINT kMenuDismissDelayMs = 200;
constexpr UINT kSaveConfigDebounceMs = 400;

template <size_t N>
void CopyTruncated(wchar_t (&destination)[N], const wchar_t* source)
{
    wcsncpy_s(destination, N, (source != nullptr) ? source : L"", _TRUNCATE);
}

NOTIFYICONDATAW MakeNotifyIconData(HWND hwnd)
{
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = hwnd;
    data.uID = kTrayIconId;
    return data;
}

// ----------------------------------------------------------------------------
// Procedural tray icon: a cyan-to-blue "frozen frame" ring on a dark plate with
// a white pen stroke and cyan nib. Rendered analytically with anti-aliasing so
// no .ico resource is needed.
// ----------------------------------------------------------------------------

struct Rgba {
    float r = 0.0f;
    float g = 0.0f;
    float b = 0.0f;
    float a = 0.0f;
};

float Clamp01(float value)
{
    return std::clamp(value, 0.0f, 1.0f);
}

float Lerp(float from, float to, float t)
{
    return from + (to - from) * t;
}

// Signed distance from (px, py) to a rounded square centered on the origin.
float RoundedSquareDistance(float px, float py, float halfExtent, float radius)
{
    const float qx = std::fabs(px) - halfExtent + radius;
    const float qy = std::fabs(py) - halfExtent + radius;
    const float outside = std::hypot(std::max(qx, 0.0f), std::max(qy, 0.0f));
    const float inside = std::min(std::max(qx, qy), 0.0f);
    return outside + inside - radius;
}

// Unsigned distance from (px, py) to the segment a-b.
float SegmentDistance(float px, float py, float ax, float ay, float bx, float by)
{
    const float abx = bx - ax;
    const float aby = by - ay;
    const float apx = px - ax;
    const float apy = py - ay;
    const float t = Clamp01((apx * abx + apy * aby) / (abx * abx + aby * aby));
    return std::hypot(apx - abx * t, apy - aby * t);
}

// Straight-alpha "source over" composite.
void BlendOver(Rgba& dst, const Rgba& src, float coverage)
{
    const float srcA = src.a * Clamp01(coverage);
    if (srcA <= 0.0f) {
        return;
    }
    const float keep = dst.a * (1.0f - srcA);
    const float outA = srcA + keep;
    dst.r = (src.r * srcA + dst.r * keep) / outA;
    dst.g = (src.g * srcA + dst.g * keep) / outA;
    dst.b = (src.b * srcA + dst.b * keep) / outA;
    dst.a = outA;
}

std::uint32_t ToChannel(float value)
{
    return static_cast<std::uint32_t>(Clamp01(value) * 255.0f + 0.5f);
}

std::uint32_t PackArgb(const Rgba& color)
{
    if (color.a <= 0.0f) {
        return 0;
    }
    return (ToChannel(color.a) << 24) | (ToChannel(color.r) << 16) | (ToChannel(color.g) << 8) |
           ToChannel(color.b);
}

Rgba ShadeTrayIconPixel(float ux, float uy, float pixelsPerUnit)
{
    // ux/uy are in a 32-unit design space; distances are converted to pixels
    // for one-pixel-wide anti-aliased edges at any icon size.
    const auto coverage = [pixelsPerUnit](float distanceUnits) {
        return Clamp01(0.5f - distanceUnits * pixelsPerUnit);
    };

    constexpr Rgba kPlate{0.059f, 0.090f, 0.165f, 0.92f};
    constexpr Rgba kCyan{0.133f, 0.827f, 0.933f, 1.0f};
    constexpr Rgba kBlue{0.231f, 0.510f, 0.965f, 1.0f};
    constexpr Rgba kPen{0.973f, 0.980f, 0.988f, 1.0f};

    Rgba pixel{};
    const float cx = ux - 16.0f;
    const float cy = uy - 16.0f;

    // Dark plate (contrast on light and dark taskbars).
    BlendOver(pixel, kPlate, coverage(RoundedSquareDistance(cx, cy, 14.5f, 6.5f)));

    // Frozen-frame ring with a diagonal cyan -> blue gradient.
    const float t = Clamp01((ux + uy) / 64.0f);
    const Rgba ring{Lerp(kCyan.r, kBlue.r, t), Lerp(kCyan.g, kBlue.g, t), Lerp(kCyan.b, kBlue.b, t), 1.0f};
    const float ringDistance = std::fabs(RoundedSquareDistance(cx, cy, 13.0f, 5.5f)) - 1.5f;
    BlendOver(pixel, ring, coverage(ringDistance));

    // Pen body.
    BlendOver(pixel, kPen, coverage(SegmentDistance(ux, uy, 10.5f, 21.5f, 21.5f, 10.5f) - 1.8f));

    // Pen nib.
    BlendOver(pixel, kCyan, coverage(std::hypot(ux - 9.8f, uy - 22.2f) - 1.6f));

    return pixel;
}

UniqueHIcon CreateTrayIconImage(int size)
{
    BITMAPV5HEADER header{};
    header.bV5Size = sizeof(header);
    header.bV5Width = size;
    header.bV5Height = -size; // top-down
    header.bV5Planes = 1;
    header.bV5BitCount = 32;
    header.bV5Compression = BI_BITFIELDS;
    header.bV5RedMask = 0x00FF0000;
    header.bV5GreenMask = 0x0000FF00;
    header.bV5BlueMask = 0x000000FF;
    header.bV5AlphaMask = 0xFF000000;

    void* bits = nullptr;
    UniqueHBitmap colorBitmap;
    {
        ScopedWindowDc screenDc(nullptr);
        colorBitmap.Reset(CreateDIBSection(screenDc.Get(), reinterpret_cast<const BITMAPINFO*>(&header),
                                           DIB_RGB_COLORS, &bits, nullptr, 0));
    }
    if (!colorBitmap || bits == nullptr) {
        DebugLog(L"CreateDIBSection failed for tray icon");
        return {};
    }

    auto* pixels = static_cast<std::uint32_t*>(bits);
    const float unitsPerPixel = 32.0f / static_cast<float>(size);
    const float pixelsPerUnit = static_cast<float>(size) / 32.0f;
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const float ux = (static_cast<float>(x) + 0.5f) * unitsPerPixel;
            const float uy = (static_cast<float>(y) + 0.5f) * unitsPerPixel;
            const size_t index = static_cast<size_t>(y) * static_cast<size_t>(size) + static_cast<size_t>(x);
            pixels[index] = PackArgb(ShadeTrayIconPixel(ux, uy, pixelsPerUnit));
        }
    }
    GdiFlush();

    // An all-zero AND mask lets the color bitmap's alpha channel drive transparency.
    const size_t maskStride = static_cast<size_t>((size + 15) / 16) * 2;
    std::vector<BYTE> maskBits(maskStride * static_cast<size_t>(size), 0);
    UniqueHBitmap maskBitmap(CreateBitmap(size, size, 1, 1, maskBits.data()));
    if (!maskBitmap) {
        DebugLog(L"CreateBitmap failed for tray icon mask");
        return {};
    }

    ICONINFO iconInfo{};
    iconInfo.fIcon = TRUE;
    iconInfo.hbmMask = maskBitmap.Get();
    iconInfo.hbmColor = colorBitmap.Get();
    UniqueHIcon icon(CreateIconIndirect(&iconInfo)); // Copies both bitmaps.
    if (!icon) {
        DebugLogHr(L"CreateIconIndirect", HRESULT_FROM_WIN32(GetLastError()));
    }
    return icon;
}

} // namespace

// ============================================================================
// Lifetime
// ============================================================================

AppController::~AppController()
{
    Shutdown();
}

bool AppController::Initialize(HINSTANCE hInstance)
{
    if (hwnd_ != nullptr) {
        return true;
    }
    hInstance_ = hInstance;

    if (!CreateControllerWindow()) {
        Shutdown();
        return false;
    }

    // Load saved user preferences (falls back cleanly to Apple defaults if absent).
    config_ = AppConfig::Default();
    LoadConfig(config_);
    config_.Sanitize();

    // A GPU failure here is not fatal: activation retries via RecoverFromDeviceLost().
    graphicsStarted_ = true;
    if (!graphics_.Initialize()) {
        DebugLog(L"GraphicsDevice::Initialize failed; will retry on first activation");
    }

    canvasInitialized_ = canvas_.Initialize(
        hInstance_,
        &graphics_,
        [this] {
            // Invoked from inside the canvas's window procedure (Esc / WM_CLOSE / WM_DISPLAYCHANGE).
            // Tag with the current activation generation so stale queued dismisses are ignored.
            const auto gen = static_cast<WPARAM>(activationGeneration_);
            if (hwnd_ == nullptr || !PostMessageW(hwnd_, kDismissFreezeMessage, gen, 0)) {
                DeactivateFreeze();
            }
        },
        [this](const ToolState& state) {
            if (toolboxInitialized_) {
                ToolState synced = state;
                synced.configOpen = IsConfigPanelOpen();
                toolbox_.UpdateState(synced);
            }
            if (radialMenuInitialized_ && radialMenu_.IsVisible()) {
                radialMenu_.UpdateState(state);
            }
            if (configPanelInitialized_ && configPanel_.IsVisible()) {
                configPanel_.UpdateConfig(config_, state.colorIndex);
            }
        });
    if (!canvasInitialized_) {
        DebugLog(L"FreezeCanvas::Initialize failed");
        canvas_.Shutdown();
        Shutdown();
        return false;
    }
    canvas_.SetConfig(config_);
    canvas_.SetPointOverUiCallback([this](POINT screenPt) { return IsPointOverOverlayUi(screenPt); });
    canvas_.SetToggleConfigCallback([this] { ToggleConfigPanel(false, ConfigTab::Brush); });
    canvas_.SetRadialMenuCallback([this](POINT screenPt, RadialTrigger trigger) {
        if (!radialMenuInitialized_ || !IsFreezeActive()) {
            return;
        }
        if (IsConfigPanelOpen()) {
            configPanel_.Dismiss();
            SyncToolboxState();
        }
        if (radialMenu_.IsVisible() && !radialMenu_.IsDismissing()) {
            radialMenu_.Dismiss();
            return;
        }
        if (radialMenu_.GetHwnd() != nullptr && canvas_.GetHwnd() != nullptr) {
            SetWindowLongPtrW(radialMenu_.GetHwnd(), GWLP_HWNDPARENT,
                              reinterpret_cast<LONG_PTR>(canvas_.GetHwnd()));
        }
        radialMenu_.Show(canvas_.GetActiveMonitor(), screenPt, canvas_.GetToolState(), config_,
                         canvas_.GetFrozenBitmap(), trigger);
    });
    canvas_.SetKeyUpCallback([this](UINT vk) {
        return radialMenuInitialized_ && radialMenu_.NotifyTriggerKeyUp(vk);
    });
    canvas_.SetLeftDownCallback([this] {
        if (radialMenuInitialized_ && radialMenu_.IsVisible() && !radialMenu_.IsDismissing()) {
            radialMenu_.Dismiss();
        }
        if (IsConfigPanelOpen()) {
            configPanel_.Dismiss();
            SyncToolboxState();
        }
    });
    canvas_.SetCursorRefreshCallback([this] { RefreshCursor(); });
    canvas_.SetPenHoldCallbacks(
        [this](POINT screenPt, bool barrelDown) {
            return radialMenuInitialized_ && radialMenu_.NotifyPenPointerUpdate(screenPt, barrelDown);
        },
        [this]() {
            return radialMenuInitialized_ && radialMenu_.NotifyPenPointerLeave();
        });
    canvas_.SetSharedPenBarrelState(&penBarrelDown_);

    ToolboxCallbacks toolboxCallbacks{};
    toolboxCallbacks.onSelectTool = [this](ToolType tool) {
        if (canvasInitialized_) {
            canvas_.SetTool(tool);
        }
    };
    toolboxCallbacks.onSelectColor = [this](int colorIndex) {
        if (canvasInitialized_) {
            canvas_.SetColorIndex(colorIndex);
        }
    };
    toolboxCallbacks.onSelectSize = [this](BrushSize size) {
        if (canvasInitialized_) {
            canvas_.SetBrushSize(size);
        }
    };
    toolboxCallbacks.onUndo = [this] {
        if (canvasInitialized_) {
            canvas_.Undo();
        }
    };
    toolboxCallbacks.onRedo = [this] {
        if (canvasInitialized_) {
            canvas_.Redo();
        }
    };
    toolboxCallbacks.onClear = [this] {
        if (canvasInitialized_) {
            canvas_.ClearAll();
        }
    };
    toolboxCallbacks.onDuplicateSelection = [this] {
        if (canvasInitialized_) {
            canvas_.DuplicateSelection();
        }
    };
    toolboxCallbacks.onCopySelection = [this] {
        if (canvasInitialized_) {
            canvas_.CopySelection();
        }
    };
    toolboxCallbacks.onPasteSelection = [this] {
        if (canvasInitialized_) {
            canvas_.PasteSelection(/*atCursor=*/false); // the cursor is on the toolbox
        }
    };
    toolboxCallbacks.onDeleteSelection = [this] {
        if (canvasInitialized_) {
            canvas_.DeleteSelection();
        }
    };
    toolboxCallbacks.onSelectAll = [this] {
        if (canvasInitialized_) {
            canvas_.SelectAllStrokes();
        }
    };
    toolboxCallbacks.onToggleConfig = [this] { ToggleConfigPanel(false, ConfigTab::Brush); };
    toolboxCallbacks.onConfigChanged = [this](const AppConfig& updated) {
        ApplyConfig(updated, false);
    };
    toolboxCallbacks.onConfigCommitted = [this](const AppConfig& updated) {
        ApplyConfig(updated, true);
    };
    toolboxCallbacks.onCursorRefresh = [this] { RefreshCursor(); };
    toolboxCallbacks.onPenHoldUpdate = [this](POINT screenPt, bool barrelDown) {
        return radialMenuInitialized_ && radialMenu_.NotifyPenPointerUpdate(screenPt, barrelDown);
    };
    toolboxCallbacks.onPenHoldLeave = [this]() {
        return radialMenuInitialized_ && radialMenu_.NotifyPenPointerLeave();
    };
    toolboxCallbacks.sharedPenBarrelDown = &penBarrelDown_;
    toolboxCallbacks.onClose = [this] { DeactivateFreeze(); };

    toolboxInitialized_ = toolbox_.Initialize(hInstance_, &graphics_, std::move(toolboxCallbacks));
    if (!toolboxInitialized_) {
        DebugLog(L"FloatingToolbox::Initialize failed; continuing without floating toolbar");
    } else {
        toolbox_.UpdateConfig(config_);
        if (toolbox_.GetHwnd() != nullptr && canvas_.GetHwnd() != nullptr) {
            // Own the floating toolbox by the canvas so clicking/drawing on the
            // canvas can never raise it above the toolbar in the topmost Z-order.
            SetWindowLongPtrW(toolbox_.GetHwnd(), GWLP_HWNDPARENT,
                              reinterpret_cast<LONG_PTR>(canvas_.GetHwnd()));
        }
    }

    RadialMenuCallbacks radialCallbacks{};
    radialCallbacks.onSelectTool = [this](ToolType tool) {
        if (canvasInitialized_) {
            canvas_.SetTool(tool);
        }
    };
    radialCallbacks.onSelectColor = [this](int colorIndex) {
        if (canvasInitialized_) {
            canvas_.SetColorIndex(colorIndex);
        }
    };
    radialCallbacks.onSelectSize = [this](BrushSize size) {
        if (canvasInitialized_) {
            canvas_.SetBrushSize(size);
        }
    };
    radialCallbacks.onConfigChanged = [this](const AppConfig& updated) {
        ApplyConfig(updated, false);
    };
    radialCallbacks.onConfigCommitted = [this](const AppConfig& updated) {
        ApplyConfig(updated, true);
    };
    radialCallbacks.onCursorRefresh = [this] { RefreshCursor(); };
    radialMenuInitialized_ = radialMenu_.Initialize(hInstance_, &graphics_, std::move(radialCallbacks));
    if (!radialMenuInitialized_) {
        DebugLog(L"RadialMenu::Initialize failed; continuing without cursor radial menu");
    } else {
        radialMenu_.SetSharedPenBarrelState(&penBarrelDown_);
        if (radialMenu_.GetHwnd() != nullptr && canvas_.GetHwnd() != nullptr) {
            SetWindowLongPtrW(radialMenu_.GetHwnd(), GWLP_HWNDPARENT,
                              reinterpret_cast<LONG_PTR>(canvas_.GetHwnd()));
        }
    }

    ConfigPanelCallbacks panelCallbacks{};
    panelCallbacks.onConfigChanged = [this](const AppConfig& updated) {
        ApplyConfig(updated, false);
    };
    panelCallbacks.onConfigCommitted = [this](const AppConfig& updated) {
        ApplyConfig(updated, true);
    };
    panelCallbacks.onCursorRefresh = [this] { RefreshCursor(); };
    panelCallbacks.onSelectColorSlot = [this](int slot) {
        if (canvasInitialized_) {
            canvas_.SetColorIndex(slot);
        }
    };
    panelCallbacks.onCaptureInputActiveChanged = [this](bool capturing) {
        if (uiCapturingInput_ == capturing) {
            return;
        }
        uiCapturingInput_ = capturing;
        if (canvasInitialized_) {
            canvas_.SetUiCapturingInput(capturing);
        }
        if (capturing) {
            // Suspend global shortcuts while typing in a field or recording a
            // hotkey so Alt+` or Esc can be captured/canceled cleanly.
            UnregisterGlobalHotkey();
            UnregisterEscapeHotkey();
        } else if (!shuttingDown_) {
            RegisterGlobalHotkey();
            if (IsFreezeActive()) {
                RegisterEscapeHotkey();
            }
            UpdateTrayTooltip();
        }
    };
    panelCallbacks.onClosed = [this] { SyncToolboxState(); };

    configPanelInitialized_ = configPanel_.Initialize(hInstance_, &graphics_, std::move(panelCallbacks));
    if (!configPanelInitialized_) {
        DebugLog(L"ConfigPanel::Initialize failed; continuing without configuration panel");
    }

    RegisterGlobalHotkey();

    if (!AddTrayIcon()) {
        // Explorer may not be running yet; TaskbarCreated will trigger a retry.
        DebugLog(L"Tray icon not added; waiting for TaskbarCreated");
    }
    return true;
}

void AppController::Shutdown()
{
    if (shuttingDown_) {
        return;
    }
    shuttingDown_ = true;

    if (hwnd_ != nullptr) {
        KillTimer(hwnd_, kDeferredActivateTimerId);
    }
    FlushPendingConfigSave();
    if (configPanelInitialized_) {
        configPanel_.HideImmediate();
    }
    if (radialMenuInitialized_) {
        radialMenu_.HideImmediate();
    }
    if (toolboxInitialized_) {
        toolbox_.HideImmediate();
    }
    if (canvasInitialized_ && canvas_.IsActive()) {
        canvas_.Deactivate();
    }

    UnregisterEscapeHotkey();
    UnregisterGlobalHotkey();
    RemoveTrayIcon();

    if (configPanelInitialized_) {
        configPanel_.Shutdown();
        configPanelInitialized_ = false;
    }
    if (radialMenuInitialized_) {
        radialMenu_.Shutdown();
        radialMenuInitialized_ = false;
    }
    if (toolboxInitialized_) {
        toolbox_.Shutdown();
        toolboxInitialized_ = false;
    }
    if (canvasInitialized_) {
        canvas_.Shutdown();
        canvasInitialized_ = false;
    }
    if (graphicsStarted_) {
        graphics_.Shutdown();
        graphicsStarted_ = false;
    }

    DestroyControllerWindow();
    trayIcon_.Reset();

    if (classRegistered_) {
        UnregisterClassW(kWindowClassName, hInstance_);
        classRegistered_ = false;
    }
}

// ============================================================================
// Freeze mode
// ============================================================================

bool AppController::IsFreezeActive() const
{
    return canvasInitialized_ && canvas_.IsActive();
}

bool AppController::HasPendingCanvasRender() const
{
    return canvasInitialized_ && canvas_.HasPendingRender();
}

bool AppController::HasLatencyTokenHeld() const
{
    return canvasInitialized_ && canvas_.HasLatencyTokenHeld();
}

HANDLE AppController::GetFrameLatencyWaitableObject() const
{
    return canvasInitialized_ ? canvas_.GetFrameLatencyWaitableObject() : nullptr;
}

void AppController::FlushPendingCanvasRender(bool alreadyWaitedForLatency,
                                             bool waitForLatency,
                                             double waitMs,
                                             bool waitTimedOut)
{
    if (canvasInitialized_) {
        canvas_.FlushPendingRender(alreadyWaitedForLatency, waitForLatency, waitMs, waitTimedOut);
    }
}

bool AppController::NeedsDeviceRecovery() const
{
    if (!graphics_.IsInitialized() || graphics_.GetD3DDevice() == nullptr) {
        return true;
    }
    return FAILED(graphics_.GetD3DDevice()->GetDeviceRemovedReason());
}

void AppController::ActivateFreeze()
{
    if (shuttingDown_ || !canvasInitialized_) {
        return;
    }
    if (canvas_.IsActive()) {
        DeactivateFreeze();
        return;
    }
    if (hwnd_ != nullptr) {
        KillTimer(hwnd_, kDeferredActivateTimerId);
    }
    FlushPendingConfigSave();

    const MonitorInfo monitor = GetMonitorAtCursor();
    if (!monitor.IsValid()) {
        DebugLog(L"ActivateFreeze: no valid monitor under the cursor");
        ShowTrayNotification(kAppTitle, L"Could not find the monitor under the cursor.");
        return;
    }

    if (configPanelInitialized_ && (configPanel_.IsVisible() || configPanel_.IsDismissing())) {
        configPanel_.HideImmediate();
    }
    if (radialMenuInitialized_ && (radialMenu_.IsVisible() || radialMenu_.IsDismissing())) {
        radialMenu_.HideImmediate();
    }
    if (toolboxInitialized_ && (toolbox_.IsVisible() || toolbox_.IsDismissing())) {
        toolbox_.HideImmediate();
    }

    if (NeedsDeviceRecovery()) {
        DebugLog(L"ActivateFreeze: graphics device needs initialization/recovery");
        if (!graphics_.RecoverFromDeviceLost()) {
            DebugLog(L"ActivateFreeze: GraphicsDevice::RecoverFromDeviceLost failed");
            ShowTrayNotification(kAppTitle, L"Graphics device is unavailable. Please try again.");
            UpdateTrayTooltip();
            return;
        }
    }

    // Capture strictly before any overlay window becomes visible.
    CapturedFrame frame = ScreenCapture::CaptureMonitor(graphics_, monitor);
    if (!frame.IsValid() && NeedsDeviceRecovery()) {
        DebugLog(L"ActivateFreeze: device lost during capture; recovering and retrying once");
        if (graphics_.RecoverFromDeviceLost()) {
            frame = ScreenCapture::CaptureMonitor(graphics_, monitor);
        }
    }
    if (!frame.IsValid()) {
        DebugLog(L"ActivateFreeze: capture failed");
        ShowTrayNotification(kAppTitle, L"Could not capture the screen. Please try again.");
        UpdateTrayTooltip();
        return;
    }

    ++activationGeneration_;
    if (!canvas_.Activate(monitor, std::move(frame))) {
        canvas_.Deactivate(); // Release anything a partial activation acquired.
        bool recovered = false;
        if (toolboxInitialized_ && (toolbox_.IsVisible() || toolbox_.IsDismissing())) {
            toolbox_.HideImmediate();
        }

        if (NeedsDeviceRecovery()) {
            DebugLog(L"ActivateFreeze: device lost during activation; recovering and retrying once");
            if (graphics_.RecoverFromDeviceLost()) {
                CapturedFrame retryFrame = ScreenCapture::CaptureMonitor(graphics_, monitor);
                if (retryFrame.IsValid()) {
                    ++activationGeneration_;
                    recovered = canvas_.Activate(monitor, std::move(retryFrame));
                    if (!recovered) {
                        canvas_.Deactivate();
                    }
                }
            }
        }
        if (!recovered) {
            DebugLog(L"ActivateFreeze: FreezeCanvas::Activate failed");
            ShowTrayNotification(kAppTitle, L"Could not show the drawing overlay. Please try again.");
        } else {
            RegisterEscapeHotkey();
            if (toolboxInitialized_) {
                if (toolbox_.GetHwnd() != nullptr && canvas_.GetHwnd() != nullptr) {
                    SetWindowLongPtrW(toolbox_.GetHwnd(), GWLP_HWNDPARENT,
                                      reinterpret_cast<LONG_PTR>(canvas_.GetHwnd()));
                }
                toolbox_.UpdateConfig(config_);
                ToolState state = canvas_.GetToolState();
                state.configOpen = false;
                toolbox_.Show(monitor, state, canvas_.GetFrozenBitmap());
            }
        }
    } else {
        RegisterEscapeHotkey();
        if (toolboxInitialized_) {
            if (toolbox_.GetHwnd() != nullptr && canvas_.GetHwnd() != nullptr) {
                SetWindowLongPtrW(toolbox_.GetHwnd(), GWLP_HWNDPARENT,
                                  reinterpret_cast<LONG_PTR>(canvas_.GetHwnd()));
            }
            toolbox_.UpdateConfig(config_);
            ToolState state = canvas_.GetToolState();
            state.configOpen = false;
            toolbox_.Show(monitor, state, canvas_.GetFrozenBitmap());
        }
    }
    UpdateTrayTooltip();
}

void AppController::DeactivateFreeze()
{
    UnregisterEscapeHotkey();
    if (hwnd_ != nullptr) {
        KillTimer(hwnd_, kDeferredActivateTimerId);
    }
    FlushPendingConfigSave();
    if (configPanelInitialized_ && configPanel_.IsVisible()) {
        configPanel_.Dismiss();
    }
    if (radialMenuInitialized_ && radialMenu_.IsVisible()) {
        radialMenu_.Dismiss();
    }
    if (toolboxInitialized_ && toolbox_.IsVisible()) {
        toolbox_.Dismiss();
    }
    if (canvasInitialized_ && canvas_.IsActive()) {
        canvas_.Deactivate();
    }
    UpdateTrayTooltip();
}

bool AppController::IsConfigPanelOpen() const
{
    return configPanelInitialized_ && configPanel_.IsVisible() && !configPanel_.IsDismissing();
}

void AppController::SyncToolboxState()
{
    if (!toolboxInitialized_ || !canvasInitialized_) {
        return;
    }
    ToolState state = canvas_.GetToolState();
    state.configOpen = IsConfigPanelOpen();
    toolbox_.UpdateState(state);
}

bool AppController::IsPointOverOverlayUi(POINT screenPt) const
{
    if (toolboxInitialized_ && toolbox_.ContainsScreenPoint(screenPt)) {
        return true;
    }
    if (radialMenuInitialized_ && radialMenu_.ContainsScreenPoint(screenPt)) {
        return true;
    }
    if (configPanelInitialized_ && configPanel_.ContainsScreenPoint(screenPt)) {
        return true;
    }
    return false;
}

void AppController::RefreshCursor()
{
    if (shuttingDown_) {
        return;
    }
    // Whoever owns the mouse owns the cursor shape: a stroke (or a toolbox /
    // wheel / panel drag) must never pick up the hand of a window it merely
    // passes over. Windows sends no WM_SETCURSOR during a capture either.
    const HWND canvasHwnd = canvasInitialized_ ? canvas_.GetHwnd() : nullptr;
    const HWND capture = GetCapture();
    HWND owner = nullptr;
    if (canvasInitialized_ && (canvas_.IsDrawing() || canvas_.IsPenOverCanvas())) {
        // Pen strokes hold no Win32 capture. A pen that comes back into range
        // over the canvas reports here before the OS cursor position catches
        // up, so a hit-test below could still find the dock under a stale
        // position and keep its hand.
        owner = canvasHwnd;
    } else if (capture != nullptr &&
               (capture == canvasHwnd || capture == toolbox_.GetHwnd() ||
                capture == radialMenu_.GetHwnd() || capture == configPanel_.GetHwnd())) {
        owner = capture;
    }
    if (owner != nullptr) {
        SendMessageW(owner, WM_SETCURSOR, reinterpret_cast<WPARAM>(owner),
                     MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
        return;
    }

    POINT pt{};
    if (!GetCursorPos(&pt)) {
        return;
    }

    // Only manage the cursor when it actually sits over one of our windows
    // (never clobber another application's cursor on a second monitor or an
    // elevated window above us).
    const HWND under = WindowFromPoint(pt);
    const bool ours = under != nullptr &&
                      (under == canvas_.GetHwnd() || under == toolbox_.GetHwnd() ||
                       under == radialMenu_.GetHwnd() || under == configPanel_.GetHwnd());
    if (!ours) {
        return;
    }

    // Resolve the topmost visible, non-dismissing window covering `pt` in exact
    // Z-order so fading popups hand the cursor back to the canvas on frame 0.
    HWND target = nullptr;
    if (configPanelInitialized_ && configPanel_.ContainsScreenPoint(pt)) {
        target = configPanel_.GetHwnd();
    } else if (radialMenuInitialized_ && radialMenu_.ContainsScreenPoint(pt)) {
        target = radialMenu_.GetHwnd();
    } else if (toolboxInitialized_ && toolbox_.ContainsScreenPoint(pt)) {
        target = toolbox_.GetHwnd();
    } else if (canvasInitialized_ && canvas_.IsActive() &&
               PtInRect(&canvas_.GetActiveMonitor().bounds, pt)) {
        target = canvas_.GetHwnd();
    }

    if (target != nullptr) {
        SendMessageW(target, WM_SETCURSOR, reinterpret_cast<WPARAM>(target),
                     MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    }
}

void AppController::ApplyConfig(const AppConfig& config, bool persist)
{
    AppConfig clean = config;
    clean.Sanitize();
    const bool toggleChanged = (clean.hotkeyToggleFreeze != config_.hotkeyToggleFreeze);
    config_ = clean;

    if (canvasInitialized_) {
        canvas_.SetConfig(config_);
    }
    if (toolboxInitialized_) {
        toolbox_.UpdateConfig(config_);
    }
    if (radialMenuInitialized_ && radialMenu_.IsVisible()) {
        radialMenu_.UpdateConfig(config_);
    }
    if (configPanelInitialized_ && configPanel_.IsVisible()) {
        if (radialMenuInitialized_ && radialMenu_.IsVisible() && !radialMenu_.IsDismissing()) {
        radialMenu_.Dismiss();
    }

    const int activeColor = canvasInitialized_ ? canvas_.GetToolState().colorIndex : 0;
        configPanel_.UpdateConfig(config_, activeColor);
    }
    if (toggleChanged && !uiCapturingInput_) {
        UnregisterGlobalHotkey();
        RegisterGlobalHotkey();
        UpdateTrayTooltip();
    }
    if (persist) {
        // Debounce UI-thread disk writes (MoveFileExW with MOVEFILE_WRITE_THROUGH)
        // so wheel tweaks / toggles never stall subsequent ink input.
        if (hwnd_ != nullptr && SetTimer(hwnd_, kDeferredSaveConfigTimerId, kSaveConfigDebounceMs, nullptr) != 0) {
            configSavePending_ = true;
        } else {
            configSavePending_ = false;
            SaveConfig(config_);
        }
    }
}

void AppController::FlushPendingConfigSave()
{
    if (hwnd_ != nullptr) {
        KillTimer(hwnd_, kDeferredSaveConfigTimerId);
    }
    if (configSavePending_) {
        configSavePending_ = false;
        SaveConfig(config_);
    }
}

void AppController::ToggleConfigPanel(bool fromTray, ConfigTab initialTab)
{
    if (shuttingDown_ || !configPanelInitialized_) {
        return;
    }

    if (IsConfigPanelOpen()) {
        if (fromTray && initialTab == ConfigTab::Hotkeys) {
            configPanel_.SelectTab(ConfigTab::Hotkeys);
            return;
        }
        configPanel_.Dismiss();
        SyncToolboxState();
        return;
    }

    if (NeedsDeviceRecovery()) {
        if (!graphics_.RecoverFromDeviceLost()) {
            ShowTrayNotification(kAppTitle, L"Graphics device is unavailable. Please try again.");
            return;
        }
    }

    const bool frozen = IsFreezeActive();
    const MonitorInfo monitor = frozen ? canvas_.GetActiveMonitor() : GetMonitorAtCursor();
    if (!monitor.IsValid()) {
        return;
    }

    if (configPanel_.GetHwnd() != nullptr) {
        const HWND owner = (frozen && canvas_.GetHwnd() != nullptr) ? canvas_.GetHwnd() : nullptr;
        SetWindowLongPtrW(configPanel_.GetHwnd(), GWLP_HWNDPARENT, reinterpret_cast<LONG_PTR>(owner));
    }

    if (radialMenuInitialized_ && radialMenu_.IsVisible() && !radialMenu_.IsDismissing()) {
        radialMenu_.Dismiss();
    }

    const int activeColor = canvasInitialized_ ? canvas_.GetToolState().colorIndex : 0;
    // Always open centered like a desktop settings window. In freeze mode,
    // clicking anywhere on the canvas closes it synchronously before drawing;
    // in standalone tray mode, a non-swallowing outside click closes it.
    constexpr float kCenteredAnchorDip = 0.0f;
    ID2D1Bitmap1* backdrop = frozen ? canvas_.GetFrozenBitmap() : nullptr;
    const bool standaloneOutsideDismiss = !frozen;

    configPanel_.Show(monitor, config_, activeColor, kCenteredAnchorDip, backdrop, initialTab,
                      standaloneOutsideDismiss);
    SyncToolboxState();
}

// ============================================================================
// Controller window
// ============================================================================

bool AppController::CreateControllerWindow()
{
    WNDCLASSEXW windowClass{};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = &AppController::WindowProc;
    windowClass.hInstance = hInstance_;
    windowClass.lpszClassName = kWindowClassName;

    if (RegisterClassExW(&windowClass) != 0) {
        classRegistered_ = true;
    } else if (const DWORD error = GetLastError(); error != ERROR_CLASS_ALREADY_EXISTS) {
        DebugLogHr(L"RegisterClassExW", HRESULT_FROM_WIN32(error));
        return false;
    }

    // An invisible top-level window (never shown). Not HWND_MESSAGE: message-only
    // windows do not receive the TaskbarCreated broadcast.
    hwnd_ = CreateWindowExW(WS_EX_TOOLWINDOW, kWindowClassName, kAppTitle, WS_OVERLAPPED, 0, 0, 0, 0,
                            nullptr, nullptr, hInstance_, this);
    if (hwnd_ == nullptr) {
        DebugLogHr(L"CreateWindowExW(controller)", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }

    taskbarCreatedMessage_ = RegisterWindowMessageW(L"TaskbarCreated");
    if (taskbarCreatedMessage_ != 0) {
        // Let Explorer's broadcast through UIPI if we happen to run elevated.
        ChangeWindowMessageFilterEx(hwnd_, taskbarCreatedMessage_, MSGFLT_ALLOW, nullptr);
    }
    return true;
}

void AppController::DestroyControllerWindow()
{
    if (hwnd_ != nullptr) {
        DestroyWindow(hwnd_); // WM_NCDESTROY clears hwnd_.
        hwnd_ = nullptr;
    }
}

LRESULT CALLBACK AppController::WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam)
{
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        auto* creator = static_cast<AppController*>(create->lpCreateParams);
        creator->hwnd_ = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(creator));
    }

    auto* self = reinterpret_cast<AppController*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self == nullptr) {
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    if (message == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        self->hwnd_ = nullptr;
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }

    return self->HandleMessage(message, wParam, lParam);
}

LRESULT AppController::HandleMessage(UINT message, WPARAM wParam, LPARAM lParam)
{
    if (taskbarCreatedMessage_ != 0 && message == taskbarCreatedMessage_) {
        // Explorer restarted: the old icon is gone, add it again.
        trayIconAdded_ = false;
        AddTrayIcon();
        return 0;
    }

    switch (message) {
    case WM_HOTKEY: {
        const int hotkeyId = static_cast<int>(wParam);
        if (hotkeyId == kEscapeHotkeyId) {
            if (radialMenuInitialized_ && radialMenu_.IsVisible() && !radialMenu_.IsDismissing()) {
                radialMenu_.Dismiss();
            } else if (IsConfigPanelOpen()) {
                configPanel_.Dismiss();
                SyncToolboxState();
            } else if (!(canvasInitialized_ && canvas_.ClearSelection())) {
                DeactivateFreeze(); // Esc with nothing selected
            }
        } else if (IsToggleHotkeyId(hotkeyId) && !menuOpen_) {
            ActivateFreeze();
        }
        return 0;
    }

    case kTrayCallbackMessage:
        HandleTrayCallback(wParam, lParam);
        return 0;

    case kDismissFreezeMessage:
        if (static_cast<std::uint64_t>(wParam) == activationGeneration_) {
            DeactivateFreeze();
        }
        return 0;

    case kToggleFreezeMessage:
        if (!menuOpen_ && !uiCapturingInput_) {
            ActivateFreeze();
        }
        return 0;

    case WM_TIMER:
        if (wParam == kDeferredActivateTimerId) {
            KillTimer(hwnd_, kDeferredActivateTimerId);
            if (!IsFreezeActive()) {
                ActivateFreeze();
            }
            return 0;
        }
        if (wParam == kDeferredSaveConfigTimerId) {
            FlushPendingConfigSave();
            return 0;
        }
        break;

    case WM_QUERYENDSESSION:
        return TRUE;

    case WM_ENDSESSION:
        if (wParam != 0) {
            // The process may be terminated without returning to the message loop.
            FlushPendingConfigSave();
            DeactivateFreeze();
            RemoveTrayIcon();
        }
        return 0;

    case WM_DESTROY:
        UnregisterEscapeHotkey();
        UnregisterGlobalHotkey();
        RemoveTrayIcon();
        if (!shuttingDown_) {
            PostQuitMessage(0); // Destroyed from outside (e.g. WM_CLOSE): exit the app.
        }
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd_, message, wParam, lParam);
}

// ============================================================================
// Global hotkey
// ============================================================================

bool AppController::IsToggleHotkeyId(int id) const
{
    return std::find(toggleHotkeyIds_.begin(), toggleHotkeyIds_.end(), id) != toggleHotkeyIds_.end();
}

void AppController::RegisterGlobalHotkey()
{
    if (hwnd_ == nullptr || hotkeyRegistered_) {
        return;
    }

    const ActionBinding& action = config_.hotkeyToggleFreeze;
    const std::array<InputBinding, 2> slots = { action.primary, action.secondary };

    int nextId = kHotkeyBaseId;
    const auto tryRegister = [this, &nextId](UINT modifiers, UINT vk, const wchar_t* desc) -> bool {
        const int id = nextId++;
        if (RegisterHotKey(hwnd_, id, modifiers | MOD_NOREPEAT, vk)) {
            toggleHotkeyIds_.push_back(id);
            return true;
        }
        DebugLogHr(desc, HRESULT_FROM_WIN32(GetLastError()));
        return false;
    };

    const auto registerDefaultBacktick = [&]() -> bool {
        bool ok = tryRegister(MOD_ALT, VK_OEM_3, L"RegisterHotKey(Alt + VK_OEM_3)");
        tryRegister(MOD_CONTROL | MOD_ALT, VK_OEM_3, L"RegisterHotKey(Ctrl+Alt + VK_OEM_3)");

        std::vector<UINT> extraBacktickVks;
        const int layoutCount = GetKeyboardLayoutList(0, nullptr);
        if (layoutCount > 0) {
            std::vector<HKL> layouts(static_cast<size_t>(layoutCount));
            const int fetched = GetKeyboardLayoutList(layoutCount, layouts.data());
            for (int i = 0; i < fetched; ++i) {
                const SHORT scan = VkKeyScanExW(L'`', layouts[static_cast<size_t>(i)]);
                if (scan == -1) {
                    continue;
                }
                const UINT vk = static_cast<UINT>(scan & 0xFF);
                const UINT shiftState = static_cast<UINT>((scan >> 8) & 0xFF);
                if (vk == 0 || vk == VK_OEM_3) {
                    continue;
                }
                if (std::find(extraBacktickVks.begin(), extraBacktickVks.end(), vk) != extraBacktickVks.end()) {
                    continue;
                }
                extraBacktickVks.push_back(vk);

                if (tryRegister(MOD_ALT, vk, L"RegisterHotKey(Alt + layout backtick)")) {
                    ok = true;
                }
                if ((shiftState & 1u) != 0) {
                    if (tryRegister(MOD_ALT | MOD_SHIFT, vk, L"RegisterHotKey(Alt+Shift + layout backtick)")) {
                        ok = true;
                    }
                }
            }
        }
        return ok;
    };

    bool anyRegistered = false;
    bool needMouseHook = false;
    bool defaultBacktickFallback = false;
    std::vector<std::wstring> activeLabels;
    std::vector<std::wstring> mouseLabels;

    for (const InputBinding& binding : slots) {
        if (binding.IsEmpty()) {
            continue;
        }
        if (binding.kind == BindingKind::MouseButton) {
            needMouseHook = true;
            mouseLabels.push_back(FormatInputBinding(binding)); // listed only once the hook is live
            continue;
        }
        if (binding.kind == BindingKind::Key) {
            const bool isDefaultBacktick = binding.code == VK_OEM_3 && binding.modifiers == MOD_ALT;
            if (isDefaultBacktick) {
                if (registerDefaultBacktick()) {
                    anyRegistered = true;
                    activeLabels.push_back(kPrimaryHotkeyLabel);
                } else {
                    defaultBacktickFallback = true;
                }
            } else if (tryRegister(binding.modifiers, binding.code, L"RegisterHotKey(custom toggle)")) {
                anyRegistered = true;
                activeLabels.push_back(FormatInputBinding(binding));
            }
        }
    }

    if (needMouseHook) {
        if (toggleMouseHook_.Start(hInstance_, hwnd_, kToggleFreezeMessage, slots)) {
            anyRegistered = true;
            activeLabels.insert(activeLabels.end(), mouseLabels.begin(), mouseLabels.end());
        } else {
            DebugLog(L"MouseBindingHook::Start failed; mouse-button toggle unavailable");
        }
    }

    if (!anyRegistered && (action.IsEmpty() || defaultBacktickFallback)) {
        if (tryRegister(0, VK_F9, L"RegisterHotKey(F9)")) {
            hotkeyRegistered_ = true;
            hotkeyLabel_ = kFallbackHotkeyLabel;
            return;
        }
    }

    if (anyRegistered) {
        hotkeyRegistered_ = true;
        if (activeLabels.size() >= 2) {
            hotkeyLabel_ = activeLabels[0] + L" / " + activeLabels[1];
        } else if (activeLabels.size() == 1) {
            hotkeyLabel_ = activeLabels[0];
        } else {
            hotkeyLabel_ = FormatActionBinding(action);
        }
        return;
    }

    hotkeyLabel_ = kNoHotkeyLabel;
}

void AppController::UnregisterGlobalHotkey()
{
    toggleMouseHook_.Stop();

    if (hwnd_ != nullptr) {
        for (const int id : toggleHotkeyIds_) {
            UnregisterHotKey(hwnd_, id);
        }
    }
    toggleHotkeyIds_.clear();
    hotkeyRegistered_ = false;
}

void AppController::RegisterEscapeHotkey()
{
    if (hwnd_ == nullptr || escapeHotkeyRegistered_) {
        return;
    }
    if (RegisterHotKey(hwnd_, kEscapeHotkeyId, MOD_NOREPEAT, VK_ESCAPE)) {
        escapeHotkeyRegistered_ = true;
    }
}

void AppController::UnregisterEscapeHotkey()
{
    if (escapeHotkeyRegistered_ && hwnd_ != nullptr) {
        UnregisterHotKey(hwnd_, kEscapeHotkeyId);
    }
    escapeHotkeyRegistered_ = false;
}

// ============================================================================
// Tray icon
// ============================================================================

std::wstring AppController::BuildTooltipText() const
{
    std::wstring text = kAppTitle;
    if (IsFreezeActive()) {
        text += L": FROZEN - Esc to exit";
    } else if (hotkeyRegistered_) {
        text += L": idle - " + hotkeyLabel_ + L" to freeze";
    } else {
        text += L": idle - double-click to freeze";
    }
    return text;
}

bool AppController::AddTrayIcon()
{
    if (hwnd_ == nullptr) {
        return false;
    }
    if (!trayIcon_) {
        trayIcon_ = CreateTrayIconImage(kTrayIconSize);
    }

    NOTIFYICONDATAW data = MakeNotifyIconData(hwnd_);
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    data.uCallbackMessage = kTrayCallbackMessage;
    data.hIcon = trayIcon_ ? trayIcon_.Get() : LoadIconW(nullptr, IDI_APPLICATION);
    CopyTruncated(data.szTip, BuildTooltipText().c_str());

    if (!Shell_NotifyIconW(NIM_ADD, &data)) {
        // A stale icon with our id may still be registered; try to take it over.
        if (!Shell_NotifyIconW(NIM_MODIFY, &data)) {
            DebugLog(L"Shell_NotifyIconW(NIM_ADD) failed");
            trayIconAdded_ = false;
            return false;
        }
    }

    data.uVersion = NOTIFYICON_VERSION_4;
    if (!Shell_NotifyIconW(NIM_SETVERSION, &data)) {
        DebugLog(L"Shell_NotifyIconW(NIM_SETVERSION) failed");
    }
    trayIconAdded_ = true;
    return true;
}

void AppController::RemoveTrayIcon()
{
    if (trayIconAdded_ && hwnd_ != nullptr) {
        NOTIFYICONDATAW data = MakeNotifyIconData(hwnd_);
        Shell_NotifyIconW(NIM_DELETE, &data);
    }
    trayIconAdded_ = false;
}

void AppController::UpdateTrayTooltip()
{
    if (!trayIconAdded_ || hwnd_ == nullptr) {
        return;
    }
    NOTIFYICONDATAW data = MakeNotifyIconData(hwnd_);
    data.uFlags = NIF_TIP | NIF_SHOWTIP;
    CopyTruncated(data.szTip, BuildTooltipText().c_str());
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

void AppController::ShowTrayNotification(const wchar_t* title, const wchar_t* text)
{
    if (!trayIconAdded_ || hwnd_ == nullptr) {
        return;
    }
    NOTIFYICONDATAW data = MakeNotifyIconData(hwnd_);
    data.uFlags = NIF_INFO;
    data.dwInfoFlags = NIIF_WARNING;
    CopyTruncated(data.szInfoTitle, title);
    CopyTruncated(data.szInfo, text);
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

void AppController::HandleTrayCallback(WPARAM wParam, LPARAM lParam)
{
    // NOTIFYICON_VERSION_4: LOWORD(lParam) is the event, wParam holds the anchor point.
    switch (LOWORD(lParam)) {
    case WM_CONTEXTMENU:
        ShowTrayMenu(POINT{GET_X_LPARAM(wParam), GET_Y_LPARAM(wParam)});
        break;
    case WM_LBUTTONDBLCLK:
        ActivateFreeze(); // Toggles when already active.
        break;
    default:
        break;
    }
}

void AppController::ShowTrayMenu(POINT anchor)
{
    if (hwnd_ == nullptr) {
        return;
    }
    UniqueHMenu menu(CreatePopupMenu());
    if (!menu) {
        return;
    }

    AppendMenuW(menu.Get(), MF_STRING, kCmdToggleFreeze,
                IsFreezeActive() ? L"Deactivate Freeze Draw" : L"Activate Freeze Draw");
    AppendMenuW(menu.Get(), MF_STRING, kCmdSettings, L"Settings...");
    AppendMenuW(menu.Get(), MF_STRING, kCmdHotkeys, L"Hotkeys && Buttons..."); // && = literal '&' in menus
    AppendMenuW(menu.Get(), MF_STRING, kCmdHotkeyInfo, L"Hotkey Info");
    AppendMenuW(menu.Get(), MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu.Get(), MF_STRING, kCmdExit, L"Exit");
    SetMenuDefaultItem(menu.Get(), kCmdToggleFreeze, FALSE);

    // Required so the menu closes when the user clicks elsewhere.
    SetForegroundWindow(hwnd_);

    UINT flags = TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY | TPM_BOTTOMALIGN;
    flags |= (GetSystemMetrics(SM_MENUDROPALIGNMENT) != 0) ? TPM_RIGHTALIGN : TPM_LEFTALIGN;
    menuOpen_ = true;
    toggleMouseHook_.SetSuspended(true); // clicks in the menu must reach the menu
    const UINT command = static_cast<UINT>(TrackPopupMenuEx(menu.Get(), flags, anchor.x, anchor.y, hwnd_, nullptr));
    toggleMouseHook_.SetSuspended(false);
    menuOpen_ = false;

    // Documented workaround so a second right-click opens the menu reliably.
    PostMessageW(hwnd_, WM_NULL, 0, 0);

    if (command != 0) {
        HandleMenuCommand(command);
    }
}

void AppController::HandleMenuCommand(UINT commandId)
{
    switch (commandId) {
    case kCmdToggleFreeze:
        if (IsFreezeActive()) {
            DeactivateFreeze();
        } else if (hwnd_ == nullptr ||
                   SetTimer(hwnd_, kDeferredActivateTimerId, kMenuDismissDelayMs, nullptr) == 0) {
            ActivateFreeze();
        }
        break;
    case kCmdSettings:
        ToggleConfigPanel(true, ConfigTab::Brush);
        break;
    case kCmdHotkeys:
        ToggleConfigPanel(true, ConfigTab::Hotkeys);
        break;
    case kCmdHotkeyInfo:
        ShowHotkeyInfo();
        break;
    case kCmdExit:
        PostQuitMessage(0);
        break;
    default:
        break;
    }
}

void AppController::ShowHotkeyInfo()
{
    if (hotkeyInfoOpen_) {
        return;
    }
    hotkeyInfoOpen_ = true;

    std::wstring text;
    if (hotkeyRegistered_) {
        text = L"Toggle freeze & draw:  " + hotkeyLabel_ + L"\n";
        if (hotkeyLabel_ == kFallbackHotkeyLabel) {
            text += L"(Alt + ` is in use by another application, so F9 is used instead.)\n";
        }
    } else {
        text = L"Global freeze hotkey is currently unavailable.\n";
    }
    text += L"Quick wheel:  " + FormatActionBinding(config_.hotkeyRadialMenu) + L"\n"
            L"Undo:  " + FormatActionBinding(config_.hotkeyUndo) + L"\n"
            L"Redo:  " + FormatActionBinding(config_.hotkeyRedo) + L"\n"
            L"Clear canvas:  " + FormatActionBinding(config_.hotkeyClear) + L"\n"
            L"Toggle eraser:  " + FormatActionBinding(config_.hotkeyToggleEraser) + L"\n"
            L"Settings window:  " + FormatActionBinding(config_.hotkeyToggleConfig) + L"\n\n"
            L"While frozen, press Esc to close dialogs or return to the live desktop.\n"
            L"Each action supports both a Primary and Secondary bind under Settings -> Hotkeys.";

    MessageBoxW(hwnd_, text.c_str(), L"Wind Freeze Draw - Hotkey",
                MB_OK | MB_ICONINFORMATION | MB_SETFOREGROUND | MB_TOPMOST);
    hotkeyInfoOpen_ = false;
}

} // namespace wind
