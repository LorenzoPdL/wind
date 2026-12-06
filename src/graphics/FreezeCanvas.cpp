#include "FreezeCanvas.h"

#include <dwmapi.h>
#include <windowsx.h>

#include <algorithm>
#include <cmath>
#include <iterator>
#include <utility>
#include <vector>

#include "GraphicsDevice.h"

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "user32.lib")

namespace wind {

namespace {

constexpr wchar_t kWindowClassName[] = L"WindFreezeCanvasClass";
constexpr wchar_t kWindowTitle[] = L"Wind Freeze Canvas";
constexpr wchar_t kKeyboardClassName[] = L"WindFreezeCanvasKeyboardClass";
constexpr wchar_t kKeyboardTitle[] = L"Wind Freeze Canvas Keyboard";

// Upper bound on how long a present may wait for the GPU to drain the previous
// frame. Presents are rare one-shots, so this never throttles a loop.
constexpr DWORD kFrameLatencyWaitMs = 100;

// Stillness threshold before a hover move issues a single non-blocking 1x1
// wake-up present to spin up DWM / GPU clocks / VRR before the click arrives.
constexpr double kHoverWakeIdleMs = 150.0;
constexpr size_t kMaxFrameTraceRecords = 8192;

bool IsFrameTraceEnvEnabled() noexcept {
    wchar_t buf[16]{};
    const DWORD n = GetEnvironmentVariableW(L"WIND_FRAME_TRACE", buf, static_cast<DWORD>(std::size(buf)));
    if (n == 0 || n >= std::size(buf)) {
        return false;
    }
    return _wcsicmp(buf, L"1") == 0 || _wcsicmp(buf, L"true") == 0;
}

// ---- Activation glow -------------------------------------------------------
// One-shot timer that frees the glow's DComp resources once its animation has
// finished (animation length + a short margin).
constexpr UINT_PTR kGlowCleanupTimerId = 0x474C4F57; // 'GLOW'
constexpr UINT kGlowCleanupDelayMs = 820;

// Snappy, organic light-bloom choreography (~0.72 s total):
//   0.00 -> 0.10 s: fast ignition to full brilliance
//   0.00 -> 0.14 s: energetic upward & outward bloom from the bottom-center edge
//   0.14 -> 0.72 s: C1-continuous soft crest & swift natural dissipation
constexpr double kGlowOpacityPeakEnd = 0.10;
constexpr double kGlowOpacityHoldEnd = 0.22;
constexpr double kGlowBloomEnd = 0.14;
constexpr double kGlowOffsetSettleEnd = 0.12;
constexpr double kGlowTotalEnd = 0.72;
constexpr float kGlowPopOffsetDip = 8.0f;

struct GlowRgb {
    float r;
    float g;
    float b;
};

constexpr GlowRgb GlowHex(uint32_t rgb) {
    return { static_cast<float>((rgb >> 16) & 0xFFu) / 255.0f,
             static_cast<float>((rgb >> 8) & 0xFFu) / 255.0f,
             static_cast<float>(rgb & 0xFFu) / 255.0f };
}

GlowRgb GlowMix(const GlowRgb& a, const GlowRgb& b, float t) {
    return { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t };
}

float GlowSmoothStep(float edge0, float edge1, float x) {
    const float t = std::clamp((x - edge0) / (edge1 - edge0), 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

// Rolls highlights off smoothly toward 1 instead of clipping them flat.
float GlowSoftClip(float v) {
    constexpr float kKnee = 0.8f;
    if (v <= kKnee) {
        return std::max(v, 0.0f);
    }
    return kKnee + (1.0f - kKnee) * (1.0f - std::exp(-(v - kKnee) / (1.0f - kKnee)));
}

// `dither` in [-0.5, 0.5) LSB. Sharing one value across a pixel's channels
// keeps color and alpha rounding in step, so faint gradients never band.
uint32_t GlowToByte(float v, float dither) {
    return static_cast<uint32_t>(std::clamp(v * 255.0f + 0.5f + dither, 0.0f, 255.0f));
}

// Interleaved gradient noise: cheap, well-distributed ordered dither.
float GlowDither(UINT x, UINT y) {
    const float v = 0.06711056f * static_cast<float>(x) + 0.00583715f * static_cast<float>(y);
    const float n = 52.9829189f * (v - std::floor(v));
    return (n - std::floor(n)) - 0.5f;
}

// Deterministic per-dot hash (row, column) -> 32 well-mixed bits.
uint32_t GlowDotHash(int row, int col) {
    uint32_t h = static_cast<uint32_t>(row) * 0x9E3779B1u ^ static_cast<uint32_t>(col) * 0x85EBCA77u;
    h ^= h >> 15;
    h *= 0x2C1B3C6Du;
    h ^= h >> 12;
    h *= 0x297A2D39u;
    h ^= h >> 15;
    return h;
}

// Animation segment helpers: IDCompositionAnimation evaluates
// c0 + c1*dt + c2*dt^2 + c3*dt^3 with dt measured from the segment start.
HRESULT AddCubicEaseOut(IDCompositionAnimation* anim, double begin, double duration, float from, float to) {
    const float d = to - from;
    const float t = static_cast<float>(duration);
    // from + d * (1 - (1 - x)^3), x = dt / t
    return anim->AddCubic(begin, from, 3.0f * d / t, -3.0f * d / (t * t), d / (t * t * t));
}

// C1 cubic Hermite segment matching start/end positions (p0, p1) and velocities
// (v0, v1 in units/second) so multi-segment motion has zero robotic stops.
HRESULT AddHermite(IDCompositionAnimation* anim, double begin, double duration,
                   float p0, float p1, float v0, float v1) {
    const float d = static_cast<float>(duration);
    const float dp = p1 - p0;
    const float c2 = (3.0f * dp - (2.0f * v0 + v1) * d) / (d * d);
    const float c3 = (-2.0f * dp + (v0 + v1) * d) / (d * d * d);
    return anim->AddCubic(begin, p0, v0, c2, c3);
}

// Drawing sensitivity within this distance of 1.00x takes the native path.
constexpr float kSensitivityNeutralEpsilon = 0.005f;

// HID usage of a generic mouse (hidusage.h: HID_USAGE_PAGE_GENERIC / HID_USAGE_GENERIC_MOUSE).
constexpr USHORT kHidUsagePageGeneric = 0x01;
constexpr USHORT kHidUsageGenericMouse = 0x02;

// Windows pointer-speed slider (SPI_GETMOUSESPEED, 1..20) to the mickey ->
// pixel multiplier win32k applies to relative mouse motion. Scaling raw
// deltas by it makes 0.95x feel exactly like native 1.00x minus 5%.
constexpr std::array<float, 20> kPointerSpeedTable = {
    1.0f / 32.0f, 1.0f / 16.0f, 1.0f / 8.0f, 2.0f / 8.0f, 3.0f / 8.0f,
    4.0f / 8.0f,  5.0f / 8.0f,  6.0f / 8.0f, 7.0f / 8.0f, 1.0f,
    1.25f,        1.5f,         1.75f,       2.0f,        2.25f,
    2.5f,         2.75f,        3.0f,        3.25f,       3.5f,
};

float QueryPointerSpeedScale() {
    int speed = 10;
    if (!SystemParametersInfoW(SPI_GETMOUSESPEED, 0, &speed, 0)) {
        speed = 10;
    }
    speed = std::clamp(speed, 1, static_cast<int>(kPointerSpeedTable.size()));
    return kPointerSpeedTable[static_cast<size_t>(speed - 1)];
}

// Ctrl / Alt / Shift currently held, as MOD_CONTROL | MOD_ALT | MOD_SHIFT.
UINT CurrentModifiers() {
    UINT mods = 0;
    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
        mods |= MOD_CONTROL;
    }
    if ((GetKeyState(VK_MENU) & 0x8000) != 0) {
        mods |= MOD_ALT;
    }
    if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) {
        mods |= MOD_SHIFT;
    }
    return mods;
}

// The modifier bit a modifier key sets on itself (0 for ordinary keys), so a
// binding to a bare modifier key (e.g. Shift) still matches its own key-down.
UINT SelfModifierBit(UINT vk) {
    switch (vk) {
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
        return MOD_CONTROL;
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
        return MOD_ALT;
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
        return MOD_SHIFT;
    default:
        return 0;
    }
}

bool MatchesKeyBinding(const InputBinding& b, UINT vk, UINT mods) {
    if (b.kind != BindingKind::Key || b.IsEmpty() || b.code != vk) {
        return false;
    }
    const UINT bindingMods = b.modifiers & (MOD_CONTROL | MOD_ALT | MOD_SHIFT);
    const UINT heldMods = (mods & (MOD_CONTROL | MOD_ALT | MOD_SHIFT)) & ~SelfModifierBit(vk);
    return bindingMods == heldMods;
}

bool MatchesMouseBinding(const InputBinding& b, MouseBindButton btn, UINT mods) {
    if (b.kind != BindingKind::MouseButton || b.IsEmpty() || btn == MouseBindButton::None ||
        b.code != static_cast<UINT>(btn)) {
        return false;
    }
    return (b.modifiers & (MOD_CONTROL | MOD_ALT | MOD_SHIFT)) ==
           (mods & (MOD_CONTROL | MOD_ALT | MOD_SHIFT));
}

bool MatchesActionKey(const ActionBinding& action, UINT vk, UINT mods) {
    return MatchesKeyBinding(action.primary, vk, mods) || MatchesKeyBinding(action.secondary, vk, mods);
}

bool MatchesActionMouse(const ActionBinding& action, MouseBindButton btn, UINT mods) {
    return MatchesMouseBinding(action.primary, btn, mods) || MatchesMouseBinding(action.secondary, btn, mods);
}

UINT ButtonBit(MouseBindButton button) {
    return 1u << static_cast<UINT>(button);
}

} // namespace

FreezeCanvas::~FreezeCanvas() {
    Shutdown();
}

bool FreezeCanvas::Initialize(HINSTANCE hInstance,
                              GraphicsDevice* graphics,
                              DismissCallback onDismiss,
                              StateChangedCallback onStateChanged) {
    if (!graphics) {
        DebugLog(L"FreezeCanvas: Initialize requires a non-null GraphicsDevice.");
        return false;
    }

    hInstance_ = hInstance;
    graphics_ = graphics;
    onDismiss_ = std::move(onDismiss);
    onStateChanged_ = std::move(onStateChanged);
    return EnsureWindow();
}

void FreezeCanvas::SetPointOverUiCallback(PointOverUiCallback cb) {
    onPointOverUi_ = std::move(cb);
}

void FreezeCanvas::SetToggleConfigCallback(ToggleConfigCallback cb) {
    onToggleConfig_ = std::move(cb);
}

void FreezeCanvas::SetRadialMenuCallback(RadialMenuCallback cb) {
    onRadialMenu_ = std::move(cb);
}

void FreezeCanvas::SetKeyUpCallback(KeyUpCallback cb) {
    onKeyUp_ = std::move(cb);
}

void FreezeCanvas::SetLeftDownCallback(PointerDownCallback cb) {
    onLeftDown_ = std::move(cb);
}

void FreezeCanvas::SetCursorRefreshCallback(CursorRefreshCallback cb) {
    onCursorRefresh_ = std::move(cb);
}

void FreezeCanvas::SetPenHoldCallbacks(PenHoldUpdateCallback onUpdate, PenHoldLeaveCallback onLeave) {
    onPenHoldUpdate_ = std::move(onUpdate);
    onPenHoldLeave_ = std::move(onLeave);
}

void FreezeCanvas::SetSharedPenBarrelState(bool* sharedBarrelDown) noexcept {
    sharedPenBarrelDown_ = sharedBarrelDown;
}

void FreezeCanvas::SetUiCapturingInput(bool capturing) {
    uiCapturingInput_ = capturing;
}

void FreezeCanvas::Shutdown() {
    speedHook_.Disable();
    EndScaledCursor(/*warpCursor=*/false);
    if (active_ || swapChain_ || frozenFrame_.IsValid()) {
        Deactivate();
    }
    strokeEngine_.ResetSession(0, 0, 1.0f);

    if (hwnd_) {
        DestroyWindow(hwnd_); // WM_NCDESTROY clears hwnd_.
        hwnd_ = nullptr;
    }
    if (keyboardHwnd_) {
        DestroyWindow(keyboardHwnd_); // WM_NCDESTROY clears keyboardHwnd_.
        keyboardHwnd_ = nullptr;
    }
    previousForeground_ = nullptr;

    cursorManager_.Reset();

    if (classRegistered_) {
        UnregisterClassW(kWindowClassName, hInstance_);
        classRegistered_ = false;
    }
    if (keyboardClassRegistered_) {
        UnregisterClassW(kKeyboardClassName, hInstance_);
        keyboardClassRegistered_ = false;
    }

    onDismiss_ = nullptr;
    onStateChanged_ = nullptr;
    onPointOverUi_ = nullptr;
    onToggleConfig_ = nullptr;
    onRadialMenu_ = nullptr;
    onKeyUp_ = nullptr;
    onLeftDown_ = nullptr;
    onCursorRefresh_ = nullptr;
    onPenHoldUpdate_ = nullptr;
    onPenHoldLeave_ = nullptr;
    uiCapturingInput_ = false;
    graphics_ = nullptr;
    hInstance_ = nullptr;
}

bool FreezeCanvas::EnsureWindow() {
    if (!EnsureKeyboardWindow()) {
        return false;
    }
    if (hwnd_ && IsWindow(hwnd_)) {
        return true;
    }
    hwnd_ = nullptr;

    if (!classRegistered_) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = 0; // no CS_DBLCLKS: rapid dot/stroke clicks must all arrive as WM_LBUTTONDOWN
        wc.lpfnWndProc = &FreezeCanvas::WndProc;
        wc.hInstance = hInstance_;
        wc.hCursor = nullptr; // WM_SETCURSOR owns cursor selection (avoids fighting Windows Ink)
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kWindowClassName;

        if (RegisterClassExW(&wc)) {
            classRegistered_ = true;
        } else if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            DebugLogHr(L"FreezeCanvas: RegisterClassExW", HRESULT_FROM_WIN32(GetLastError()));
            return false;
        }
    }

    // No WS_EX_TOOLWINDOW and no WDA_EXCLUDEFROMCAPTURE: OBS Window Capture and
    // Display Capture must both see this window. WS_EX_NOREDIRECTIONBITMAP
    // avoids a GDI redirection surface since all content comes from DComp.
    // WS_EX_NOACTIVATE keeps it from ever becoming the foreground window, even
    // when clicked (see Activate()).
    const HWND hwnd = CreateWindowExW(WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP | WS_EX_NOACTIVATE,
                                      kWindowClassName, kWindowTitle, WS_POPUP,
                                      0, 0, 1, 1, nullptr, nullptr, hInstance_, this);
    if (!hwnd) {
        DebugLogHr(L"FreezeCanvas: CreateWindowExW", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    hwnd_ = hwnd;
    CursorManager::DisableWindowsInkFeedback(hwnd_);
    return true;
}

bool FreezeCanvas::EnsureKeyboardWindow() {
    if (keyboardHwnd_ && IsWindow(keyboardHwnd_)) {
        return true;
    }
    keyboardHwnd_ = nullptr;

    if (!keyboardClassRegistered_) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &FreezeCanvas::KeyboardWndProc;
        wc.hInstance = hInstance_;
        wc.lpszClassName = kKeyboardClassName;

        if (RegisterClassExW(&wc)) {
            keyboardClassRegistered_ = true;
        } else if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            DebugLogHr(L"FreezeCanvas: RegisterClassExW (keyboard)", HRESULT_FROM_WIN32(GetLastError()));
            return false;
        }
    }

    // Never shown and zero-sized, so it can never count as a fullscreen window.
    // WS_EX_TOOLWINDOW keeps it out of the taskbar and Alt+Tab.
    const HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, kKeyboardClassName, kKeyboardTitle, WS_POPUP,
                                      0, 0, 0, 0, nullptr, nullptr, hInstance_, this);
    if (!hwnd) {
        DebugLogHr(L"FreezeCanvas: CreateWindowExW (keyboard)", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    keyboardHwnd_ = hwnd;
    return true;
}

bool FreezeCanvas::Activate(const MonitorInfo& monitor, CapturedFrame&& frame) {
    if (!graphics_ || !graphics_->IsInitialized()) {
        DebugLog(L"FreezeCanvas: Activate without an initialized GraphicsDevice.");
        return false;
    }
    if (!monitor.IsValid() || !frame.IsValid()) {
        DebugLog(L"FreezeCanvas: Activate with invalid monitor or frame.");
        return false;
    }
    if (!EnsureWindow()) {
        return false;
    }

    // 1. Drop anything left from a previous activation.
    ResetPenState(/*cancelStroke=*/true);
    speedHook_.Disable();
    EndScaledCursor(/*warpCursor=*/false);
    scaledCursorHandoffPending_ = false;
    hasMouseMoveBaseline_ = false;
    mouseMoveBaselineMatched_ = false;
    lastClipCheckTick_ = 0;
    ReleaseFullscreenResources();
    absolutePointerSeen_ = false;
    swallowedButtonUps_ = 0;

    const auto fail = [this]() {
        SetFrozenThreadPriority(false);
        ShowWindow(hwnd_, SW_HIDE);
        ReleaseFullscreenResources();
        graphics_->TrimMemory();
        active_ = false;
        return false;
    };

    // 2. Take ownership of the snapshot.
    activeMonitor_ = monitor;
    frozenFrame_ = std::move(frame);
    width_ = static_cast<UINT>(monitor.Width());
    height_ = static_cast<UINT>(monitor.Height());

    // 3. Cover the monitor's physical bounds while still hidden; the window is
    //    shown only after the first frame is on screen, so nothing flashes.
    SetWindowPos(hwnd_, HWND_TOPMOST, monitor.bounds.left, monitor.bounds.top,
                 static_cast<int>(width_), static_cast<int>(height_), SWP_NOACTIVATE);

    // 4-7. Fullscreen surfaces & vector stroke session (restored if memory is enabled).
    if (!CreateSwapChain(width_, height_) || !BindComposition() || !CreateSwapChainBitmap() ||
        !CreateInkTarget(width_, height_)) {
        return fail();
    }
    if (config_.rememberCanvasState) {
        strokeEngine_.ResumeSession(width_, height_, activeMonitor_.ScaleX(),
                                    graphics_->GetD2DFactory(), inkTarget_.Get());
    } else {
        strokeEngine_.ResetSession(width_, height_, activeMonitor_.ScaleX());
    }

    // 8. Present once, commit the visual tree, then reveal.
    if (!PresentFull()) {
        return fail();
    }

    IDCompositionDevice* dcomp = graphics_->GetDCompDevice();
    HRESULT hr = dcomp->Commit();
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: IDCompositionDevice::Commit", hr);
        return fail();
    }
    // One-shot wait so DWM has the composed frame before the window appears.
    dcomp->WaitForCommitCompletion();

    active_ = true;
    trackingMouse_ = false;
    lastInputQpc_ = NowQpc();
    SetFrozenThreadPriority(true);
    StartFrameTrace();

    // Show and raise WITHOUT activating, then give keyboard focus to the hidden
    // keyboard window. Measured on a 240 Hz FreeSync panel (48-240 Hz range,
    // IDXGIOutput::WaitForVBlank cadence while frozen and idle):
    //   - canvas as the foreground window:      240 Hz -> ~123 Hz within ~1.3 s
    //   - canvas shown but never foreground:    240 Hz steady
    //   - same, keyboard window in foreground:  240 Hz steady, all keys delivered
    // The driver treats a foreground borderless-fullscreen window as a game and
    // enables VRR. Refresh then follows this canvas's presents, which stop when
    // input stops, and the hardware cursor slows down with the panel.
    if (const HWND foreground = GetForegroundWindow();
        foreground != keyboardHwnd_ && foreground != hwnd_) {
        previousForeground_ = foreground; // handed back in Deactivate()
    }
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    TakeKeyboardFocus();

    // Explicitly restore cursor visibility after hotkey activation (cancels
    // "Hide pointer while typing" and refreshes the DWM cursor plane).
    UpdateEraserCursorAndOverlay();
    RequestCursorRefresh();
    POINT cursorPos{};
    if (GetCursorPos(&cursorPos)) {
        SetCursorPos(cursorPos.x, cursorPos.y);
    }
    // "Always" sensitivity scope: keep the modified speed across the entire
    // frozen monitor (canvas, floating dock, and config panel) right away.
    RefreshScaledCursorMode();

    // Activation glow: pops up and fades away on its own DComp visual, so the
    // swap chain keeps its single present. Failure only costs the effect.
    if (config_.showBottomGlow && config_.bottomGlowIntensity > 0.001f) {
        StartGlowAnimation();
    }
    NotifyStateChanged();
    return true;
}

