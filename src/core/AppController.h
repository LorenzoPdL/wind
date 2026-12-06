#pragma once

#include "core/AppConfig.h"
#include "core/ComUtil.h"
#include "core/MonitorUtil.h"
#include "core/MouseBindingHook.h"
#include "graphics/FreezeCanvas.h"
#include "graphics/GraphicsDevice.h"
#include "ui/ConfigPanel.h"
#include "ui/FloatingToolbox.h"
#include "ui/RadialMenu.h"

#include <string>
#include <vector>

namespace wind {

// Owns the application's long-lived pieces: the GPU device, the freeze canvas,
// a hidden controller window, the tray icon and the global hotkey.
//
// All methods must be called on the UI thread that runs the message loop.
class AppController final {
public:
    AppController() = default;
    ~AppController();

    AppController(const AppController&) = delete;
    AppController& operator=(const AppController&) = delete;
    AppController(AppController&&) = delete;
    AppController& operator=(AppController&&) = delete;

    bool Initialize(HINSTANCE hInstance);
    void Shutdown(); // Idempotent.

    // Captures the monitor under the cursor and shows the canvas.
    // If freeze mode is already active, this toggles it off instead.
    void ActivateFreeze();
    void DeactivateFreeze();
    bool IsFreezeActive() const;

    // Batched high-polling-rate rendering hooks used by wWinMain.
    bool HasPendingCanvasRender() const;
    bool HasLatencyTokenHeld() const;
    HANDLE GetFrameLatencyWaitableObject() const;
    void FlushPendingCanvasRender(bool alreadyWaitedForLatency,
                                  bool waitForLatency = true,
                                  double waitMs = 0.0,
                                  bool waitTimedOut = false);

    const std::wstring& GetHotkeyLabel() const noexcept { return hotkeyLabel_; }

private:
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);

    bool CreateControllerWindow();
    void DestroyControllerWindow();

    void RegisterGlobalHotkey();
    void UnregisterGlobalHotkey();
    void RegisterEscapeHotkey();
    void UnregisterEscapeHotkey();
    bool IsToggleHotkeyId(int id) const;

    bool AddTrayIcon();
    void RemoveTrayIcon();
    void UpdateTrayTooltip();
    void ShowTrayNotification(const wchar_t* title, const wchar_t* text);
    void HandleTrayCallback(WPARAM wParam, LPARAM lParam);
    void ShowTrayMenu(POINT anchor);
    void HandleMenuCommand(UINT commandId);
    void ShowHotkeyInfo();
    void ToggleConfigPanel(bool fromTray, ConfigTab initialTab = ConfigTab::Brush);
    void ApplyConfig(const AppConfig& config, bool persist);
    void FlushPendingConfigSave();
    void SyncToolboxState();
    bool IsConfigPanelOpen() const;
    bool IsPointOverOverlayUi(POINT screenPt) const;
    void RefreshCursor();
    bool NeedsDeviceRecovery() const;
    std::wstring BuildTooltipText() const;

    HINSTANCE hInstance_ = nullptr;
    HWND hwnd_ = nullptr;
    UINT taskbarCreatedMessage_ = 0;

    bool classRegistered_ = false;
    bool canvasInitialized_ = false;
    bool toolboxInitialized_ = false;
    bool radialMenuInitialized_ = false;
    bool configPanelInitialized_ = false;
    bool graphicsStarted_ = false;
    bool hotkeyRegistered_ = false;
    bool escapeHotkeyRegistered_ = false;
    bool uiCapturingInput_ = false;
    bool trayIconAdded_ = false;
    bool menuOpen_ = false;
    bool hotkeyInfoOpen_ = false;
    bool configSavePending_ = false;
    bool shuttingDown_ = false;
    std::uint64_t activationGeneration_ = 0;

    MouseBindingHook toggleMouseHook_; // mouse-button toggle bindings, off the UI thread
    AppConfig config_{};
    std::vector<int> toggleHotkeyIds_;
    std::wstring hotkeyLabel_ = L"Unavailable";
    UniqueHIcon trayIcon_;

    // Declaration order matters: UI windows & canvas are destroyed before the device they share.
    bool penBarrelDown_ = false; // single authoritative barrel state shared by canvas & overlay UI
    GraphicsDevice graphics_;
    FreezeCanvas canvas_;
    FloatingToolbox toolbox_;
    RadialMenu radialMenu_;
    ConfigPanel configPanel_;
};

} // namespace wind