void FreezeCanvas::Deactivate() {
    SetFrozenThreadPriority(false);
    DumpFrameTrace();
    // Uninstall any always-on mouse speed hook and restore native cursor/pen
    // state before the canvas disappears.
    ResetPenState(/*cancelStroke=*/true);
    speedHook_.Disable();
    EndScaledCursor(/*warpCursor=*/true);
    scaledCursorHandoffPending_ = false;
    hasMouseMoveBaseline_ = false;
    mouseMoveBaselineMatched_ = false;
    lastClipCheckTick_ = 0;
    swallowedButtonUps_ = 0;
    if (hwnd_ && GetCapture() == hwnd_) {
        ReleaseCapture();
    }
    // The root teardown below commits, so the glow needs no commit of its own.
    ReleaseGlowResources(/*commit=*/false);
    const bool wasVisible = hwnd_ && IsWindowVisible(hwnd_);
    if (hwnd_) {
        ShowWindow(hwnd_, SW_HIDE);
    }
    RestorePreviousFocus();
    ReleaseFullscreenResources();
    if (graphics_) {
        graphics_->TrimMemory();
    }
    if (wasVisible) {
        // Ensure DWM finishes compositing the hidden frame before a rapid
        // re-activation can recapture the desktop.
        DwmFlush();
    }
    active_ = false;
    trackingMouse_ = false;
}

bool FreezeCanvas::CreateSwapChain(UINT width, UINT height) {
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Stereo = FALSE;
    desc.SampleDesc = { 1, 0 };
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    desc.Flags = DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT;

    HRESULT hr = graphics_->GetDXGIFactory()->CreateSwapChainForComposition(
        graphics_->GetD3DDevice(), &desc, nullptr, &swapChain_);
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: CreateSwapChainForComposition", hr);
        return false;
    }

    ComPtr<IDXGISwapChain2> swapChain2;
    hr = swapChain_.As(&swapChain2);
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: QueryInterface(IDXGISwapChain2)", hr);
        return false;
    }
    // One queued frame keeps ink latency minimal. Measured: 2 buffers / latency 1
    // and 3 buffers / latency 2 both sustain ~240 presents/s at 240 Hz with a
    // 1 kHz mouse, so the deeper queue would only add a frame of lag.
    hr = swapChain2->SetMaximumFrameLatency(1);
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: SetMaximumFrameLatency", hr);
        return false;
    }
    frameLatencyWaitable_ = UniqueHandle(swapChain2->GetFrameLatencyWaitableObject());
    return true;
}

bool FreezeCanvas::BindComposition() {
    IDCompositionDevice* dcomp = graphics_->GetDCompDevice();

    HRESULT hr = dcomp->CreateTargetForHwnd(hwnd_, TRUE, &dcompTarget_);
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: CreateTargetForHwnd", hr);
        return false;
    }
    hr = dcomp->CreateVisual(&rootVisual_);
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: CreateVisual", hr);
        return false;
    }
    hr = rootVisual_->SetContent(swapChain_.Get());
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: IDCompositionVisual::SetContent", hr);
        return false;
    }
    // Keep this visual composed by DWM. Without a shader-level filter, DWM
    // promotes the fullscreen swap chain to Independent Flip / MPO (dropping a
    // FreeSync/VRR panel to the canvas's ~0 Hz idle present rate). WDDM 3.2+
    // hardware MPO planes can absorb a static SetOpacity(0.999f), whereas a
    // strictly non-identity ColorMatrix effect forces DWM shader composition
    // across all WDDM versions while changing 8-bit UNORM pixels by 0 LSB.
    if (IDCompositionDevice3* dcomp3 = graphics_->GetDCompDevice3()) {
        hr = dcomp3->CreateColorMatrixEffect(&dcompColorEffect_);
        if (SUCCEEDED(hr) && dcompColorEffect_) {
            const D2D1_MATRIX_5X4_F nearIdentity = D2D1::Matrix5x4F(
                0.9999f, 0.0f, 0.0f, 0.0f,
                0.0f,    1.0f, 0.0f, 0.0f,
                0.0f,    0.0f, 1.0f, 0.0f,
                0.0f,    0.0f, 0.0f, 1.0f,
                0.0f,    0.0f, 0.0f, 0.0f);
            hr = dcompColorEffect_->SetMatrix(nearIdentity);
        }
        if (SUCCEEDED(hr) && dcompColorEffect_) {
            hr = rootVisual_->SetEffect(dcompColorEffect_.Get());
        }
        if (FAILED(hr)) {
            DebugLogHr(L"FreezeCanvas: IDCompositionColorMatrixEffect", hr);
            dcompColorEffect_.Reset();
        }
    }
    if (!dcompColorEffect_) {
        hr = dcomp->CreateEffectGroup(&dcompEffectGroup_);
        if (SUCCEEDED(hr)) {
            hr = dcompEffectGroup_->SetOpacity(0.999f);
        }
        if (SUCCEEDED(hr)) {
            hr = rootVisual_->SetEffect(dcompEffectGroup_.Get());
        }
        if (FAILED(hr)) {
            DebugLogHr(L"FreezeCanvas: IDCompositionVisual::SetEffect", hr);
            dcompEffectGroup_.Reset();
        }
    }
    // Clip children to the monitor so the activation glow, which slides up
    // from below the bottom edge, never draws outside the canvas.
    hr = rootVisual_->SetClip(
        D2D1::RectF(0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_)));
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: IDCompositionVisual::SetClip", hr);
    }
    hr = dcompTarget_->SetRoot(rootVisual_.Get());
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: IDCompositionTarget::SetRoot", hr);
        return false;
    }
    return true;
}

bool FreezeCanvas::CreateSwapChainBitmap() {
    ComPtr<IDXGISurface> backBuffer;
    HRESULT hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: IDXGISwapChain1::GetBuffer", hr);
        return false;
    }

    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
        96.0f, 96.0f);

    hr = graphics_->GetD2DContext()->CreateBitmapFromDxgiSurface(backBuffer.Get(), &props, &swapChainBitmap_);
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: CreateBitmapFromDxgiSurface (back buffer)", hr);
        return false;
    }
    return true;
}

bool FreezeCanvas::CreateInkTarget(UINT width, UINT height) {
    ID2D1DeviceContext* context = graphics_->GetD2DContext();

    const D2D1_SIZE_U pixelSize = D2D1::SizeU(width, height);
    const D2D1_PIXEL_FORMAT pixelFormat =
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED);

    HRESULT hr = context->CreateCompatibleRenderTarget(nullptr, &pixelSize, &pixelFormat,
                                                       D2D1_COMPATIBLE_RENDER_TARGET_OPTIONS_NONE,
                                                       &inkTarget_);
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: CreateCompatibleRenderTarget (ink)", hr);
        return false;
    }

    inkTarget_->BeginDraw();
    inkTarget_->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    hr = inkTarget_->EndDraw();
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: clear ink target", hr);
        return false;
    }
    return true;
}

FreezeCanvas::GlowRaster FreezeCanvas::RasterizeActivationGlow(UINT width, float dipScale, float intensity) {
    GlowRaster out;
    const float s = std::clamp(dipScale, 0.5f, 4.0f);
    const float gain = std::clamp(intensity, 0.0f, 1.5f);
    if (width == 0 || gain <= 0.001f) {
        return out;
    }

    // Geometry (physical pixels). The light rises ~128 DIP at the center and
    // tapers lower toward the flanks; the surface leaves headroom above that
    // for the soft tail, plus a skirt below the bottom edge for the float.
    const float riseCenter = 128.0f * s;
    const UINT bodyRows = static_cast<UINT>(std::ceil(riseCenter * 1.9f));
    const UINT skirtRows = static_cast<UINT>(std::ceil(8.0f * s));
    out.width = width;
    out.height = bodyRows + skirtRows;
    out.skirt = skirtRows;
    out.pixels.assign(static_cast<size_t>(width) * out.height, 0u);

    // Gemini spectrum as overlapping horizontal blooms (u in -1..1 across the
    // monitor). Each lobe also sets how high the light climbs above it, so the
    // crest undulates organically instead of tracing a perfect ellipse.
    struct Lobe {
        float u;
        float sigma;
        float rise;
        float amp;
        GlowRgb color;
    };
    static constexpr Lobe kLobes[] = {
        { -0.72f, 0.15f, 0.58f, 0.95f, GlowHex(0x2E6BFF) }, // deep electric blue
        { -0.48f, 0.15f, 0.78f, 0.85f, GlowHex(0x38BDF8) }, // cyan-sky
        { -0.26f, 0.13f, 0.90f, 0.75f, GlowHex(0x5AE0FF) }, // luminous cyan
        { -0.04f, 0.17f, 1.00f, 1.00f, GlowHex(0x4285F4) }, // Gemini blue
        { 0.18f, 0.15f, 0.96f, 0.95f, GlowHex(0x7C5CFF) },  // indigo-violet
        { 0.38f, 0.14f, 0.84f, 0.90f, GlowHex(0x9B72CB) },  // Gemini violet
        { 0.57f, 0.14f, 0.70f, 1.00f, GlowHex(0xD66CC8) },  // orchid
        { 0.76f, 0.12f, 0.54f, 0.95f, GlowHex(0xD96570) },  // rose
    };
    constexpr GlowRgb kWhite{ 1.0f, 1.0f, 1.0f };
    constexpr GlowRgb kIceWhite{ 0.92f, 0.95f, 1.0f };
    constexpr GlowRgb kFrostWhite{ 0.90f, 0.93f, 1.0f };

    struct Column {
        float env = 0.0f;     // horizontal envelope, 0 outside the sweep
        float invRise = 0.0f; // 1 / local rise height
        float rimAmp = 0.0f;  // caustic rim strength
        float crest = 0.0f;   // rim height above the bottom edge
        float crest2 = 0.0f;  // faint secondary refraction line
        GlowRgb high{};       // saturated spectrum color (upper glow)
        GlowRgb low{};        // brighter, icier color near the edge
        GlowRgb frost{};      // milky glass veil tint
        GlowRgb rim{};        // specular meniscus tint
    };
    std::vector<Column> cols(width);

    const float halfW = static_cast<float>(width) * 0.5f;
    constexpr float kSweepHalfSpan = 0.90f; // fades to 0 at 90% of the half width
    const float crestLift = 7.5f * s;
    for (UINT x = 0; x < width; ++x) {
        const float u = (static_cast<float>(x) + 0.5f - halfW) / halfW;
        const float su = std::min(std::abs(u) / kSweepHalfSpan, 1.0f);
        const float env = 1.0f - GlowSmoothStep(0.28f, 1.0f, su);
        if (env <= 0.0f) {
            continue;
        }
        float wSum = 0.0f;
        float riseSum = 0.0f;
        GlowRgb cSum{ 0.0f, 0.0f, 0.0f };
        for (const Lobe& lobe : kLobes) {
            const float k = (u - lobe.u) / lobe.sigma;
            const float w = lobe.amp * std::exp(-0.5f * k * k);
            wSum += w;
            riseSum += w * lobe.rise;
            cSum.r += w * lobe.color.r;
            cSum.g += w * lobe.color.g;
            cSum.b += w * lobe.color.b;
        }
        const float invW = 1.0f / std::max(wSum, 1e-6f);
        const GlowRgb c{ cSum.r * invW, cSum.g * invW, cSum.b * invW };
        const float arch = 0.55f + 0.45f * (1.0f - su * su);
        const float rise = std::max(riseCenter * riseSum * invW * arch, 4.0f * s);
        const float bow = (1.0f - su * su) * (1.0f - su * su);
        // Gentle caustic shimmer along the rim.
        const float caustic = 0.80f + 0.20f * std::cos(u * 9.0f + 0.5f);

        Column& col = cols[x];
        col.env = env;
        col.invRise = 1.0f / rise;
        col.rimAmp = std::pow(env, 1.15f) * caustic;
        col.crest = crestLift * bow;
        col.crest2 = col.crest * 1.8f + 2.5f * s;
        col.high = c;
        col.low = GlowMix(c, kIceWhite, 0.28f);
        col.frost = GlowMix(c, kFrostWhite, 0.55f);
        col.rim = GlowMix(c, kWhite, 0.62f);
    }

    // Vertical profiles in t = height / local rise, tabulated.
    constexpr int kLutSize = 2048;
    constexpr float kLutMaxT = 4.0f;
    constexpr float kLutScale = static_cast<float>(kLutSize - 1) / kLutMaxT;
    std::vector<float> bodyLut(kLutSize);
    std::vector<float> veilLut(kLutSize);
    std::vector<float> lowMixLut(kLutSize);
    for (int i = 0; i < kLutSize; ++i) {
        const float t = static_cast<float>(i) / kLutScale;
        bodyLut[static_cast<size_t>(i)] = 0.62f * std::exp(-2.0f * t * t) + 0.36f * std::exp(-2.0f * t);
        veilLut[static_cast<size_t>(i)] = 0.13f * std::exp(-1.15f * t);
        lowMixLut[static_cast<size_t>(i)] = std::exp(-2.6f * t);
    }
    const float bodyPeak = bodyLut[0];

    // Light vs. occlusion: the glow dims what it covers less than it adds, so
    // it reads as emitted light over dark scenes yet still tints light ones.
    constexpr float kBodyOcclusion = 0.80f;
    constexpr float kVeilOcclusion = 0.50f;
    constexpr float kRimOcclusion = 0.72f;
    constexpr float kDotOcclusion = 0.80f;

    // Caustic rim widths.
    const float rimCore = std::max(0.85f * s, 0.75f);
    const float rimHalo = 3.5f * s;
    const float rimLine2 = std::max(0.7f * s, 0.6f);
    const float rimZoneTop = crestLift * 1.8f + 2.5f * s + 4.0f * rimHalo;

    // Staggered (hex) micro-dot matrix anchored to the bottom edge.
    const float pitch = std::max(5.0f, std::round(6.0f * s));
    const float rowStep = pitch * 0.8660254f;
    const float dotMaxRadius = (0.42f + 0.62f) * 1.35f * s + 0.5f;

    const float topFadeStart = static_cast<float>(bodyRows) * 0.62f;
    const float topFadeEnd = static_cast<float>(bodyRows);

    for (UINT py = 0; py < out.height; ++py) {
        // Height above the monitor's bottom edge (negative inside the skirt,
        // which repeats the edge so a lifted glow never shows a gap).
        const float d = static_cast<float>(bodyRows) - (static_cast<float>(py) + 0.5f);
        const float dBody = std::max(d, 0.0f);
        const float topFade = 1.0f - GlowSmoothStep(topFadeStart, topFadeEnd, d);
        if (topFade <= 0.0f) {
            continue;
        }
        const bool inRimZone = d < rimZoneTop;
        const float gy = std::max(d, 0.0f);
        const int dotRow0 = static_cast<int>(std::floor(gy / rowStep - 0.5f));

        uint32_t* row = out.pixels.data() + static_cast<size_t>(py) * width;
        for (UINT x = 0; x < width; ++x) {
            const Column& col = cols[x];
            if (col.env <= 0.0f) {
                continue;
            }
            const float t = dBody * col.invRise;
            const size_t li = static_cast<size_t>(std::min(t * kLutScale, static_cast<float>(kLutSize - 1)));
            const float body = bodyLut[li] * col.env * topFade;
            const float veil = veilLut[li] * col.env * topFade;
            if (!inRimZone && body + veil < 0.0015f) {
                continue;
            }

            const GlowRgb base = GlowMix(col.high, col.low, lowMixLut[li]);
            float r = base.r * body + col.frost.r * veil;
            float g = base.g * body + col.frost.g * veil;
            float b = base.b * body + col.frost.b * veil;
            float a = body * kBodyOcclusion + veil * kVeilOcclusion;

            // Glass rim: a crisp specular meniscus hugging the bottom edge,
            // a bright fill below it and a faint second refraction line.
            if (inRimZone) {
                const float dist = d - col.crest;
                const float kc = dist / rimCore;
                const float kh = dist / rimHalo;
                const float k2 = (d - col.crest2) / rimLine2;
                const float rim = col.rimAmp * (0.90f * std::exp(-kc * kc) + 0.30f * std::exp(-kh * kh));
                const float meniscus = col.rimAmp * 0.32f *
                                       (1.0f - GlowSmoothStep(-1.5f * rimCore, rimCore, dist));
                const float line2 = col.rimAmp * col.env * 0.16f * std::exp(-k2 * k2);
                const float light = rim + meniscus + line2;
                r += col.rim.r * light;
                g += col.rim.g * light;
                b += col.rim.b * light;
                a += light * kRimOcclusion;
            }

            // Dot matrix, tinted by the spectrum; radius and alpha both follow
            // the glow falloff, and a few dots sparkle brighter.
            const float e = body / bodyPeak;
            if (e > 0.0015f) {
                const float gx = static_cast<float>(x) + 0.5f;
                float bestDist2 = 1e9f;
                int bestRow = 0;
                int bestCol = 0;
                for (int dr = 0; dr <= 1; ++dr) {
                    const int dotRow = dotRow0 + dr;
                    const float cy = (static_cast<float>(dotRow) + 0.5f) * rowStep;
                    const float xOffset = (dotRow & 1) != 0 ? pitch * 0.5f : 0.0f;
                    const float colIndex = std::round((gx - xOffset) / pitch);
                    const float cx = colIndex * pitch + xOffset;
                    const float dx = gx - cx;
                    const float dy = gy - cy;
                    const float dist2 = dx * dx + dy * dy;
                    if (dist2 < bestDist2) {
                        bestDist2 = dist2;
                        bestRow = dotRow;
                        bestCol = static_cast<int>(colIndex);
                    }
                }
                if (bestDist2 < dotMaxRadius * dotMaxRadius) {
                    const uint32_t h = GlowDotHash(bestRow, bestCol);
                    const float h1 = static_cast<float>(h & 0xFFFFu) / 65535.0f;
                    const bool sparkle = (h >> 16) % 100u < 6u;
                    const float sqrtE = std::sqrt(e);
                    const float radius = (0.42f + 0.62f * sqrtE) * s * (sparkle ? 1.35f : 1.0f);
                    const float cov = std::clamp(radius + 0.5f - std::sqrt(bestDist2), 0.0f, 1.0f);
                    if (cov > 0.0f) {
                        const float bright = (0.55f + 0.45f * h1) * (sparkle ? 1.7f : 1.0f);
                        // Fade in from the cutoff so the matrix has no edge.
                        const float da = cov * bright * 0.62f * std::pow(e, 0.7f) *
                                         GlowSmoothStep(0.0015f, 0.03f, e);
                        const GlowRgb dotColor = GlowMix(base, kWhite, sparkle ? 0.70f : 0.42f);
                        r += dotColor.r * da;
                        g += dotColor.g * da;
                        b += dotColor.b * da;
                        a += da * kDotOcclusion;
                    }
                }
            }

            const float dither = GlowDither(x, py);
            const uint32_t aByte = GlowToByte(GlowSoftClip(a * gain), dither);
            const uint32_t rByte = GlowToByte(GlowSoftClip(r * gain), dither);
            const uint32_t gByte = GlowToByte(GlowSoftClip(g * gain), dither);
            const uint32_t bByte = GlowToByte(GlowSoftClip(b * gain), dither);
            row[x] = (aByte << 24) | (rByte << 16) | (gByte << 8) | bByte;
        }
    }
    return out;
}

bool FreezeCanvas::RenderGlowSurface(const GlowRaster& raster) {
    ID2D1DeviceContext* context = graphics_->GetD2DContext();
    const float surfaceW = static_cast<float>(raster.width);
    const float surfaceH = static_cast<float>(raster.height);

    const D2D1_BITMAP_PROPERTIES1 sourceProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    ComPtr<ID2D1Bitmap1> source;
    HRESULT hr = context->CreateBitmap(D2D1::SizeU(raster.width, raster.height), raster.pixels.data(),
                                       raster.width * 4u, &sourceProps, &source);
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: CreateBitmap (glow)", hr);
        return false;
    }

    // The surface may live inside a DComp atlas texture: draw at `offset`.
    POINT offset{};
    ComPtr<IDXGISurface> dxgiSurface;
    hr = glowSurface_->BeginDraw(nullptr, IID_PPV_ARGS(&dxgiSurface), &offset);
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: IDCompositionSurface::BeginDraw (glow)", hr);
        return false;
    }

    const D2D1_BITMAP_PROPERTIES1 targetProps = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    ComPtr<ID2D1Bitmap1> target;
    hr = context->CreateBitmapFromDxgiSurface(dxgiSurface.Get(), &targetProps, &target);
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: CreateBitmapFromDxgiSurface (glow)", hr);
        glowSurface_->EndDraw();
        return false;
    }

    const float ox = static_cast<float>(offset.x);
    const float oy = static_cast<float>(offset.y);
    context->SetTarget(target.Get());
    context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    context->BeginDraw();
    context->SetTransform(D2D1::Matrix3x2F::Identity());
    context->PushAxisAlignedClip(D2D1::RectF(ox, oy, ox + surfaceW, oy + surfaceH),
                                 D2D1_ANTIALIAS_MODE_ALIASED);
    context->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    context->SetTransform(D2D1::Matrix3x2F::Translation(ox, oy));
    const D2D1_RECT_F local = D2D1::RectF(0.0f, 0.0f, surfaceW, surfaceH);
    context->DrawBitmap(source.Get(), &local, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr,
                        nullptr);
    context->PopAxisAlignedClip();
    hr = context->EndDraw();
    context->SetTransform(D2D1::Matrix3x2F::Identity());
    // Never leave the shared context targeting the DComp surface.
    context->SetTarget(nullptr);
    target.Reset();

    const HRESULT endHr = glowSurface_->EndDraw();
    if (FAILED(hr)) {
        DebugLogHr(L"FreezeCanvas: EndDraw (glow)", hr);
        return false;
    }
    if (FAILED(endHr)) {
        DebugLogHr(L"FreezeCanvas: IDCompositionSurface::EndDraw (glow)", endHr);
        return false;
    }
    return true;
}

bool FreezeCanvas::StartGlowAnimation() {
    ReleaseGlowResources(/*commit=*/false);
    if (!graphics_ || !rootVisual_ || width_ == 0 || height_ == 0 || !config_.showBottomGlow ||
        config_.bottomGlowIntensity <= 0.001f) {
        return false;
    }
    IDCompositionDevice* dcomp = graphics_->GetDCompDevice();
    const auto fail = [this, dcomp](const wchar_t* what, HRESULT hr) {
        DebugLogHr(what, hr);
        ReleaseGlowResources(/*commit=*/false);
        dcomp->Commit();
        return false;
    };

    const float scale = activeMonitor_.ScaleY();
    const GlowRaster raster = RasterizeActivationGlow(width_, scale, config_.bottomGlowIntensity);
    if (raster.height == 0 || raster.pixels.empty()) {
        return false;
    }
    glowSurfaceHeight_ = raster.height;

    HRESULT hr = dcomp->CreateSurface(width_, glowSurfaceHeight_, DXGI_FORMAT_B8G8R8A8_UNORM,
                                      DXGI_ALPHA_MODE_PREMULTIPLIED, &glowSurface_);
    if (FAILED(hr)) {
        return fail(L"FreezeCanvas: CreateSurface (glow)", hr);
    }
    if (!RenderGlowSurface(raster)) {
        return fail(L"FreezeCanvas: RenderGlowSurface", E_FAIL);
    }

    hr = dcomp->CreateVisual(&glowVisual_);
    if (SUCCEEDED(hr)) {
        hr = glowVisual_->SetContent(glowSurface_.Get());
    }
    if (FAILED(hr)) {
        return fail(L"FreezeCanvas: CreateVisual / SetContent (glow)", hr);
    }
    hr = dcomp->CreateEffectGroup(&glowEffectGroup_);
    if (SUCCEEDED(hr)) {
        hr = dcomp->CreateScaleTransform(&glowScale_);
    }
    if (FAILED(hr)) {
        return fail(L"FreezeCanvas: CreateEffectGroup / CreateScaleTransform (glow)", hr);
    }

    // Resting position: the surface's skirt hangs just below the bottom edge,
    // and the scale pivot sits flush on the bottom-center of the monitor so the
    // glow blooms organically up and outward out of the edge with zero gap.
    const float dip = scale;
    const float bottomLocalY = static_cast<float>(raster.height - raster.skirt);
    const float baseY = static_cast<float>(height_) - bottomLocalY;
    const float popY = baseY + kGlowPopOffsetDip * dip;

    ComPtr<IDCompositionAnimation> offsetAnim;
    ComPtr<IDCompositionAnimation> scaleXAnim;
    ComPtr<IDCompositionAnimation> scaleYAnim;
    ComPtr<IDCompositionAnimation> opacityAnim;
    hr = dcomp->CreateAnimation(&offsetAnim);
    if (SUCCEEDED(hr)) {
        hr = dcomp->CreateAnimation(&scaleXAnim);
    }
    if (SUCCEEDED(hr)) {
        hr = dcomp->CreateAnimation(&scaleYAnim);
    }
    if (SUCCEEDED(hr)) {
        hr = dcomp->CreateAnimation(&opacityAnim);
    }
    if (FAILED(hr)) {
        return fail(L"FreezeCanvas: CreateAnimation (glow)", hr);
    }

    // Snappy organic light bloom:
    //  - Fast ignition (0.10 s) + rapid upward/outward bloom (0.14 s)
    //  - C1-continuous organic crest and swift, smooth dissipation (0.72 s)
    const HRESULT animHr[] = {
        AddCubicEaseOut(offsetAnim.Get(), 0.0, kGlowOffsetSettleEnd, popY, baseY),
        offsetAnim->End(kGlowOffsetSettleEnd, baseY),

        AddHermite(scaleXAnim.Get(), 0.0, kGlowBloomEnd, 0.70f, 1.02f, 4.6f, 0.32f),
        AddHermite(scaleXAnim.Get(), kGlowBloomEnd, kGlowTotalEnd - kGlowBloomEnd, 1.02f, 1.10f, 0.32f, 0.0f),
        scaleXAnim->End(kGlowTotalEnd, 1.10f),

        AddHermite(scaleYAnim.Get(), 0.0, kGlowBloomEnd, 0.10f, 1.06f, 14.5f, 0.45f),
        AddHermite(scaleYAnim.Get(), kGlowBloomEnd, kGlowTotalEnd - kGlowBloomEnd, 1.06f, 0.80f, 0.45f, 0.0f),
        scaleYAnim->End(kGlowTotalEnd, 0.80f),

        AddCubicEaseOut(opacityAnim.Get(), 0.0, kGlowOpacityPeakEnd, 0.0f, 1.0f),
        AddHermite(opacityAnim.Get(), kGlowOpacityPeakEnd, kGlowOpacityHoldEnd - kGlowOpacityPeakEnd,
                   1.0f, 0.90f, 0.0f, -1.55f),
        AddHermite(opacityAnim.Get(), kGlowOpacityHoldEnd, kGlowTotalEnd - kGlowOpacityHoldEnd,
                   0.90f, 0.0f, -1.55f, 0.0f),
        opacityAnim->End(kGlowTotalEnd, 0.0f),
    };
    for (const HRESULT segmentHr : animHr) {
        if (FAILED(segmentHr)) {
            return fail(L"FreezeCanvas: IDCompositionAnimation segment (glow)", segmentHr);
        }
    }

    hr = glowScale_->SetCenterX(static_cast<float>(width_) * 0.5f);
    if (SUCCEEDED(hr)) {
        hr = glowScale_->SetCenterY(bottomLocalY);
    }
    if (SUCCEEDED(hr)) {
        hr = glowScale_->SetScaleX(scaleXAnim.Get());
    }
    if (SUCCEEDED(hr)) {
        hr = glowScale_->SetScaleY(scaleYAnim.Get());
    }
    if (SUCCEEDED(hr)) {
        hr = glowVisual_->SetTransform(glowScale_.Get());
    }
    if (SUCCEEDED(hr)) {
        hr = glowVisual_->SetOffsetX(0.0f);
    }
    if (SUCCEEDED(hr)) {
        hr = glowVisual_->SetOffsetY(offsetAnim.Get());
    }
    if (SUCCEEDED(hr)) {
        hr = glowEffectGroup_->SetOpacity(opacityAnim.Get());
    }
    if (SUCCEEDED(hr)) {
        hr = glowVisual_->SetEffect(glowEffectGroup_.Get());
    }
    if (SUCCEEDED(hr)) {
        // Topmost child; the root's own content (the swap chain) stays below.
        hr = rootVisual_->AddVisual(glowVisual_.Get(), TRUE, nullptr);
    }
    if (FAILED(hr)) {
        return fail(L"FreezeCanvas: bind glow visual", hr);
    }

    // Animations start on commit; DWM runs them without any canvas presents.
    hr = dcomp->Commit();
    if (FAILED(hr)) {
        return fail(L"FreezeCanvas: IDCompositionDevice::Commit (glow)", hr);
    }
    if (hwnd_ && SetTimer(hwnd_, kGlowCleanupTimerId, kGlowCleanupDelayMs, nullptr) != 0) {
        glowTimerArmed_ = true;
    }
    return true;
}

void FreezeCanvas::ReleaseGlowResources(bool commit) {
    if (glowTimerArmed_) {
        if (hwnd_) {
            KillTimer(hwnd_, kGlowCleanupTimerId);
        }
        glowTimerArmed_ = false;
    }
    const bool hadGlow = glowVisual_ || glowSurface_ || glowEffectGroup_ || glowScale_;
    if (glowVisual_) {
        if (rootVisual_) {
            rootVisual_->RemoveVisual(glowVisual_.Get());
        }
        glowVisual_->SetTransform(nullptr);
        glowVisual_->SetEffect(nullptr);
        glowVisual_->SetContent(nullptr);
    }
    glowScale_.Reset();
    glowVisual_.Reset();
    glowEffectGroup_.Reset();
    glowSurface_.Reset();
    glowSurfaceHeight_ = 0;

    if (commit && hadGlow && graphics_) {
        if (IDCompositionDevice* dcomp = graphics_->GetDCompDevice()) {
            dcomp->Commit();
        }
    }
}

void FreezeCanvas::ReleaseFullscreenResources() {
    if (graphics_ && graphics_->GetD2DContext()) {
        graphics_->GetD2DContext()->SetTarget(nullptr);
    }

    // Detach the activation glow first; the root teardown below commits.
    ReleaseGlowResources(/*commit=*/false);

    IDCompositionDevice* dcomp = graphics_ ? graphics_->GetDCompDevice() : nullptr;
    const bool hadComposition = dcompTarget_ || rootVisual_;
    if (rootVisual_) {
        rootVisual_->SetEffect(nullptr);
        rootVisual_->SetContent(nullptr);
    }
    if (dcompTarget_) {
        dcompTarget_->SetRoot(nullptr);
    }
    if (hadComposition && dcomp) {
        dcomp->Commit();
    }

    dcompTarget_.Reset();
    dcompColorEffect_.Reset();
    dcompEffectGroup_.Reset();
    rootVisual_.Reset();
    if (hadComposition && dcomp) {
        // Flush the target's destruction so the HWND can be re-targeted on
        // the next activation.
        dcomp->Commit();
    }

    strokeEngine_.ClearDeviceResources();
    if (config_.rememberCanvasState) {
        strokeEngine_.PauseSession();
    } else {
        strokeEngine_.ResetSession(0, 0, 1.0f);
    }

    inkTarget_.Reset();
    swapChainBitmap_.Reset();
    frameLatencyWaitable_.Reset();
    swapChain_.Reset();
    frozenFrame_.Reset();
    traceGpuQuery_.Reset();
    traceGpuQueryPending_ = false;

    width_ = 0;
    height_ = 0;
    presentCount_ = 0;
    latencyTokenHeld_ = false;
    lastInputQpc_ = 0;
    lastPresentQpc_ = 0;
}

bool FreezeCanvas::IsActive() const {
    return active_;
}

bool FreezeCanvas::IsDrawing() const noexcept {
    return active_ && strokeEngine_.IsDrawing();
}

bool FreezeCanvas::IsPenOverCanvas() const noexcept {
    return active_ && (penInRange_ || activePenId_ != 0);
}

HWND FreezeCanvas::GetHwnd() const {
    return hwnd_;
}

HWND FreezeCanvas::GetKeyboardHwnd() const {
    return keyboardHwnd_;
}

void FreezeCanvas::TakeKeyboardFocus() {
    if (!keyboardHwnd_) {
        return;
    }
    if (GetForegroundWindow() != keyboardHwnd_) {
        SetForegroundWindow(keyboardHwnd_);
    }
    SetFocus(keyboardHwnd_);
}

void FreezeCanvas::RestorePreviousFocus() {
    const HWND previous = std::exchange(previousForeground_, nullptr);
    if (!keyboardHwnd_ || GetForegroundWindow() != keyboardHwnd_) {
        return; // the user already moved focus elsewhere; leave it there
    }
    // Hiding a foreground window lets Windows pick the next one, but the hidden
    // keyboard window stays foreground, so hand focus back explicitly.
    const bool previousUsable = previous && IsWindow(previous) && IsWindowVisible(previous);
    const HWND target = previousUsable ? previous : GetShellWindow();
    if (target) {
        SetForegroundWindow(target);
    }
}

HCURSOR FreezeCanvas::GetToolCursor() const {
    if (penInRange_ || activePenId_ != 0) {
        // Keeping IDC_ARROW while a stylus is active lets Windows Ink render
        // its native pen dot cursor cleanly without flickering.
        return CursorManager::Arrow();
    }
    const ToolType tool = strokeEngine_.GetState().tool;
    if (tool == ToolType::Eraser) {
        return cursorManager_.GetEraserCursor();
    }
    if (tool == ToolType::Lasso) {
        // Resolved live from the cursor position, so crossing a corner handle,
        // the selection box edge, or changing the selection updates it on the
        // next WM_SETCURSOR (and flipping past an anchor swaps the diagonal).
        const auto scaleCursor = [](SelectionHandle handle) {
            return (handle == SelectionHandle::TopLeft || handle == SelectionHandle::BottomRight)
                       ? CursorManager::SizeNWSE()
                       : CursorManager::SizeNESW();
        };
        if (strokeEngine_.IsScalingSelection()) {
            return scaleCursor(strokeEngine_.ActiveScaleHandle());
        }
        if (strokeEngine_.IsDraggingSelection()) {
            return CursorManager::Move();
        }
        if (!strokeEngine_.IsSelecting()) {
            const D2D1_POINT_2F pt = ScreenToCanvas(CurrentPointerScreenPos());
            const SelectionHandle handle = strokeEngine_.HitTestSelectionHandle(pt);
            if (handle != SelectionHandle::None) {
                return scaleCursor(handle);
            }
            if (strokeEngine_.IsPointInSelection(pt)) {
                return CursorManager::Move();
            }
        }
        return CursorManager::Cross();
    }
    return CursorManager::NativePen();
}

HCURSOR FreezeCanvas::GetCanvasCursor() const {
    if (scaledCursorActive_) {
        return nullptr; // StrokeEngine draws the software cursor
    }
    // Pen input keeps IDC_ARROW so Windows Ink renders its native dot cursor
    // cleanly; mouse input uses the native Windows pen cursor (or the hardware
    // 32-bit ARGB eraser ring cursor).
    if (penInRange_ || activePenId_ != 0 || CursorManager::IsPenOrTouchMouseMessage()) {
        return CursorManager::Arrow();
    }
    return GetToolCursor();
}

// While a mouse stroke holds the capture Windows sends no WM_SETCURSOR, so
// whatever shape was last set (e.g. a toolbox / wheel hand) would stick for
// the whole stroke. Re-assert the canvas cursor instead.
void FreezeCanvas::EnforceCanvasCursor() const {
    const HCURSOR wanted = GetCanvasCursor();
    if (GetCursor() != wanted) {
        SetCursor(wanted);
    }
}

POINT FreezeCanvas::CurrentPointerScreenPos() const {
    const RECT& bounds = activeMonitor_.bounds;
    const auto toScreen = [&bounds](D2D1_POINT_2F p) {
        return POINT{ bounds.left + std::lround(p.x), bounds.top + std::lround(p.y) };
    };
    if (scaledCursorActive_) {
        return toScreen(virtualPos_); // the hidden OS cursor is pinned under it
    }
    if (penInRange_ || activePenId_ != 0) {
        // A hovering pen is the pointer the user is looking at; the OS cursor
        // may be suppressed or still parked where the mouse left it.
        return toScreen(lastPointerPos_);
    }
    POINT pt{};
    if (GetCursorPos(&pt)) {
        return pt;
    }
    return POINT{ (bounds.left + bounds.right) / 2, (bounds.top + bounds.bottom) / 2 };
}

D2D1_POINT_2F FreezeCanvas::ScreenToCanvas(POINT screenPt) const noexcept {
    return D2D1::Point2F(static_cast<float>(screenPt.x - activeMonitor_.bounds.left),
                         static_cast<float>(screenPt.y - activeMonitor_.bounds.top));
}

void FreezeCanvas::UpdateEraserCursorAndOverlay() {
    const float scale = activeMonitor_.IsValid() ? activeMonitor_.ScaleX() : 1.0f;
    const float radiusPx = std::max(
        GetStrokeWidthPx(ToolType::Eraser, strokeEngine_.GetState().size, scale, config_) * 0.5f, 2.0f);
    cursorManager_.EnsureEraserCursor(radiusPx, scale, config_.eraserWholeStroke);
    const bool useHardwareRing =
        active_ && !penInRange_ && activePenId_ == 0 && !scaledCursorActive_ && cursorManager_.HasHardwareEraserRing();
    strokeEngine_.SetHardwareEraserRing(useHardwareRing);
}

void FreezeCanvas::RequestCursorRefresh() const {
    if (const CursorRefreshCallback cb = onCursorRefresh_) {
        cb();
        return;
    }
    if (!active_ || !hwnd_) {
        return;
    }
    POINT pt{};
    if (scaledCursorActive_ || (GetCursorPos(&pt) && PtInRect(&activeMonitor_.bounds, pt))) {
        SendMessageW(hwnd_, WM_SETCURSOR, reinterpret_cast<WPARAM>(hwnd_),
                     MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
    }
}

const MonitorInfo& FreezeCanvas::GetActiveMonitor() const {
    return activeMonitor_;
}

const ToolState& FreezeCanvas::GetToolState() const noexcept {
    return strokeEngine_.GetState();
}

void FreezeCanvas::SetConfig(const AppConfig& config) {
    AppConfig sanitized = config;
    sanitized.Sanitize();

    const bool glowChanged =
        sanitized.showBottomGlow != config_.showBottomGlow ||
        !FloatNearlyEqual(sanitized.bottomGlowIntensity, config_.bottomGlowIntensity);
    const bool sensitivityScopeChanged =
        sanitized.sensitivityAlwaysWhileFrozen != config_.sensitivityAlwaysWhileFrozen ||
        !FloatNearlyEqual(sanitized.drawingSensitivity, config_.drawingSensitivity);
    const bool eraserStyleChanged =
        sanitized.eraserWholeStroke != config_.eraserWholeStroke ||
        sanitized.eraserSizesDip != config_.eraserSizesDip;
    const bool rememberDisabled = config_.rememberCanvasState && !sanitized.rememberCanvasState;
    config_ = sanitized;
    strokeEngine_.SetConfig(config_);
    if (!active_ && rememberDisabled) {
        strokeEngine_.ResetSession(0, 0, 1.0f);
    }

    if (active_ && eraserStyleChanged) {
        UpdateEraserCursorAndOverlay();
        if (strokeEngine_.GetState().tool == ToolType::Eraser) {
            RequestCursorRefresh();
        }
    }
    if (active_ && sensitivityScopeChanged) {
        RefreshScaledCursorMode();
    }

    // Live glow feedback: the glow lives on its own DComp visual, so changing
    // it never presents the canvas. Enabling or retuning replays the pulse.
    if (active_ && glowChanged && rootVisual_) {
        if (!config_.showBottomGlow || config_.bottomGlowIntensity <= 0.001f) {
            ReleaseGlowResources(/*commit=*/true);
        } else {
            StartGlowAnimation();
        }
    }
}

const AppConfig& FreezeCanvas::GetConfig() const noexcept {
    return config_;
}

void FreezeCanvas::SetTool(ToolType tool) {
    if (tool != ToolType::Eraser) {
        lastNonEraserTool_ = tool; // target of the hotkeyToggleEraser round trip
    }
    strokeEngine_.SetTool(tool);
    EndScaledCursorIfIdle(); // switching tools mid-drag commits the stroke
    UpdateEraserCursorAndOverlay();
    if (scaledCursorActive_) {
        // The OS cursor is hidden and pinned; the eraser ring follows
        // the software cursor instead.
        strokeEngine_.UpdateCursor(virtualPos_, true);
    } else {
        RequestCursorRefresh();
    }
    NotifyStateChanged();
}

void FreezeCanvas::SetColorIndex(int colorIndex) {
    strokeEngine_.SetColorIndex(colorIndex);
    NotifyStateChanged();
}

void FreezeCanvas::SetBrushSize(BrushSize size) {
    strokeEngine_.SetBrushSize(size);
    if (active_ && strokeEngine_.GetState().tool == ToolType::Eraser) {
        UpdateEraserCursorAndOverlay();
        RequestCursorRefresh();
    }
    NotifyStateChanged();
}

bool FreezeCanvas::Undo() {
    if (!active_ || !graphics_ || !inkTarget_) {
        return false;
    }
    if (!strokeEngine_.Undo(graphics_->GetD2DFactory(), inkTarget_.Get())) {
        return false;
    }
    EndScaledCursorIfIdle(); // undo mid-drag drops the stroke in progress
    const bool ok = FlushPendingRender(false);
    NotifyStateChanged();
    if (strokeEngine_.GetState().tool == ToolType::Lasso) {
        RequestCursorRefresh();
    }
    return ok;
}

bool FreezeCanvas::Redo() {
    if (!active_ || !graphics_ || !inkTarget_) {
        return false;
    }
    if (!strokeEngine_.Redo(graphics_->GetD2DFactory(), inkTarget_.Get())) {
        return false;
    }
    EndScaledCursorIfIdle();
    const bool ok = FlushPendingRender(false);
    NotifyStateChanged();
    if (strokeEngine_.GetState().tool == ToolType::Lasso) {
        RequestCursorRefresh();
    }
    return ok;
}

bool FreezeCanvas::ClearAll() {
    if (!active_ || !inkTarget_) {
        return false;
    }
    if (!strokeEngine_.ClearAll(inkTarget_.Get())) {
        return false;
    }
    EndScaledCursorIfIdle();
    const bool ok = FlushPendingRender(false);
    NotifyStateChanged();
    if (strokeEngine_.GetState().tool == ToolType::Lasso) {
        RequestCursorRefresh();
    }
    return ok;
}

size_t FreezeCanvas::GetStrokeCount() const noexcept {
    return strokeEngine_.GetStrokeCount();
}

bool FreezeCanvas::FinishSelectionEdit(bool changed) {
    if (!changed) {
        return false;
    }
    EndScaledCursorIfIdle();
    FlushPendingRender(false);
    NotifyStateChanged();
    RequestCursorRefresh(); // the pointer may now be over (or off) the selection box
    return true;
}

bool FreezeCanvas::DuplicateSelection() {
    return active_ && FinishSelectionEdit(strokeEngine_.DuplicateSelection());
}

bool FreezeCanvas::CopySelection() {
    return active_ && FinishSelectionEdit(strokeEngine_.CopySelection());
}

bool FreezeCanvas::CutSelection() {
    return active_ && FinishSelectionEdit(strokeEngine_.CutSelection());
}

bool FreezeCanvas::PasteSelection(bool atCursor) {
    if (!active_ || !strokeEngine_.HasClipboard()) {
        return false;
    }
    if (strokeEngine_.GetState().tool != ToolType::Lasso) {
        SetTool(ToolType::Lasso); // pasted strokes arrive selected, ready to drag
    }
    D2D1_POINT_2F target{};
    bool useTarget = false;
    if (atCursor) {
        const POINT pt = CurrentPointerScreenPos();
        if (PtInRect(&activeMonitor_.bounds, pt) && !IsPointOverUi(pt)) {
            target = ScreenToCanvas(pt);
            useTarget = true;
        }
    }
    return FinishSelectionEdit(strokeEngine_.PasteClipboard(useTarget ? &target : nullptr));
}

bool FreezeCanvas::DeleteSelection() {
    return active_ && FinishSelectionEdit(strokeEngine_.DeleteSelection());
}

bool FreezeCanvas::SelectAllStrokes() {
    if (!active_) {
        return false;
    }
    if (strokeEngine_.GetState().tool != ToolType::Lasso) {
        SetTool(ToolType::Lasso);
    }
    return FinishSelectionEdit(strokeEngine_.SelectAll());
}

bool FreezeCanvas::ClearSelection() {
    return active_ && FinishSelectionEdit(strokeEngine_.ClearSelection());
}

bool FreezeCanvas::HasSelection() const noexcept {
    return active_ && strokeEngine_.HasSelection();
}

bool FreezeCanvas::NudgeSelection(float dxDip, float dyDip) {
    const float scale = activeMonitor_.IsValid() ? activeMonitor_.ScaleX() : 1.0f;
    return active_ && FinishSelectionEdit(strokeEngine_.NudgeSelection(dxDip * scale, dyDip * scale));
}

bool FreezeCanvas::HasPendingRender() const noexcept {
    return active_ && strokeEngine_.HasPendingUpdate();
}

bool FreezeCanvas::HasLatencyTokenHeld() const noexcept {
    return latencyTokenHeld_;
}

bool FreezeCanvas::FlushPendingRender(bool alreadyWaitedForLatency,
                                      bool waitForLatency,
                                      double waitMs,
                                      bool waitTimedOut) {
    if (alreadyWaitedForLatency) {
        latencyTokenHeld_ = true;
    }
    if (!active_ || !graphics_ || !inkTarget_ || !swapChain_) {
        return false;
    }
    const ToolState prev = strokeEngine_.GetState();

    const int64_t flushStartQpc = frameTraceEnabled_ ? NowQpc() : 0;
    const DirtyUpdate update =
        strokeEngine_.FlushToInkTarget(graphics_->GetD2DFactory(), inkTarget_.Get());
    if (frameTraceEnabled_) {
        tracePendingWaitMs_ = waitMs;
        tracePendingWaitTimedOut_ = waitTimedOut;
        tracePendingFlushMs_ = QpcTicksToMs(NowQpc() - flushStartQpc);
    }

    bool ok = true;
    if (update.needsRender) {
        if (update.fullRedraw || presentCount_ == 0) {
            ok = PresentInternal(nullptr, waitForLatency);
        } else {
            RECT clamped{};
            clamped.left = std::clamp<LONG>(update.dirtyRect.left, 0, static_cast<LONG>(width_));
            clamped.top = std::clamp<LONG>(update.dirtyRect.top, 0, static_cast<LONG>(height_));
            clamped.right = std::clamp<LONG>(update.dirtyRect.right, 0, static_cast<LONG>(width_));
            clamped.bottom = std::clamp<LONG>(update.dirtyRect.bottom, 0, static_cast<LONG>(height_));
            if (clamped.right > clamped.left && clamped.bottom > clamped.top) {
                ok = PresentInternal(&clamped, waitForLatency);
            }
        }
    }
    if (frameTraceEnabled_) {
        tracePendingWaitMs_ = 0.0;
        tracePendingWaitTimedOut_ = false;
        tracePendingFlushMs_ = 0.0;
    }

    const ToolState& now = strokeEngine_.GetState();
    if (now.canUndo != prev.canUndo || now.canRedo != prev.canRedo || now.canClear != prev.canClear ||
        now.selectedCount != prev.selectedCount || now.hasClipboard != prev.hasClipboard) {
        NotifyStateChanged();
    }
    return ok;
}

ID2D1Bitmap1* FreezeCanvas::GetFrozenBitmap() const {
    return frozenFrame_.bitmap.Get();
}

ID2D1BitmapRenderTarget* FreezeCanvas::GetInkTarget() const {
    return inkTarget_.Get();
}

HANDLE FreezeCanvas::GetFrameLatencyWaitableObject() const {
    return frameLatencyWaitable_.Get();
}

uint64_t FreezeCanvas::GetPresentCount() const {
    return presentCount_;
}

bool FreezeCanvas::PresentFull() {
    return PresentInternal(nullptr);
}

bool FreezeCanvas::PresentDirtyRect(const RECT& dirtyRect) {
    if (!swapChain_) {
        return false;
    }

    RECT clamped{};
    clamped.left = std::clamp<LONG>(dirtyRect.left, 0, static_cast<LONG>(width_));
    clamped.top = std::clamp<LONG>(dirtyRect.top, 0, static_cast<LONG>(height_));
    clamped.right = std::clamp<LONG>(dirtyRect.right, 0, static_cast<LONG>(width_));
    clamped.bottom = std::clamp<LONG>(dirtyRect.bottom, 0, static_cast<LONG>(height_));
    if (clamped.right <= clamped.left || clamped.bottom <= clamped.top) {
        return true;
    }

    // FLIP_SEQUENTIAL only honours dirty rects once a full frame exists.
    if (presentCount_ == 0) {
        return PresentFull();
    }
    return PresentInternal(&clamped);
}

bool FreezeCanvas::WaitForFrameLatency() const {
    const HANDLE waitable = frameLatencyWaitable_.Get();
    if (!waitable) {
        return true;
    }
    return WaitForSingleObjectEx(waitable, kFrameLatencyWaitMs, FALSE) == WAIT_OBJECT_0;
}

bool FreezeCanvas::PresentInternal(const RECT* dirtyRect, bool waitForLatency, bool isWakePresent) {
    if (!swapChain_ || !swapChainBitmap_) {
        return false;
    }

    if (!latencyTokenHeld_ && waitForLatency) {
        latencyTokenHeld_ = WaitForFrameLatency();
    }

    double prevGpuDoneMs = -1.0;
    ID3D11DeviceContext* traceD3dCtx = nullptr;
    if (frameTraceEnabled_ && traceGpuQuery_ && graphics_ && graphics_->GetD3DDevice() && graphics_->GetD3DContext()) {
        ComPtr<ID3D11Device> queryDevice;
        traceGpuQuery_->GetDevice(&queryDevice);
        if (queryDevice.Get() == graphics_->GetD3DDevice()) {
            traceD3dCtx = graphics_->GetD3DContext();
            if (traceGpuQueryPending_) {
                BOOL completed = FALSE;
                if (traceD3dCtx->GetData(traceGpuQuery_.Get(), &completed, sizeof(completed),
                                         D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK &&
                    completed) {
                    prevGpuDoneMs = QpcTicksToMs(NowQpc() - traceGpuQueryIssueQpc_);
                    traceGpuQueryPending_ = false;
                }
            }
        } else {
            traceGpuQuery_.Reset();
            traceGpuQueryPending_ = false;
        }
    }

    const int64_t renderStartQpc = frameTraceEnabled_ ? NowQpc() : 0;
    D2D1_RECT_F clip{};
    if (dirtyRect) {
        clip = D2D1::RectF(static_cast<float>(dirtyRect->left), static_cast<float>(dirtyRect->top),
                           static_cast<float>(dirtyRect->right), static_cast<float>(dirtyRect->bottom));
    }
    if (!RenderLayers(dirtyRect ? &clip : nullptr)) {
        return false;
    }
    const int64_t presentStartQpc = frameTraceEnabled_ ? NowQpc() : 0;
    if (traceD3dCtx && traceGpuQuery_ && !traceGpuQueryPending_) {
        // Issue before Present so Present flushes the event query with this frame.
        traceD3dCtx->End(traceGpuQuery_.Get());
        traceGpuQueryIssueQpc_ = presentStartQpc;
        traceGpuQueryPending_ = true;
    }

    // Present consumes our held frame-latency semaphore token.
    latencyTokenHeld_ = false;

    HRESULT hr = S_OK;
    if (dirtyRect) {
        RECT rect = *dirtyRect;
        DXGI_PRESENT_PARAMETERS params{};
        params.DirtyRectsCount = 1;
        params.pDirtyRects = &rect;
        params.pScrollRect = nullptr;
        params.pScrollOffset = nullptr;
        hr = swapChain_->Present1(1, 0, &params);
    } else {
        hr = swapChain_->Present(1, 0);
    }

    if (FAILED(hr)) {
        const bool lost = IsDeviceLostHr(hr);
        DebugLogHr(lost ? L"FreezeCanvas: Present (device lost)" : L"FreezeCanvas: Present", hr);
        if (lost && active_) {
            InvokeDismiss();
        }
        return false;
    }
    const int64_t presentEndQpc = NowQpc();
    const double idleGapMs = (lastPresentQpc_ != 0) ? QpcTicksToMs(presentEndQpc - lastPresentQpc_) : 0.0;
    lastPresentQpc_ = presentEndQpc;
    ++presentCount_;

    if (frameTraceEnabled_) {
        if (!frameTrace_.empty()) {
            FrameTraceRecord rec{};
            rec.presentIdx = presentCount_;
            rec.idleGapMs = idleGapMs;
            if (traceHasPendingInput_) {
                rec.firstQueueMs = traceFirstInputQueueMs_;
                rec.inputAgeMs = QpcTicksToMs(presentEndQpc - traceFirstInputQpc_);
                traceHasPendingInput_ = false;
            }
            rec.waitMs = tracePendingWaitMs_;
            rec.waitTimedOut = tracePendingWaitTimedOut_;
            rec.flushMs = tracePendingFlushMs_;
            rec.renderMs = QpcTicksToMs(presentStartQpc - renderStartQpc);
            rec.presentMs = QpcTicksToMs(presentEndQpc - presentStartQpc);
            rec.gpuDoneMs = prevGpuDoneMs;
            rec.dirtyW = dirtyRect ? (dirtyRect->right - dirtyRect->left) : static_cast<LONG>(width_);
            rec.dirtyH = dirtyRect ? (dirtyRect->bottom - dirtyRect->top) : static_cast<LONG>(height_);
            rec.fullRedraw = (dirtyRect == nullptr);
            rec.wakePresent = isWakePresent;

            DWM_TIMING_INFO timing{};
            timing.cbSize = sizeof(timing);
            if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &timing))) {
                rec.dwmRefreshMs = QpcTicksToMs(static_cast<int64_t>(timing.qpcRefreshPeriod));
                if (tracePrevDwmValid_) {
                    rec.dwmDeltaRefresh = static_cast<int64_t>(timing.cRefresh - tracePrevDwmRefresh_);
                    rec.dwmDeltaFrame = static_cast<int64_t>(timing.cFrame - tracePrevDwmFrame_);
                }
                tracePrevDwmRefresh_ = timing.cRefresh;
                tracePrevDwmFrame_ = timing.cFrame;
                tracePrevDwmValid_ = true;
            }
            DXGI_FRAME_STATISTICS stats{};
            if (SUCCEEDED(swapChain_->GetFrameStatistics(&stats))) {
                rec.dxgiSyncRefresh = stats.SyncRefreshCount;
                rec.dxgiPresentCount = stats.PresentCount;
            }
            frameTrace_[traceWriteIndex_] = rec;
            traceWriteIndex_ = (traceWriteIndex_ + 1) % frameTrace_.size();
            if (traceCount_ < frameTrace_.size()) {
                ++traceCount_;
            }
        }
        tracePendingWaitMs_ = 0.0;
        tracePendingWaitTimedOut_ = false;
        tracePendingFlushMs_ = 0.0;
    }
    return true;
}

void FreezeCanvas::SetFrozenThreadPriority(bool elevated) noexcept {
    if (elevated == boostedThreadPriority_) {
        return;
    }
    SetThreadPriority(GetCurrentThread(), elevated ? THREAD_PRIORITY_ABOVE_NORMAL : THREAD_PRIORITY_NORMAL);
    boostedThreadPriority_ = elevated;
}

void FreezeCanvas::NoteRealInput(bool markPendingForTrace) noexcept {
    const int64_t now = NowQpc();
    lastInputQpc_ = now;
    if (frameTraceEnabled_ && markPendingForTrace && !traceHasPendingInput_) {
        const int32_t qMs = static_cast<int32_t>(GetTickCount() - static_cast<DWORD>(GetMessageTime()));
        traceFirstInputQueueMs_ = (qMs > 0 && qMs < 10000) ? static_cast<double>(qMs) : 0.0;
        traceFirstInputQpc_ = now;
        traceHasPendingInput_ = true;
    }
}

bool FreezeCanvas::IsDisplayIdleForHoverWake() const noexcept {
    if (!active_ || presentCount_ == 0 || lastInputQpc_ == 0 || lastPresentQpc_ == 0 ||
        strokeEngine_.IsDrawing() || InSendMessage()) {
        return false;
    }
    const int64_t now = NowQpc();
    return QpcTicksToMs(now - lastInputQpc_) >= kHoverWakeIdleMs &&
           QpcTicksToMs(now - lastPresentQpc_) >= kHoverWakeIdleMs;
}

void FreezeCanvas::MaybeWakeDisplayOnHover(bool wasIdle) {
    // Runs AFTER UpdateCursor() so any real hover update (eraser ring, snap
    // indicator) wakes the display itself without wasting the latency token on
    // a dummy 1x1 wake present.
    if (!wasIdle || !active_ || !swapChain_ || !swapChainBitmap_ || presentCount_ == 0 || width_ == 0 ||
        height_ == 0 || strokeEngine_.IsDrawing() || strokeEngine_.HasPendingUpdate()) {
        return;
    }
    if (!latencyTokenHeld_) {
        const HANDLE waitable = frameLatencyWaitable_.Get();
        if (!waitable || WaitForSingleObject(waitable, 0) != WAIT_OBJECT_0) {
            return; // never block a hover message
        }
        latencyTokenHeld_ = true;
    }
    const RECT onePx{ 0, 0, 1, 1 };
    PresentInternal(&onePx, /*waitForLatency=*/false, /*isWakePresent=*/true);
}

void FreezeCanvas::StartFrameTrace() {
    frameTraceEnabled_ = IsFrameTraceEnvEnabled();
    frameTrace_.clear();
    traceWriteIndex_ = 0;
    traceCount_ = 0;
    traceHasPendingInput_ = false;
    tracePendingWaitMs_ = 0.0;
    tracePendingWaitTimedOut_ = false;
    tracePendingFlushMs_ = 0.0;
    tracePrevDwmValid_ = false;
    traceGpuQuery_.Reset();
    traceGpuQueryPending_ = false;
    traceAdapterAscii_.clear();
    traceOutputMatched_ = false;
    if (!frameTraceEnabled_) {
        return;
    }
    frameTrace_.resize(kMaxFrameTraceRecords);
    if (graphics_ && graphics_->GetD3DDevice()) {
        D3D11_QUERY_DESC qd{};
        qd.Query = D3D11_QUERY_EVENT;
        (void)graphics_->GetD3DDevice()->CreateQuery(&qd, &traceGpuQuery_);

        ComPtr<IDXGIDevice> dxgiDevice;
        ComPtr<IDXGIAdapter> adapter;
        if (SUCCEEDED(graphics_->GetD3DDevice()->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) &&
            SUCCEEDED(dxgiDevice->GetAdapter(&adapter)) && adapter) {
            DXGI_ADAPTER_DESC desc{};
            if (SUCCEEDED(adapter->GetDesc(&desc))) {
                for (const wchar_t ch : desc.Description) {
                    if (ch == L'\0') {
                        break;
                    }
                    traceAdapterAscii_.push_back((ch >= 32 && ch < 127) ? static_cast<char>(ch) : '?');
                }
            }
            for (UINT i = 0;; ++i) {
                ComPtr<IDXGIOutput> output;
                if (adapter->EnumOutputs(i, &output) == DXGI_ERROR_NOT_FOUND || !output) {
                    break;
                }
                DXGI_OUTPUT_DESC outDesc{};
                if (SUCCEEDED(output->GetDesc(&outDesc)) && outDesc.Monitor == activeMonitor_.handle) {
                    traceOutputMatched_ = true;
                    break;
                }
            }
        }
    }
}

void FreezeCanvas::DumpFrameTrace() {
    if (!frameTraceEnabled_) {
        return;
    }
    frameTraceEnabled_ = false;
    if (traceCount_ == 0 || frameTrace_.empty()) {
        frameTrace_.clear();
        traceWriteIndex_ = 0;
        traceCount_ = 0;
        return;
    }
    wchar_t tempDir[MAX_PATH]{};
    const DWORD len = GetTempPathW(MAX_PATH, tempDir);
    if (len == 0 || len >= MAX_PATH) {
        frameTrace_.clear();
        traceWriteIndex_ = 0;
        traceCount_ = 0;
        return;
    }
    const std::wstring path = std::wstring(tempDir) + L"wind_frame_trace.csv";
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"w") == 0 && f != nullptr) {
        std::fprintf(f, "# adapter=%s outputMatched=%d width=%u height=%u\n",
                     traceAdapterAscii_.c_str(), traceOutputMatched_ ? 1 : 0, width_, height_);
        std::fprintf(f,
                     "presentIdx,idleGapMs,firstQueueMs,inputAgeMs,waitMs,waitTimedOut,flushMs,renderMs,"
                     "presentMs,gpuDoneMs,dwmRefreshMs,dwmDeltaRefresh,dwmDeltaFrame,dxgiSyncRefresh,"
                     "dxgiPresentCount,dirtyW,dirtyH,fullRedraw,wakePresent\n");
        const size_t start = (traceCount_ == frameTrace_.size()) ? traceWriteIndex_ : 0;
        for (size_t i = 0; i < traceCount_; ++i) {
            const FrameTraceRecord& r = frameTrace_[(start + i) % frameTrace_.size()];
            std::fprintf(f,
                         "%llu,%.3f,%.3f,%.3f,%.3f,%d,%.3f,%.3f,%.3f,%.3f,%.3f,%lld,%lld,%u,%u,%ld,%ld,%d,%d\n",
                         static_cast<unsigned long long>(r.presentIdx), r.idleGapMs, r.firstQueueMs, r.inputAgeMs,
                         r.waitMs, r.waitTimedOut ? 1 : 0, r.flushMs, r.renderMs, r.presentMs, r.gpuDoneMs,
                         r.dwmRefreshMs, static_cast<long long>(r.dwmDeltaRefresh),
                         static_cast<long long>(r.dwmDeltaFrame), r.dxgiSyncRefresh, r.dxgiPresentCount,
                         r.dirtyW, r.dirtyH, r.fullRedraw ? 1 : 0, r.wakePresent ? 1 : 0);
        }
        std::fclose(f);
    }
    frameTrace_.clear();
    traceWriteIndex_ = 0;
    traceCount_ = 0;
}

bool FreezeCanvas::RenderLayers(const D2D1_RECT_F* clipRect) {
    ID2D1DeviceContext* context = graphics_->GetD2DContext();

    context->SetTarget(swapChainBitmap_.Get());
    context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    context->SetTransform(D2D1::Matrix3x2F::Identity());

    context->BeginDraw();
    if (clipRect) {
        context->PushAxisAlignedClip(*clipRect, D2D1_ANTIALIAS_MODE_ALIASED);
    }

    // Layer 1: frozen desktop, 1:1 physical pixels.
    if (frozenFrame_.bitmap) {
        const D2D1_RECT_F frameRect = D2D1::RectF(0.0f, 0.0f, static_cast<float>(frozenFrame_.width),
                                                  static_cast<float>(frozenFrame_.height));
        context->DrawBitmap(frozenFrame_.bitmap.Get(), &frameRect, 1.0f,
                            D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr, nullptr);
    } else {
        context->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
    }

    // Layer 2: cached ink. (The activation glow is a separate DComp visual.)
    if (inkTarget_) {
        ComPtr<ID2D1Bitmap> inkBitmap;
        if (SUCCEEDED(inkTarget_->GetBitmap(&inkBitmap)) && inkBitmap) {
            const D2D1_RECT_F fullRect =
                D2D1::RectF(0.0f, 0.0f, static_cast<float>(width_), static_cast<float>(height_));
            context->DrawBitmap(inkBitmap.Get(), &fullRect, 1.0f,
                                D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr, nullptr);
        }
    }

    // Live overlay: active highlighter / shape preview / eraser cursor ring.
    if (graphics_ && graphics_->GetD2DFactory()) {
        strokeEngine_.RenderLiveOverlay(graphics_->GetD2DFactory(), context, clipRect);
    }

    if (clipRect) {
        context->PopAxisAlignedClip();
    }
    const HRESULT hr = context->EndDraw();
    // Leave the shared context untargeted so it holds no back-buffer reference.
    context->SetTarget(nullptr);

    if (FAILED(hr)) {
        const bool lost = hr == D2DERR_RECREATE_TARGET || IsDeviceLostHr(hr);
        DebugLogHr(lost ? L"FreezeCanvas: EndDraw (device lost)" : L"FreezeCanvas: EndDraw", hr);
        if (lost && active_) {
            InvokeDismiss();
        }
        return false;
    }
    return true;
}

void FreezeCanvas::InvokeDismiss() {
    // Copy first: the callback may call Shutdown(), which resets onDismiss_.
    const DismissCallback callback = onDismiss_;
    if (callback) {
        callback();
    }
}

void FreezeCanvas::NotifyStateChanged() {
    const StateChangedCallback callback = onStateChanged_;
    if (callback) {
        callback(strokeEngine_.GetState());
    }
}

void FreezeCanvas::EnsureMouseTracking() {
    if (!trackingMouse_ && hwnd_) {
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd_;
        if (TrackMouseEvent(&tme)) {
            trackingMouse_ = true;
        }
    }
}

void FreezeCanvas::ReplayMouseMoveHistory(POINT screenPt, DWORD msgTime, bool shiftHeld, bool altHeld) {
    // Recover intermediate mouse samples coalesced by Win32 into a single
    // WM_MOUSEMOVE between frames (mirroring GetPointerPenInfoHistory for pen).
    MOUSEMOVEPOINT query{};
    query.x = screenPt.x & 0xFFFF;
    query.y = screenPt.y & 0xFFFF;
    query.time = msgTime;

    std::array<MOUSEMOVEPOINT, 64> history{};
    int count = GetMouseMovePointsEx(sizeof(MOUSEMOVEPOINT), &query, history.data(),
                                     static_cast<int>(history.size()), GMMP_USE_DISPLAY_POINTS);
    if (count <= 0 && msgTime != 0) {
        // Retry matching on coordinates only if the message timestamp differed
        // from the ring-buffer timestamp; time bounds below still guard replay.
        query.time = 0;
        count = GetMouseMovePointsEx(sizeof(MOUSEMOVEPOINT), &query, history.data(),
                                     static_cast<int>(history.size()), GMMP_USE_DISPLAY_POINTS);
    }
    if (count <= 0) {
        lastMouseMoveTime_ = msgTime;
        lastMouseMoveScreenPt_ = screenPt;
        mouseMoveBaselineMatched_ = false;
        return;
    }

    const auto decodePoint = [](const MOUSEMOVEPOINT& mp) noexcept -> POINT {
        int x = mp.x;
        int y = mp.y;
        if (x > 32767) {
            x -= 65536;
        }
        if (y > 32767) {
            y -= 65536;
        }
        return POINT{ x, y };
    };

    // history[0] is newest (matching screenPt); scan backwards to the last
    // processed sample or stroke start, stopping before any pre-click hover.
    // When the previous lookup missed the ring buffer (mouseMoveBaselineMatched_
    // is false), stop at t <= lastMouseMoveTime_ so earlier points from that
    // same millisecond are never replayed out of order.
    int stop = 0;
    for (int i = 0; i < count; ++i) {
        const DWORD t = history[static_cast<size_t>(i)].time;
        const POINT p = decodePoint(history[static_cast<size_t>(i)]);
        if (static_cast<int32_t>(t - mouseStrokeStartTime_) <= 0) {
            break;
        }
        const int32_t dt = static_cast<int32_t>(t - lastMouseMoveTime_);
        if (mouseMoveBaselineMatched_ ? (dt < 0) : (dt <= 0)) {
            break;
        }
        if (dt == 0 && p.x == lastMouseMoveScreenPt_.x && p.y == lastMouseMoveScreenPt_.y) {
            break;
        }
        stop = i + 1;
    }

    // Replay strictly intermediate points (oldest -> newest); caller feeds the
    // authoritative WM_MOUSEMOVE lParam point immediately afterwards.
    constexpr DWORD kPenOrTouchMask = 0xFFFFFF00u;
    constexpr DWORD kPenOrTouchSig = 0xFF515700u;
    for (int i = stop - 1; i >= 1; --i) {
        const MOUSEMOVEPOINT& entry = history[static_cast<size_t>(i)];
        if ((static_cast<DWORD>(entry.dwExtraInfo) & kPenOrTouchMask) == kPenOrTouchSig) {
            continue;
        }
        POINT clientPt = decodePoint(entry);
        if (ScreenToClient(hwnd_, &clientPt)) {
            strokeEngine_.AddStrokePoint(
                D2D1::Point2F(static_cast<float>(clientPt.x), static_cast<float>(clientPt.y)),
                shiftHeld, -1.0f, altHeld);
        }
    }

    lastMouseMoveTime_ = history[0].time;
    lastMouseMoveScreenPt_ = decodePoint(history[0]);
    mouseMoveBaselineMatched_ = true;
}

D2D1_POINT_2F FreezeCanvas::PointerToCanvasPoint(const POINTER_INFO& info) {
    const RECT& bounds = activeMonitor_.bounds;
    float screenX = static_cast<float>(info.ptPixelLocation.x);
    float screenY = static_cast<float>(info.ptPixelLocation.y);

    // Prefer sub-pixel HiMetric coordinates when the device's rect mapping is
    // consistent with ptPixelLocation (avoids integer staircase on tablets while
    // guarding against quirky drivers that report mismatched HiMetric ranges).
    if (info.sourceDevice != nullptr) {
        if (info.sourceDevice != cachedPenDevice_) {
            cachedPenDevice_ = info.sourceDevice;
            cachedPenRectsValid_ =
                GetPointerDeviceRects(info.sourceDevice, &cachedPenDevRect_, &cachedPenDispRect_) != FALSE &&
                (cachedPenDevRect_.right > cachedPenDevRect_.left) &&
                (cachedPenDevRect_.bottom > cachedPenDevRect_.top) &&
                (cachedPenDispRect_.right > cachedPenDispRect_.left) &&
                (cachedPenDispRect_.bottom > cachedPenDispRect_.top);
        }
        if (cachedPenRectsValid_) {
            const double devW = static_cast<double>(cachedPenDevRect_.right - cachedPenDevRect_.left);
            const double devH = static_cast<double>(cachedPenDevRect_.bottom - cachedPenDevRect_.top);
            const double dispW = static_cast<double>(cachedPenDispRect_.right - cachedPenDispRect_.left);
            const double dispH = static_cast<double>(cachedPenDispRect_.bottom - cachedPenDispRect_.top);
            const float hx = static_cast<float>(
                static_cast<double>(cachedPenDispRect_.left) +
                static_cast<double>(info.ptHimetricLocationRaw.x - cachedPenDevRect_.left) * dispW / devW);
            const float hy = static_cast<float>(
                static_cast<double>(cachedPenDispRect_.top) +
                static_cast<double>(info.ptHimetricLocationRaw.y - cachedPenDevRect_.top) * dispH / devH);
            if (std::fabs(hx - screenX) <= 4.0f && std::fabs(hy - screenY) <= 4.0f) {
                screenX = hx;
                screenY = hy;
            }
        }
    }

    return D2D1::Point2F(screenX - static_cast<float>(bounds.left),
                         screenY - static_cast<float>(bounds.top));
}

float FreezeCanvas::ExtractPenPressure(const POINTER_PEN_INFO& penInfo) const noexcept {
    if (!config_.penPressureEnabled || (penInfo.penMask & PEN_MASK_PRESSURE) == 0) {
        return -1.0f;
    }
    return std::clamp(static_cast<float>(penInfo.pressure) / 1024.0f, 0.0f, 1.0f);
}

void FreezeCanvas::UpdatePenInvertedState(const POINTER_PEN_INFO& penInfo) {
    const bool inverted = (penInfo.penFlags & (PEN_FLAG_ERASER | PEN_FLAG_INVERTED)) != 0;
    if (inverted && !penInvertedEraser_) {
        const ToolType current = strokeEngine_.GetState().tool;
        if (current != ToolType::Eraser) {
            penPreInvertedTool_ = current;
            penInvertedEraser_ = true;
            strokeEngine_.SetTool(ToolType::Eraser);
            UpdateEraserCursorAndOverlay();
            RequestCursorRefresh();
            NotifyStateChanged();
        }
    } else if (!inverted && penInvertedEraser_) {
        penInvertedEraser_ = false;
        strokeEngine_.SetTool(penPreInvertedTool_);
        UpdateEraserCursorAndOverlay();
        RequestCursorRefresh();
        NotifyStateChanged();
    }
}

void FreezeCanvas::HandlePenBarrelPress(UINT32 pointerId, const POINTER_PEN_INFO& penInfo) {
    const bool inContact = (penInfo.pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT) != 0;
    CursorManager::StylusTrace(
        L"Canvas BarrelPress id=%u inContact=%d isDrawing=%d activePen=%u pt=(%ld,%ld)",
        pointerId, inContact ? 1 : 0, strokeEngine_.IsDrawing() ? 1 : 0, activePenId_,
        penInfo.pointerInfo.ptPixelLocation.x, penInfo.pointerInfo.ptPixelLocation.y);
    if (strokeEngine_.IsDrawing()) {
        // Commit at lastPointerPos_ if the nib already lifted (inContact == 0)
        // so we never shoot a stray line from the old stroke to a hovering tip.
        const D2D1_POINT_2F pt = inContact ? PointerToCanvasPoint(penInfo.pointerInfo) : lastPointerPos_;
        const float pressure = inContact ? ExtractPenPressure(penInfo) : -1.0f;
        const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
        lastPointerPos_ = pt;
        activePenId_ = 0;
        strokeEngine_.EndStroke(pt, shiftHeld, pressure, altHeld);
        NotifyStateChanged();
        if (strokeEngine_.GetState().tool == ToolType::Lasso) {
            RequestCursorRefresh();
        }
    }
    if (!uiCapturingInput_) {
        InvokeRadialMenu(penInfo.pointerInfo.ptPixelLocation, RadialTrigger::PenBarrel(pointerId));
    }
}

void FreezeCanvas::ResetPenState(bool cancelStroke) {
    if (cancelStroke && activePenId_ != 0 && strokeEngine_.IsDrawing()) {
        strokeEngine_.CancelActiveStroke();
    }
    activePenId_ = 0;
    penInRange_ = false;
    penCursorSuppressed_ = false;
    BarrelDown() = false;
    if (penInvertedEraser_) {
        penInvertedEraser_ = false;
        strokeEngine_.SetTool(penPreInvertedTool_);
    }
    cachedPenDevice_ = nullptr;
    cachedPenRectsValid_ = false;
}

bool FreezeCanvas::HandlePointerMessage(UINT msg, WPARAM wParam) {
    const UINT32 pointerId = GET_POINTERID_WPARAM(wParam);
    POINTER_INPUT_TYPE pointerType = PT_POINTER;
    if (!GetPointerType(pointerId, &pointerType)) {
        return false;
    }

    // Palm rejection: ignore touch contacts while a Windows Ink pen is in range.
    if (pointerType == PT_TOUCH) {
        return penInRange_ || activePenId_ != 0;
    }
    if (pointerType != PT_PEN) {
        return false; // let PT_MOUSE flow through normal mouse + Raw Input paths
    }

    switch (msg) {
    case WM_POINTERENTER: {
        const bool wasInRange = penInRange_;
        penInRange_ = true;
        penCursorSuppressed_ = true;
        speedHook_.SetPenActive(true);
        if (!wasInRange) {
            UpdateEraserCursorAndOverlay();
            RequestCursorRefresh();
        }
        // The pen positions absolutely: it can leave range over the dock and
        // reappear here, with the dock's hand still set. Pointer input is
        // handled here, not promoted to mouse moves, so Windows sends no
        // WM_SETCURSOR that would correct it.
        EnforceCanvasCursor();
        POINTER_PEN_INFO penInfo{};
        if (active_ && GetPointerPenInfo(pointerId, &penInfo)) {
            const bool barrelNow = CursorManager::IsPenBarrelDown(penInfo);
            const bool secondBtnDown =
                penInfo.pointerInfo.ButtonChangeType == POINTER_CHANGE_SECONDBUTTON_DOWN;
            CursorManager::StylusTrace(
                L"Canvas ENTER id=%u barrel=%d prev=%d penFlags=0x%X ptrFlags=0x%X btnChg=%d",
                pointerId, barrelNow ? 1 : 0, BarrelDown() ? 1 : 0, penInfo.penFlags,
                penInfo.pointerInfo.pointerFlags, static_cast<int>(penInfo.pointerInfo.ButtonChangeType));
            if (const PenHoldUpdateCallback onPenHoldUpdate = onPenHoldUpdate_;
                onPenHoldUpdate && onPenHoldUpdate(penInfo.pointerInfo.ptPixelLocation, barrelNow)) {
                BarrelDown() = barrelNow;
                return true;
            }
            const bool barrelEdge = !BarrelDown() && (barrelNow || secondBtnDown);
            BarrelDown() = barrelNow;
            if (barrelEdge) {
                HandlePenBarrelPress(pointerId, penInfo);
                return true;
            }
            UpdatePenInvertedState(penInfo);
            const D2D1_POINT_2F pt = PointerToCanvasPoint(penInfo.pointerInfo);
            lastPointerPos_ = pt;
            strokeEngine_.UpdateCursor(pt, true);
        }
        return true;
    }

    case WM_POINTERLEAVE: {
        const bool stillInRange = IS_POINTER_INRANGE_WPARAM(wParam) != 0;
        CursorManager::StylusTrace(L"Canvas LEAVE id=%u stillInRange=%d prevBarrel=%d",
                                   pointerId, stillInRange ? 1 : 0, BarrelDown() ? 1 : 0);
        if (activePenId_ == pointerId && strokeEngine_.IsDrawing()) {
            activePenId_ = 0;
            strokeEngine_.EndStroke(lastPointerPos_, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
            NotifyStateChanged();
        }
        penInRange_ = false;
        penCursorSuppressed_ = true; // let the next real mouse move wake the OS cursor
        speedHook_.SetPenActive(false);
        if (!stillInRange) {
            BarrelDown() = false;
            if (const PenHoldLeaveCallback onPenHoldLeave = onPenHoldLeave_) {
                onPenHoldLeave();
            }
        }
        if (penInvertedEraser_) {
            penInvertedEraser_ = false;
            strokeEngine_.SetTool(penPreInvertedTool_);
            NotifyStateChanged();
        }
        UpdateEraserCursorAndOverlay();
        if (active_) {
            strokeEngine_.UpdateCursor(D2D1::Point2F(0.0f, 0.0f), false);
        }
        return true;
    }

    case WM_POINTERDOWN: {
        if (!active_) {
            return true;
        }
        POINTER_PEN_INFO penInfo{};
        if (!GetPointerPenInfo(pointerId, &penInfo)) {
            return true;
        }
        const bool wasInRange = penInRange_;
        penInRange_ = true;
        penCursorSuppressed_ = true;
        speedHook_.SetPenActive(true);
        if (!wasInRange) {
            UpdateEraserCursorAndOverlay();
            RequestCursorRefresh();
        }
        if (GetForegroundWindow() != keyboardHwnd_) {
            TakeKeyboardFocus();
        }
        EndScaledCursor(/*warpCursor=*/false);
        EnforceCanvasCursor(); // see WM_POINTERENTER

        const bool barrelNow = CursorManager::IsPenBarrelDown(penInfo);
        const bool secondBtnDown = penInfo.pointerInfo.ButtonChangeType == POINTER_CHANGE_SECONDBUTTON_DOWN;
        CursorManager::StylusTrace(
            L"Canvas DOWN id=%u barrel=%d prev=%d penFlags=0x%X ptrFlags=0x%X btnChg=%d",
            pointerId, barrelNow ? 1 : 0, BarrelDown() ? 1 : 0, penInfo.penFlags,
            penInfo.pointerInfo.pointerFlags, static_cast<int>(penInfo.pointerInfo.ButtonChangeType));
        if (const PenHoldUpdateCallback onPenHoldUpdate = onPenHoldUpdate_;
            onPenHoldUpdate && onPenHoldUpdate(penInfo.pointerInfo.ptPixelLocation, barrelNow)) {
            BarrelDown() = barrelNow;
            return true;
        }
        const bool barrelEdge = !BarrelDown() && (barrelNow || secondBtnDown);
        BarrelDown() = barrelNow;
        if (barrelEdge) {
            HandlePenBarrelPress(pointerId, penInfo);
            return true;
        }
        if (barrelNow) {
            // Barrel was already held before touching down (e.g. tap while
            // dismissing): swallow so the tip does not start an unintended stroke.
            return true;
        }

        if (const PointerDownCallback onLeftDown = onLeftDown_) {
            onLeftDown();
        }
        UpdatePenInvertedState(penInfo);
        activePenId_ = pointerId;
        NoteRealInput(/*markPendingForTrace=*/true);
        const D2D1_POINT_2F pt = PointerToCanvasPoint(penInfo.pointerInfo);
        const float pressure = ExtractPenPressure(penInfo);
        const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
        lastPointerPos_ = pt;
        strokeEngine_.BeginStroke(pt, shiftHeld, pressure, altHeld, /*isStylus=*/true);
        return true;
    }

    case WM_POINTERUPDATE: {
        if (!active_) {
            return true;
        }
        POINTER_PEN_INFO penInfo{};
        if (!GetPointerPenInfo(pointerId, &penInfo)) {
            return true;
        }
        const bool wasInRange = penInRange_;
        penInRange_ = true;
        penCursorSuppressed_ = true;
        speedHook_.SetPenActive(true);
        if (!wasInRange) {
            UpdateEraserCursorAndOverlay();
            RequestCursorRefresh();
        }
        EnforceCanvasCursor(); // see WM_POINTERENTER

        const bool barrelNow = CursorManager::IsPenBarrelDown(penInfo);
        const bool secondBtnDown = penInfo.pointerInfo.ButtonChangeType == POINTER_CHANGE_SECONDBUTTON_DOWN;
        if (barrelNow != BarrelDown() || secondBtnDown) {
            CursorManager::StylusTrace(
                L"Canvas UPDATE(barrel) id=%u barrel=%d prev=%d penFlags=0x%X ptrFlags=0x%X btnChg=%d",
                pointerId, barrelNow ? 1 : 0, BarrelDown() ? 1 : 0, penInfo.penFlags,
                penInfo.pointerInfo.pointerFlags, static_cast<int>(penInfo.pointerInfo.ButtonChangeType));
        }
        if (const PenHoldUpdateCallback onPenHoldUpdate = onPenHoldUpdate_;
            onPenHoldUpdate && onPenHoldUpdate(penInfo.pointerInfo.ptPixelLocation, barrelNow)) {
            BarrelDown() = barrelNow;
            return true;
        }
        const bool barrelEdge = !BarrelDown() && (barrelNow || secondBtnDown);
        BarrelDown() = barrelNow;
        if (barrelEdge) {
            HandlePenBarrelPress(pointerId, penInfo);
            return true;
        }

        if (activePenId_ == pointerId && strokeEngine_.IsDrawing()) {
            NoteRealInput(/*markPendingForTrace=*/true);
            const bool inContact = (penInfo.pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT) != 0;
            const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
            if (!inContact) {
                // Nib already lifted without a preceding WM_POINTERUP: end the
                // stroke at the last contact position instead of shooting a
                // line to the hovering tip.
                CursorManager::StylusTrace(
                    L"Canvas UPDATE(!inContact while drawing) id=%u -> EndStroke at lastPos", pointerId);
                activePenId_ = 0;
                strokeEngine_.EndStroke(lastPointerPos_, shiftHeld, -1.0f, altHeld);
                NotifyStateChanged();
                if (strokeEngine_.GetState().tool == ToolType::Lasso) {
                    RequestCursorRefresh();
                }
                const D2D1_POINT_2F pt = PointerToCanvasPoint(penInfo.pointerInfo);
                lastPointerPos_ = pt;
                strokeEngine_.UpdateCursor(pt, true, altHeld);
                return true;
            }
            UINT32 count = std::min<UINT32>(std::max<UINT32>(penInfo.pointerInfo.historyCount, 1u), 64u);
            std::array<POINTER_PEN_INFO, 64> history{};
            if (count > 1 && GetPointerPenInfoHistory(pointerId, &count, history.data()) && count > 0) {
                // Windows returns history newest-first (index 0); replay oldest -> newest.
                for (UINT32 i = count; i > 0; --i) {
                    const POINTER_PEN_INFO& sample = history[i - 1];
                    if ((sample.pointerInfo.pointerFlags & POINTER_FLAG_INCONTACT) == 0) {
                        continue;
                    }
                    const D2D1_POINT_2F pt = PointerToCanvasPoint(sample.pointerInfo);
                    lastPointerPos_ = pt;
                    strokeEngine_.AddStrokePoint(pt, shiftHeld, ExtractPenPressure(sample), altHeld);
                }
            } else {
                const D2D1_POINT_2F pt = PointerToCanvasPoint(penInfo.pointerInfo);
                lastPointerPos_ = pt;
                strokeEngine_.AddStrokePoint(pt, shiftHeld, ExtractPenPressure(penInfo), altHeld);
            }
        } else {
            const bool wasIdle = IsDisplayIdleForHoverWake();
            NoteRealInput(/*markPendingForTrace=*/false);
            if (scaledCursorActive_ && !strokeEngine_.IsDrawing()) {
                // Scaled mouse hover (raw-input fallback) must not keep a
                // stale software cursor while the pen positions absolutely.
                EndScaledCursor(/*warpCursor=*/false);
            }
            UpdatePenInvertedState(penInfo);
            const D2D1_POINT_2F pt = PointerToCanvasPoint(penInfo.pointerInfo);
            const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
            lastPointerPos_ = pt;
            strokeEngine_.UpdateCursor(pt, true, altHeld);
            MaybeWakeDisplayOnHover(wasIdle);
        }
        return true;
    }

    case WM_POINTERUP: {
        POINTER_PEN_INFO penInfo{};
        const bool gotInfo = GetPointerPenInfo(pointerId, &penInfo) != FALSE;
        const bool barrelNow = gotInfo ? CursorManager::IsPenBarrelDown(penInfo) : false;
        CursorManager::StylusTrace(L"Canvas UP id=%u got=%d barrel=%d prev=%d",
                                   pointerId, gotInfo ? 1 : 0, barrelNow ? 1 : 0, BarrelDown() ? 1 : 0);
        BarrelDown() = barrelNow;
        if (!active_) {
            activePenId_ = 0;
            return true;
        }
        if (const PenHoldUpdateCallback onPenHoldUpdate = onPenHoldUpdate_) {
            const POINT screenPt = gotInfo ? penInfo.pointerInfo.ptPixelLocation : CurrentPointerScreenPos();
            if (onPenHoldUpdate(screenPt, barrelNow)) {
                activePenId_ = 0;
                return true;
            }
        }
        if (activePenId_ == pointerId && strokeEngine_.IsDrawing()) {
            const D2D1_POINT_2F pt = gotInfo ? PointerToCanvasPoint(penInfo.pointerInfo) : lastPointerPos_;
            const float pressure = gotInfo ? ExtractPenPressure(penInfo) : -1.0f;
            const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
            lastPointerPos_ = pt;
            activePenId_ = 0;
            strokeEngine_.EndStroke(pt, shiftHeld, pressure, altHeld);
            NotifyStateChanged();
            if (strokeEngine_.GetState().tool == ToolType::Lasso) {
                RequestCursorRefresh();
            }
        }
        if (gotInfo) {
            UpdatePenInvertedState(penInfo);
        }
        return true;
    }

    case WM_POINTERCAPTURECHANGED:
        CursorManager::StylusTrace(L"Canvas CAPTURECHANGED id=%u activePen=%u isDrawing=%d",
                                   pointerId, activePenId_, strokeEngine_.IsDrawing() ? 1 : 0);
        if (activePenId_ == pointerId) {
            activePenId_ = 0;
            if (strokeEngine_.IsDrawing()) {
                strokeEngine_.CancelActiveStroke();
                NotifyStateChanged();
            }
        }
        if (const PenHoldLeaveCallback onPenHoldLeave = onPenHoldLeave_) {
            onPenHoldLeave();
        }
        return true;

    default:
        return false;
    }
}

bool FreezeCanvas::IsScaledSensitivity() const noexcept {
    return std::fabs(config_.drawingSensitivity - 1.0f) >= kSensitivityNeutralEpsilon;
}

bool FreezeCanvas::IsScaledHoverEnabled() const noexcept {
    return config_.sensitivityAlwaysWhileFrozen && IsScaledSensitivity() && !absolutePointerSeen_;
}

bool FreezeCanvas::IsPointOverUi(POINT screenPt) const {
    if (onPointOverUi_) {
        return onPointOverUi_(screenPt);
    }
    // No callback: treat any other window of this UI thread (toolbox, config
    // panel) covering the point as UI.
    const HWND hit = WindowFromPoint(screenPt);
    return hit && hit != hwnd_ && GetWindowThreadProcessId(hit, nullptr) == GetCurrentThreadId();
}

void FreezeCanvas::PinHiddenCursor() {
    // Clip the hidden OS cursor to the pixel under the software cursor, so it
    // always sits where the user sees it. Windows can still apply mouse moves
    // that were in flight when the clip is lifted, relative to the OS cursor's
    // last position; pinned anywhere else (a corner), those would override the
    // hand-back warp and teleport the cursor there on release.
    const RECT& b = activeMonitor_.bounds;
    const LONG x = b.left + std::lround(virtualPos_.x);
    const LONG y = b.top + std::lround(virtualPos_.y);
    if (clipRect_.left == x && clipRect_.top == y && clipRect_.right == x + 1) {
        return;
    }
    clipRect_ = RECT{ x, y, x + 1, y + 1 };
    ClipCursor(&clipRect_);
}

bool FreezeCanvas::BeginScaledCursor(D2D1_POINT_2F startPt) {
    if (!hwnd_ || width_ == 0 || height_ == 0) {
        return false;
    }
    const D2D1_POINT_2F clamped =
        D2D1::Point2F(std::clamp(startPt.x, 0.0f, static_cast<float>(width_ - 1)),
                      std::clamp(startPt.y, 0.0f, static_cast<float>(height_ - 1)));
    if (scaledCursorActive_) {
        virtualPos_ = clamped;
        PinHiddenCursor();
        strokeEngine_.SetVirtualCursor(virtualPos_, true);
        return true;
    }

    // RIDEV_INPUTSINK: the canvas is never foreground (the keyboard window
    // is), yet must receive every delta. Registered only while the scaled
    // cursor is active, so there is zero WM_INPUT traffic otherwise.
    RAWINPUTDEVICE device{};
    device.usUsagePage = kHidUsagePageGeneric;
    device.usUsage = kHidUsageGenericMouse;
    device.dwFlags = RIDEV_INPUTSINK;
    device.hwndTarget = hwnd_;
    if (!RegisterRawInputDevices(&device, 1, sizeof(device))) {
        DebugLogHr(L"FreezeCanvas: RegisterRawInputDevices", HRESULT_FROM_WIN32(GetLastError()));
        return false; // stay on the native WM_MOUSEMOVE path
    }
    rawInputRegistered_ = true;
    scaledCursorActive_ = true; // from here on EndScaledCursor() undoes everything

    winSpeedScale_ = QueryPointerSpeedScale();
    virtualPos_ = clamped;
    lastPointerPos_ = virtualPos_;

    // Pin the hidden hardware cursor under the software cursor so it cannot
    // drift on its own; HandleRawInput moves the pin along with every delta.
    clipRect_ = RECT{};
    lastClipCheckTick_ = 0;
    PinHiddenCursor();
    UpdateEraserCursorAndOverlay();
    RequestCursorRefresh();

    strokeEngine_.SetVirtualCursor(virtualPos_, true);
    if (!strokeEngine_.IsDrawing()) {
        strokeEngine_.UpdateCursor(virtualPos_, true);
    }
    return true;
}

void FreezeCanvas::EndScaledCursor(bool warpCursor) {
    if (!scaledCursorActive_) {
        return;
    }
    scaledCursorActive_ = false;
    scaledCursorHandoffPending_ = true;

    if (rawInputRegistered_) {
        RAWINPUTDEVICE device{};
        device.usUsagePage = kHidUsagePageGeneric;
        device.usUsage = kHidUsageGenericMouse;
        device.dwFlags = RIDEV_REMOVE;
        device.hwndTarget = nullptr; // required with RIDEV_REMOVE
        if (!RegisterRawInputDevices(&device, 1, sizeof(device))) {
            DebugLogHr(L"FreezeCanvas: RegisterRawInputDevices (remove)", HRESULT_FROM_WIN32(GetLastError()));
        }
        rawInputRegistered_ = false;
    }

    ClipCursor(nullptr); // always: a stuck clip would trap the user's mouse
    clipRect_ = RECT{};
    lastClipCheckTick_ = 0;
    strokeEngine_.SetVirtualCursor(virtualPos_, false);

    if (warpCursor && hwnd_) {
        // The OS cursor reappears exactly where the software cursor was.
        POINT pos{ std::lround(virtualPos_.x), std::lround(virtualPos_.y) };
        ClientToScreen(hwnd_, &pos);
        SetCursorPos(pos.x, pos.y);
    }
    UpdateEraserCursorAndOverlay();
    RequestCursorRefresh();
}

void FreezeCanvas::EndScaledCursorIfIdle() {
    if (scaledCursorActive_ && !strokeEngine_.IsDrawing() && !IsScaledHoverEnabled()) {
        EndScaledCursor(/*warpCursor=*/true);
    }
}

bool FreezeCanvas::TryEngageScaledHoverAtCursor() {
    if (scaledCursorActive_) {
        return true;
    }
    if (!active_ || !hwnd_ || !IsScaledHoverEnabled() || strokeEngine_.IsDrawing()) {
        return false;
    }
    // Never steal a drag another window of ours owns (e.g. a config slider
    // dragged off the panel onto the canvas).
    const HWND capture = GetCapture();
    if (capture && capture != hwnd_) {
        return false;
    }
    POINT pt{};
    if (!GetCursorPos(&pt)) {
        return false;
    }
    const RECT& bounds = activeMonitor_.bounds;
    if (!PtInRect(&bounds, pt) || WindowFromPoint(pt) != hwnd_ || IsPointOverUi(pt)) {
        return false;
    }
    return BeginScaledCursor(D2D1::Point2F(static_cast<float>(pt.x - bounds.left),
                                           static_cast<float>(pt.y - bounds.top)));
}

void FreezeCanvas::RefreshScaledCursorMode() {
    if (!active_) {
        speedHook_.Disable();
        return;
    }
    if (IsScaledHoverEnabled()) {
        // "Always" scope: scale the real OS cursor across the entire frozen
        // monitor via our dedicated worker-thread WH_MOUSE_LL hook so UI
        // rendering/tool switches can never stutter the cursor.
        if (speedHook_.Enable(hInstance_, activeMonitor_.bounds, config_.drawingSensitivity)) {
            if (scaledCursorActive_) {
                EndScaledCursor(/*warpCursor=*/true);
            }
            return;
        }
        // Hook unavailable: fall back to the canvas-only raw-input hover path.
        if (!scaledCursorActive_ && !strokeEngine_.IsDrawing()) {
            TryEngageScaledHoverAtCursor();
        }
        return;
    }

    speedHook_.Disable();
    if (scaledCursorActive_) {
        // Back to 1.00x or switched to "While Drawing" while idle: hand back
        // to the native cursor where the software cursor sits.
        if (!IsScaledSensitivity() || !strokeEngine_.IsDrawing()) {
            EndScaledCursor(/*warpCursor=*/true);
        }
    }
}

void FreezeCanvas::HandleRawInput(HRAWINPUT input) {
    RAWINPUT raw{};
    UINT size = sizeof(raw);
    if (GetRawInputData(input, RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) == static_cast<UINT>(-1) ||
        raw.header.dwType != RIM_TYPEMOUSE) {
        return;
    }

    // Safety net: a stroke must still own the capture; hovering requires the
    // "Always" scope.
    const bool drawing = strokeEngine_.IsDrawing();
    if (!active_ || (drawing ? GetCapture() != hwnd_ : !IsScaledHoverEnabled())) {
        EndScaledCursor(/*warpCursor=*/true);
        return;
    }

    const RAWMOUSE& mouse = raw.data.mouse;
    if ((mouse.usFlags & MOUSE_MOVE_ABSOLUTE) != 0) {
        // Absolute device (tablet, RDP, VM): no deltas to scale. Hand back to
        // WM_MOUSEMOVE; the device positions the cursor. Scaled hover stays
        // off until a relative delta shows up again (next scaled drag).
        absolutePointerSeen_ = true;
        EndScaledCursor(/*warpCursor=*/false);
        return;
    }
    if (mouse.lLastX == 0 && mouse.lLastY == 0) {
        return; // button / wheel only; WM_*BUTTON* messages handle those
    }
    absolutePointerSeen_ = false;

    // Windows drops the clip on desktop switches (UAC, Ctrl+Alt+Del) or when
    // another app clips; re-pin periodically without paying a win32k syscall
    // on every 1-8 kHz raw mouse packet.
    const ULONGLONG nowTick = GetTickCount64();
    if (nowTick - lastClipCheckTick_ >= 50u) {
        lastClipCheckTick_ = nowTick;
        RECT currentClip{};
        if (GetClipCursor(&currentClip) && !EqualRect(&currentClip, &clipRect_)) {
            clipRect_ = RECT{}; // PinHiddenCursor() below re-applies it
        }
    }

    const RECT& bounds = activeMonitor_.bounds;
    const float maxX = static_cast<float>(width_ - 1);
    const float maxY = static_cast<float>(height_ - 1);
    const float gain = winSpeedScale_ * config_.drawingSensitivity;
    const float targetX = virtualPos_.x + static_cast<float>(mouse.lLastX) * gain;
    const float targetY = virtualPos_.y + static_cast<float>(mouse.lLastY) * gain;
    virtualPos_.x = std::clamp(targetX, 0.0f, maxX);
    virtualPos_.y = std::clamp(targetY, 0.0f, maxY);
    lastPointerPos_ = virtualPos_; // Shift press / release re-feeds this point

    if (!drawing) {
        // Pushed past an edge with a neighbouring monitor there: release the
        // native cursor onto it instead of trapping it on the frozen monitor.
        if (targetX < 0.0f || targetX > maxX || targetY < 0.0f || targetY > maxY) {
            const POINT outside{
                targetX < 0.0f ? bounds.left - 1
                : targetX > maxX ? bounds.right
                                 : bounds.left + std::lround(virtualPos_.x),
                targetY < 0.0f ? bounds.top - 1
                : targetY > maxY ? bounds.bottom
                                 : bounds.top + std::lround(virtualPos_.y),
            };
            const HMONITOR neighbour = MonitorFromPoint(outside, MONITOR_DEFAULTTONULL);
            if (neighbour && neighbour != activeMonitor_.handle) {
                strokeEngine_.UpdateCursor(virtualPos_, false);
                EndScaledCursor(/*warpCursor=*/false);
                SetCursorPos(outside.x, outside.y);
                return;
            }
        }

        // Over the toolbox / config panel: hand off to the native OS cursor so
        // buttons, sliders and the wheel work 100% natively there.
        const POINT screenPt{ bounds.left + std::lround(virtualPos_.x),
                              bounds.top + std::lround(virtualPos_.y) };
        if (IsPointOverUi(screenPt)) {
            strokeEngine_.UpdateCursor(virtualPos_, false);
            EndScaledCursor(/*warpCursor=*/true);
            return;
        }
    }

    PinHiddenCursor();
    NoteRealInput(/*markPendingForTrace=*/drawing);
    strokeEngine_.SetVirtualCursor(virtualPos_, true);
    const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
    if (drawing) {
        const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        strokeEngine_.AddStrokePoint(virtualPos_, shiftHeld, -1.0f, altHeld);
    } else {
        strokeEngine_.UpdateCursor(virtualPos_, true, altHeld); // eraser ring / snap preview at scaled speed
    }
}

LRESULT CALLBACK FreezeCanvas::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    FreezeCanvas* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* createStruct = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<FreezeCanvas*>(createStruct->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) {
            self->hwnd_ = hwnd;
        }
    } else {
        self = reinterpret_cast<FreezeCanvas*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (self && self->hwnd_ == hwnd) {
            self->hwnd_ = nullptr;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (self) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK FreezeCanvas::KeyboardWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    FreezeCanvas* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* createStruct = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<FreezeCanvas*>(createStruct->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<FreezeCanvas*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (self && self->keyboardHwnd_ == hwnd) {
            self->keyboardHwnd_ = nullptr;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (self) {
        switch (msg) {
        case WM_KEYDOWN:
        case WM_KEYUP:
        case WM_SYSKEYDOWN: // Alt-modified shortcuts arrive as WM_SYSKEY*
        case WM_SYSKEYUP:
            if (self->HandleKey(msg, wParam, lParam)) {
                return 0;
            }
            break; // unmatched Alt+F4 etc. still reach DefWindowProc
        case WM_CLOSE:
            // Alt+F4 while frozen lands here. Dismiss like the canvas does; the
            // window is reused, so only Shutdown() destroys it.
            self->InvokeDismiss();
            return 0;
        default:
            break;
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool FreezeCanvas::HandleKey(UINT msg, WPARAM wParam, LPARAM lParam) {
    const UINT vk = static_cast<UINT>(wParam);
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) {
        // While the config panel records a hotkey or edits a field, its keys
        // (Escape included, which cancels there) are never intercepted here.
        if (vk == VK_ESCAPE && !uiCapturingInput_) {
            // Esc first drops a Lasso selection (or aborts its drag); only an
            // Esc with nothing selected dismisses the freeze.
            if (!ClearSelection()) {
                InvokeDismiss();
            }
            return true;
        }
        if (!active_) {
            return false;
        }
        const ToolType currentTool = strokeEngine_.GetState().tool;
        const bool isShapeTool = currentTool == ToolType::Line || currentTool == ToolType::Arrow ||
                                 currentTool == ToolType::Rectangle || currentTool == ToolType::Ellipse;
        if (vk == VK_MENU && (currentTool == ToolType::Lasso || isShapeTool)) {
            // Alt is the Lasso clone / Shape snap-bypass modifier; a lone Alt
            // press / release must not reach DefWindowProc (keyboard menu mode).
            if (isShapeTool) {
                if (strokeEngine_.IsDrawing()) {
                    const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                    strokeEngine_.AddStrokePoint(lastPointerPos_, shiftHeld, -1.0f, true);
                } else {
                    strokeEngine_.UpdateCursor(lastPointerPos_, true, true);
                }
            }
            return true;
        }
        if (vk == VK_SHIFT && strokeEngine_.IsDrawing()) {
            const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
            strokeEngine_.AddStrokePoint(lastPointerPos_, true, -1.0f, altHeld);
            return true;
        }
        if (uiCapturingInput_) {
            return false;
        }
        const bool isRepeat = (static_cast<UINT_PTR>(lParam) & 0x40000000u) != 0; // previous key state
        return DispatchKeyShortcut(vk, isRepeat);
    }
    if (msg == WM_KEYUP || msg == WM_SYSKEYUP) {
        if (active_) {
            if (const KeyUpCallback onKeyUp = onKeyUp_; onKeyUp && onKeyUp(vk)) {
                return true;
            }
            if (vk == VK_SHIFT && strokeEngine_.IsDrawing()) {
                const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
                strokeEngine_.AddStrokePoint(lastPointerPos_, false, -1.0f, altHeld);
                return true;
            }
            const ToolType currentTool = strokeEngine_.GetState().tool;
            const bool isShapeTool = currentTool == ToolType::Line || currentTool == ToolType::Arrow ||
                                     currentTool == ToolType::Rectangle || currentTool == ToolType::Ellipse;
            if (vk == VK_MENU && (currentTool == ToolType::Lasso || isShapeTool)) {
                if (isShapeTool) {
                    if (strokeEngine_.IsDrawing()) {
                        const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                        strokeEngine_.AddStrokePoint(lastPointerPos_, shiftHeld, -1.0f, false);
                    } else {
                        strokeEngine_.UpdateCursor(lastPointerPos_, true, false);
                    }
                }
                return true;
            }
        }
    }
    return false;
}

bool FreezeCanvas::DispatchKeyShortcut(UINT vk, bool isRepeat) {
    if (!active_ || uiCapturingInput_) {
        return false;
    }
    const UINT mods = CurrentModifiers();
    if (MatchesActionKey(config_.hotkeyUndo, vk, mods)) {
        Undo(); // auto-repeat steps back through history
        return true;
    }
    if (MatchesActionKey(config_.hotkeyRedo, vk, mods)) {
        Redo(); // auto-repeat steps forward through history
        return true;
    }
    // One-shot actions ignore auto-repeat (a held toggle key must not flicker).
    if (MatchesActionKey(config_.hotkeyRadialMenu, vk, mods)) {
        if (!isRepeat && !strokeEngine_.IsDrawing()) {
            const POINT pt = CurrentPointerScreenPos();
            EndScaledCursor(/*warpCursor=*/true);
            // The held key's release flick-selects relative to the OS cursor,
            // so it must start exactly on the wheel's hub.
            POINT os{};
            if (!GetCursorPos(&os) || os.x != pt.x || os.y != pt.y) {
                SetCursorPos(pt.x, pt.y);
            }
            InvokeRadialMenu(pt, RadialTrigger::Key(vk));
        }
        return true;
    }
    if (MatchesActionKey(config_.hotkeyClear, vk, mods)) {
        if (!isRepeat) {
            ClearAll();
        }
        return true;
    }
    if (MatchesActionKey(config_.hotkeyToggleEraser, vk, mods)) {
        if (!isRepeat) {
            ToggleEraser();
        }
        return true;
    }
    if (MatchesActionKey(config_.hotkeyToggleConfig, vk, mods)) {
        if (!isRepeat) {
            InvokeToggleConfig();
        }
        return true;
    }
    // Built-in Lasso shortcuts come last so user-configured binds always win.
    return DispatchSelectionShortcut(vk, mods, isRepeat);
}

bool FreezeCanvas::DispatchSelectionShortcut(UINT vk, UINT mods, bool isRepeat) {
    if (strokeEngine_.IsDrawing()) {
        return false;
    }
    const bool lasso = strokeEngine_.GetState().tool == ToolType::Lasso;
    if (mods == MOD_CONTROL) {
        switch (vk) {
        case 'C':
            if (!isRepeat) {
                CopySelection();
            }
            return true;
        case 'X':
            if (!isRepeat) {
                CutSelection();
            }
            return true;
        case 'V':
            if (!isRepeat) {
                PasteSelection(/*atCursor=*/true);
            }
            return true;
        case 'D':
            if (!isRepeat) {
                DuplicateSelection();
            }
            return true;
        case 'A':
            if (!lasso) {
                return false;
            }
            if (!isRepeat) {
                SelectAllStrokes();
            }
            return true;
        default:
            return false;
        }
    }
    const bool hasSelection = strokeEngine_.HasSelection();
    if (mods == 0 && (vk == VK_DELETE || vk == VK_BACK) && hasSelection) {
        if (!isRepeat) {
            DeleteSelection();
        }
        return true;
    }
    if ((mods == 0 || mods == MOD_SHIFT) && hasSelection &&
        (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_UP || vk == VK_DOWN)) {
        const float step = (mods == MOD_SHIFT) ? 10.0f : 1.0f; // auto-repeat keeps nudging
        NudgeSelection(vk == VK_LEFT ? -step : (vk == VK_RIGHT ? step : 0.0f),
                       vk == VK_UP ? -step : (vk == VK_DOWN ? step : 0.0f));
        return true;
    }
    if (mods == 0 && vk == 'L') {
        if (!isRepeat) {
            SetTool(ToolType::Lasso);
        }
        return true;
    }
    return false;
}

bool FreezeCanvas::DispatchMouseShortcut(MouseBindButton button, const POINT* screenPt) {
    if (!active_ || uiCapturingInput_ || button == MouseBindButton::None) {
        return false;
    }
    const UINT mods = CurrentModifiers();
    if (MatchesActionMouse(config_.hotkeyRadialMenu, button, mods)) {
        if (!strokeEngine_.IsDrawing()) {
            POINT pt{};
            if (scaledCursorActive_) {
                pt.x = activeMonitor_.bounds.left + std::lround(virtualPos_.x);
                pt.y = activeMonitor_.bounds.top + std::lround(virtualPos_.y);
                EndScaledCursor(/*warpCursor=*/true);
            } else if (screenPt != nullptr) {
                pt = *screenPt;
            } else {
                pt = CurrentPointerScreenPos();
            }
            InvokeRadialMenu(pt, RadialTrigger::Mouse(button));
        }
        return true;
    }
    if (MatchesActionMouse(config_.hotkeyUndo, button, mods)) {
        Undo();
        return true;
    }
    if (MatchesActionMouse(config_.hotkeyRedo, button, mods)) {
        Redo();
        return true;
    }
    if (MatchesActionMouse(config_.hotkeyClear, button, mods)) {
        ClearAll();
        return true;
    }
    if (MatchesActionMouse(config_.hotkeyToggleEraser, button, mods)) {
        ToggleEraser();
        return true;
    }
    if (MatchesActionMouse(config_.hotkeyToggleConfig, button, mods)) {
        InvokeToggleConfig();
        return true;
    }
    return false;
}

void FreezeCanvas::ToggleEraser() {
    if (!active_) {
        return;
    }
    const bool erasing = strokeEngine_.GetState().tool == ToolType::Eraser;
    SetTool(erasing ? lastNonEraserTool_ : ToolType::Eraser);
}

void FreezeCanvas::InvokeToggleConfig() {
    // Copy first: the callback may replace onToggleConfig_.
    const ToggleConfigCallback callback = onToggleConfig_;
    if (callback) {
        callback();
    }
}

void FreezeCanvas::InvokeRadialMenu(POINT screenPt, RadialTrigger trigger) {
    const RadialMenuCallback callback = onRadialMenu_;
    if (callback) {
        callback(screenPt, trigger);
    }
}

LRESULT FreezeCanvas::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case CursorManager::kWmTabletQuerySystemGestureStatus:
        return CursorManager::kTabletDisableGestures;

    case WM_POINTERACTIVATE:
        return PA_NOACTIVATE;

    case WM_POINTERENTER:
    case WM_POINTERLEAVE:
    case WM_POINTERDOWN:
    case WM_POINTERUPDATE:
    case WM_POINTERUP:
    case WM_POINTERCAPTURECHANGED:
        if (HandlePointerMessage(msg, wParam)) {
            return 0;
        }
        break;

    case WM_LBUTTONDOWN:
        CursorManager::StylusTrace(L"Canvas LBUTTONDOWN extra=0x%08lX activePen=%u penInRange=%d",
                                   static_cast<unsigned long>(GetMessageExtraInfo()), activePenId_,
                                   penInRange_ ? 1 : 0);
        if (activePenId_ != 0 || CursorManager::IsPenMouseMessage() ||
            (penInRange_ && CursorManager::IsPenOrTouchMouseMessage())) {
            return 0; // already handled natively via WM_POINTER*
        }
        if (!CursorManager::IsPenOrTouchMouseMessage()) {
            const bool switchedFromPen = penInRange_ || penCursorSuppressed_;
            penInRange_ = false;
            penCursorSuppressed_ = false;
            if (switchedFromPen) {
                UpdateEraserCursorAndOverlay();
                RequestCursorRefresh();
            }
        }
        if (active_) {
            const DWORD downTime = static_cast<DWORD>(GetMessageTime());
            if (!InSendMessage()) {
                NoteRealInput(/*markPendingForTrace=*/true);
            }
            if (const PointerDownCallback onLeftDown = onLeftDown_) {
                onLeftDown();
            }
            // Clicking never activates the canvas (WS_EX_NOACTIVATE). If the
            // user moved focus to another app meanwhile, take it back for the
            // keyboard window.
            if (GetForegroundWindow() != keyboardHwnd_) {
                TakeKeyboardFocus();
            }
            const bool penOrTouch = CursorManager::IsPenOrTouchMouseMessage();
            if (penOrTouch) {
                EndScaledCursor(/*warpCursor=*/false); // pen / touch position absolutely
            }
            SetCapture(hwnd_);
            const bool shiftHeld = (wParam & MK_SHIFT) != 0;
            const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0; // Lasso: Alt+drag clones
            if (scaledCursorActive_) {
                // Scaled hover (or a stale drag from a lost button-up): the
                // click lands at the software cursor (the hidden OS cursor is
                // pinned under it), so the stroke starts there with zero jump.
                hasMouseMoveBaseline_ = false;
                mouseMoveBaselineMatched_ = false;
                lastPointerPos_ = virtualPos_;
                strokeEngine_.BeginStroke(virtualPos_, shiftHeld, -1.0f, altHeld);
            } else {
                const int clientX = GET_X_LPARAM(lParam);
                const int clientY = GET_Y_LPARAM(lParam);
                lastPointerPos_ = D2D1::Point2F(static_cast<float>(clientX), static_cast<float>(clientY));
                strokeEngine_.BeginStroke(lastPointerPos_, shiftHeld, -1.0f, altHeld);
                const ToolType activeTool = strokeEngine_.GetState().tool;
                const bool wantsHistory =
                    activeTool == ToolType::Pen || activeTool == ToolType::Highlighter ||
                    (activeTool == ToolType::Eraser && !config_.eraserWholeStroke) ||
                    (activeTool == ToolType::Lasso && strokeEngine_.IsSelecting() &&
                     !strokeEngine_.IsDraggingSelection() && !strokeEngine_.IsScalingSelection());
                // 1.00x, pen/touch, or "Always" hook mode keeps the native cursor
                // and WM_MOUSEMOVE (speedHook_ already scales OS motion).
                if (IsScaledSensitivity() && !penOrTouch && !speedHook_.IsRunning()) {
                    hasMouseMoveBaseline_ = false;
                    mouseMoveBaselineMatched_ = false;
                    BeginScaledCursor(lastPointerPos_);
                } else if (wantsHistory && !penOrTouch && !speedHook_.IsRunning() && !InSendMessage()) {
                    POINT screenPt{ clientX, clientY };
                    if (ClientToScreen(hwnd_, &screenPt)) {
                        mouseStrokeStartTime_ = downTime;
                        lastMouseMoveTime_ = downTime;
                        lastMouseMoveScreenPt_ = screenPt;
                        hasMouseMoveBaseline_ = true;
                        mouseMoveBaselineMatched_ = false;
                    } else {
                        hasMouseMoveBaseline_ = false;
                        mouseMoveBaselineMatched_ = false;
                    }
                } else {
                    hasMouseMoveBaseline_ = false;
                    mouseMoveBaselineMatched_ = false;
                }
            }
            EnforceCanvasCursor();
            return 0;
        }
        break;

    case WM_INPUT:
        if (scaledCursorActive_) {
            HandleRawInput(reinterpret_cast<HRAWINPUT>(lParam));
        }
        break; // DefWindowProc performs the required raw input cleanup

    case WM_MOUSEMOVE:
        if (activePenId_ != 0 || CursorManager::IsPenMouseMessage() ||
            (penInRange_ && CursorManager::IsPenOrTouchMouseMessage())) {
            return 0;
        }
        if (!CursorManager::IsPenOrTouchMouseMessage()) {
            // A real hardware mouse move confirms the user switched back from
            // pen to mouse even if WM_POINTERLEAVE was missed by a driver.
            const bool switchedFromPen = penInRange_ || penCursorSuppressed_;
            penInRange_ = false;
            penCursorSuppressed_ = false;
            if (penInvertedEraser_) {
                penInvertedEraser_ = false;
                strokeEngine_.SetTool(penPreInvertedTool_);
                NotifyStateChanged();
            }
            if (switchedFromPen && !scaledCursorActive_) {
                UpdateEraserCursorAndOverlay();
                RequestCursorRefresh();
            }
        }
        if (scaledCursorActive_) {
            // The OS cursor is pinned under the software cursor; raw deltas own it.
            return 0;
        }
        if (active_) {
            EnsureMouseTracking();
            // Fallback when "Always" hook couldn't be installed.
            if (!strokeEngine_.IsDrawing() && IsScaledHoverEnabled() && !speedHook_.IsRunning() &&
                !CursorManager::IsPenOrTouchMouseMessage() && TryEngageScaledHoverAtCursor()) {
                return 0;
            }
        }
        if (GetCursor() == nullptr) {
            RequestCursorRefresh();
        }
        if (active_) {
            if (strokeEngine_.IsDrawing()) {
                if (!InSendMessage()) {
                    NoteRealInput(/*markPendingForTrace=*/true);
                }
                const int clientX = GET_X_LPARAM(lParam);
                const int clientY = GET_Y_LPARAM(lParam);
                const bool shiftHeld = (wParam & MK_SHIFT) != 0;
                const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
                if (hasMouseMoveBaseline_ && !shiftHeld && !speedHook_.IsRunning() && !InSendMessage()) {
                    POINT screenPt{ clientX, clientY };
                    if (ClientToScreen(hwnd_, &screenPt)) {
                        ReplayMouseMoveHistory(screenPt, static_cast<DWORD>(GetMessageTime()), shiftHeld, altHeld);
                    }
                }
                lastPointerPos_ = D2D1::Point2F(static_cast<float>(clientX), static_cast<float>(clientY));
                strokeEngine_.AddStrokePoint(lastPointerPos_, shiftHeld, -1.0f, altHeld);
                if (GetCapture() == hwnd_) {
                    EnforceCanvasCursor();
                }
            } else {
                const bool wasIdle = IsDisplayIdleForHoverWake();
                if (!InSendMessage()) {
                    NoteRealInput(/*markPendingForTrace=*/false);
                }
                D2D1_POINT_2F pt = D2D1::Point2F(static_cast<float>(GET_X_LPARAM(lParam)),
                                                 static_cast<float>(GET_Y_LPARAM(lParam)));
                bool inside = true;
                POINT live{};
                if (scaledCursorHandoffPending_) {
                    scaledCursorHandoffPending_ = false;
                    if (GetCursorPos(&live)) {
                        // Moves queued while the cursor was pinned can still
                        // arrive after a handoff; trust the live cursor position.
                        inside = WindowFromPoint(live) == hwnd_;
                        ScreenToClient(hwnd_, &live);
                        pt = D2D1::Point2F(static_cast<float>(live.x), static_cast<float>(live.y));
                    }
                }
                const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
                lastPointerPos_ = pt;
                strokeEngine_.UpdateCursor(pt, inside, altHeld);
                MaybeWakeDisplayOnHover(wasIdle);
            }
        }
        return 0;

    case WM_LBUTTONUP: {
        if (activePenId_ != 0 || CursorManager::IsPenMouseMessage() ||
            (penInRange_ && CursorManager::IsPenOrTouchMouseMessage())) {
            return 0;
        }
        // Commit the stroke BEFORE ReleaseCapture(), because ReleaseCapture()
        // synchronously dispatches WM_CAPTURECHANGED (which cancels active strokes).
        const bool wasDrawing = active_ && strokeEngine_.IsDrawing();
        hasMouseMoveBaseline_ = false;
        mouseMoveBaselineMatched_ = false;
        if (wasDrawing) {
            // With the scaled cursor lParam is the pinned, rounded pixel;
            // the stroke really ends at the sub-pixel software cursor.
            lastPointerPos_ = scaledCursorActive_
                                  ? virtualPos_
                                  : D2D1::Point2F(static_cast<float>(GET_X_LPARAM(lParam)),
                                                  static_cast<float>(GET_Y_LPARAM(lParam)));
            const bool shiftHeld = (wParam & MK_SHIFT) != 0;
            const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
            strokeEngine_.EndStroke(lastPointerPos_, shiftHeld, -1.0f, altHeld);
        }
        if (scaledCursorActive_) {
            const POINT screenPt{ activeMonitor_.bounds.left + std::lround(virtualPos_.x),
                                  activeMonitor_.bounds.top + std::lround(virtualPos_.y) };
            if (active_ && IsScaledHoverEnabled() && !IsPointOverUi(screenPt)) {
                // "Always": glide on in scaled hover from the stroke's end point.
                strokeEngine_.UpdateCursor(virtualPos_, true);
            } else {
                EndScaledCursor(/*warpCursor=*/true);
            }
        }
        if (GetCapture() == hwnd_) {
            ReleaseCapture();
        }
        if (wasDrawing) {
            NotifyStateChanged();
            if (strokeEngine_.GetState().tool == ToolType::Lasso) {
                RequestCursorRefresh(); // the selection box moved or changed under the cursor
            }
            return 0;
        }
        break;
    }

    case WM_RBUTTONDOWN:
        CursorManager::StylusTrace(L"Canvas RBUTTONDOWN extra=0x%08lX activePen=%u penInRange=%d",
                                   static_cast<unsigned long>(GetMessageExtraInfo()), activePenId_,
                                   penInRange_ ? 1 : 0);
        if (activePenId_ != 0 || CursorManager::IsPenMouseMessage() ||
            (penInRange_ && CursorManager::IsPenOrTouchMouseMessage())) {
            return 0; // Windows Ink pen barrel / press-and-hold handled via WM_POINTER*
        }
        if (active_) {
            // Pressing RMB mid-stroke cancels the in-progress stroke cleanly
            // instead of running any right-click shortcut.
            if (strokeEngine_.IsDrawing()) {
                EndScaledCursor(/*warpCursor=*/true);
                if (GetCapture() == hwnd_) {
                    ReleaseCapture(); // triggers WM_CAPTURECHANGED -> CancelActiveStroke
                } else {
                    hasMouseMoveBaseline_ = false;
                    mouseMoveBaselineMatched_ = false;
                    strokeEngine_.CancelActiveStroke();
                    NotifyStateChanged();
                    if (strokeEngine_.GetState().tool == ToolType::Lasso) {
                        RequestCursorRefresh();
                    }
                }
                return 0;
            }
            POINT screenPt{};
            if (scaledCursorActive_) {
                screenPt.x = activeMonitor_.bounds.left + std::lround(virtualPos_.x);
                screenPt.y = activeMonitor_.bounds.top + std::lround(virtualPos_.y);
            } else {
                screenPt.x = GET_X_LPARAM(lParam);
                screenPt.y = GET_Y_LPARAM(lParam);
                ClientToScreen(hwnd_, &screenPt);
            }
            if (DispatchMouseShortcut(MouseBindButton::Right, &screenPt)) {
                swallowedButtonUps_ |= ButtonBit(MouseBindButton::Right);
                return 0;
            }
            return 0;
        }
        break;

    case WM_RBUTTONUP:
        if (activePenId_ != 0 || CursorManager::IsPenMouseMessage() ||
            (penInRange_ && CursorManager::IsPenOrTouchMouseMessage())) {
            return 0;
        }
        if ((swallowedButtonUps_ & ButtonBit(MouseBindButton::Right)) != 0) {
            swallowedButtonUps_ &= ~ButtonBit(MouseBindButton::Right);
            return 0;
        }
        break;

    case WM_XBUTTONDOWN:
    case WM_XBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP: {
        // Custom mouse shortcuts. With the scaled cursor active the clip keeps
        // the OS cursor on the canvas, so these still arrive here (and only
        // here: WM_INPUT never dispatches buttons, so a click fires once).
        const bool isX = msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP;
        const bool down = msg == WM_XBUTTONDOWN || msg == WM_MBUTTONDOWN;
        MouseBindButton button = MouseBindButton::Middle;
        if (isX) {
            const WORD xButton = GET_XBUTTON_WPARAM(wParam);
            button = xButton == XBUTTON1   ? MouseBindButton::XButton1
                     : xButton == XBUTTON2 ? MouseBindButton::XButton2
                                           : MouseBindButton::None;
        }
        const LRESULT handled = isX ? TRUE : 0;
        if (button == MouseBindButton::None) {
            break;
        }
        if (down) {
            POINT screenPt{};
            if (scaledCursorActive_) {
                screenPt.x = activeMonitor_.bounds.left + std::lround(virtualPos_.x);
                screenPt.y = activeMonitor_.bounds.top + std::lround(virtualPos_.y);
            } else {
                screenPt.x = GET_X_LPARAM(lParam);
                screenPt.y = GET_Y_LPARAM(lParam);
                ClientToScreen(hwnd_, &screenPt);
            }
            if (DispatchMouseShortcut(button, &screenPt)) {
                swallowedButtonUps_ |= ButtonBit(button);
                return handled; // never leaks as browser Back / Forward
            }
        } else if ((swallowedButtonUps_ & ButtonBit(button)) != 0) {
            // DefWindowProc would turn this up into WM_APPCOMMAND.
            swallowedButtonUps_ &= ~ButtonBit(button);
            return handled;
        }
        break;
    }

    case WM_MOUSELEAVE:
        trackingMouse_ = false;
        if (active_ && !scaledCursorActive_) {
            strokeEngine_.UpdateCursor(D2D1::Point2F(0.0f, 0.0f), false);
        }
        return 0;

    case WM_CANCELMODE:
        EndScaledCursor(/*warpCursor=*/true);
        break; // DefWindowProc releases the capture (-> WM_CAPTURECHANGED)

    case WM_CAPTURECHANGED: {
        const bool drawing = active_ && strokeEngine_.IsDrawing();
        hasMouseMoveBaseline_ = false;
        mouseMoveBaselineMatched_ = false;
        // A stroke lost its capture: always unclip. Plain scaled hover holds no
        // capture, so it survives our own ReleaseCapture() in WM_LBUTTONUP.
        if (drawing || !active_ || !IsScaledHoverEnabled()) {
            EndScaledCursor(/*warpCursor=*/true);
        }
        if (drawing) {
            strokeEngine_.CancelActiveStroke();
            NotifyStateChanged();
            if (strokeEngine_.GetState().tool == ToolType::Lasso) {
                RequestCursorRefresh();
            }
        }
        return 0;
    }

    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        // Keys normally arrive at the keyboard window; this covers any code
        // path that focuses the canvas itself.
        if (HandleKey(msg, wParam, lParam)) {
            return 0;
        }
        break;

    case WM_CLOSE:
        // The window is reused across activations; only Shutdown() destroys it.
        InvokeDismiss();
        return 0;

    case WM_SETCURSOR:
        if (scaledCursorActive_ || LOWORD(lParam) == HTCLIENT) {
            SetCursor(GetCanvasCursor());
            return TRUE;
        }
        break;

    case WM_TIMER:
        if (wParam == kGlowCleanupTimerId) {
            // The pop-up / fade-away animation has finished: free the glow.
            ReleaseGlowResources(/*commit=*/true);
            return 0;
        }
        break;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
        // Content comes exclusively from explicit presents; never redraw here.
        ValidateRect(hwnd_, nullptr);
        return 0;

    case WM_DISPLAYCHANGE:
        if (active_) {
            InvokeDismiss();
        }
        return 0;

    case WM_DPICHANGED:
        // The canvas is sized in physical pixels to the monitor bounds; ignore
        // the suggested rect so DPI changes never resize or move it.
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace wind
