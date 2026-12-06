#pragma once

#include "../drawing/DrawingTypes.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace wind {

// std::clamp passes NaN straight through; a NaN setting would poison widths,
// dirty rects and slider layout, so it falls back to the default instead.
inline float ClampSetting(float value, float lo, float hi, float fallback) noexcept {
    return std::isnan(value) ? fallback : std::clamp(value, lo, hi);
}

enum class BindingKind : int {
    None = 0,
    Key = 1,
    MouseButton = 2,
};

enum class MouseBindButton : UINT {
    None = 0,
    XButton1 = 1, // Mouse 4 (Back)
    XButton2 = 2, // Mouse 5 (Forward)
    Middle = 3,   // Middle Click
    Right = 4,    // Right Click (in-freeze actions such as Quick Wheel)
};

struct InputBinding {
    BindingKind kind = BindingKind::None;
    UINT code = 0;      // Virtual-key code for Key; MouseBindButton value for MouseButton
    UINT modifiers = 0; // Bitmask of MOD_CONTROL | MOD_ALT | MOD_SHIFT

    static constexpr InputBinding None() noexcept {
        return InputBinding{ BindingKind::None, 0, 0 };
    }
    static constexpr InputBinding Key(UINT vk, UINT mods = 0) noexcept {
        return InputBinding{ BindingKind::Key, vk, mods & (MOD_CONTROL | MOD_ALT | MOD_SHIFT) };
    }
    static constexpr InputBinding Mouse(MouseBindButton btn, UINT mods = 0) noexcept {
        return InputBinding{ BindingKind::MouseButton, static_cast<UINT>(btn),
                             mods & (MOD_CONTROL | MOD_ALT | MOD_SHIFT) };
    }

    bool IsEmpty() const noexcept { return kind == BindingKind::None || code == 0; }

    void Sanitize() noexcept {
        modifiers &= (MOD_CONTROL | MOD_ALT | MOD_SHIFT);
        if (kind == BindingKind::Key) {
            if (code == 0 || code > 0xFE) {
                *this = None();
            }
        } else if (kind == BindingKind::MouseButton) {
            if (code < 1 || code > 4) {
                *this = None();
            }
        } else {
            *this = None();
        }
    }
};

inline bool operator==(const InputBinding& a, const InputBinding& b) noexcept {
    return a.kind == b.kind && a.code == b.code && a.modifiers == b.modifiers;
}

inline bool operator!=(const InputBinding& a, const InputBinding& b) noexcept {
    return !(a == b);
}

// Primary + secondary bindings for any action.
struct ActionBinding {
    InputBinding primary = InputBinding::None();
    InputBinding secondary = InputBinding::None();

    static constexpr ActionBinding Pair(InputBinding first, InputBinding second = InputBinding::None()) noexcept {
        return ActionBinding{ first, second };
    }

    bool IsEmpty() const noexcept { return primary.IsEmpty() && secondary.IsEmpty(); }

    bool Contains(const InputBinding& b) const noexcept {
        return !b.IsEmpty() && (primary == b || secondary == b);
    }

    void Sanitize() noexcept {
        primary.Sanitize();
        secondary.Sanitize();
        if (!primary.IsEmpty() && secondary == primary) {
            secondary = InputBinding::None();
        }
    }
};

inline bool operator==(const ActionBinding& a, const ActionBinding& b) noexcept {
    return a.primary == b.primary && a.secondary == b.secondary;
}

inline bool operator!=(const ActionBinding& a, const ActionBinding& b) noexcept {
    return !(a == b);
}

// Identifies which key, mouse button, or stylus barrel opened the cursor radial
// menu so hold-to-flick tracks the matching release cleanly.
struct RadialTrigger {
    enum class Kind { TapOnly = 0, MouseButton = 1, Key = 2, PenBarrel = 3 };
    Kind kind = Kind::TapOnly;
    UINT code = 0; // MouseBindButton for MouseButton, vk for Key, pointerId for PenBarrel

    static constexpr RadialTrigger TapOnly() noexcept { return RadialTrigger{ Kind::TapOnly, 0 }; }
    static constexpr RadialTrigger Mouse(MouseBindButton btn) noexcept {
        return RadialTrigger{ Kind::MouseButton, static_cast<UINT>(btn) };
    }
    static constexpr RadialTrigger Key(UINT vk) noexcept { return RadialTrigger{ Kind::Key, vk }; }
    static constexpr RadialTrigger PenBarrel(UINT32 pointerId) noexcept {
        return RadialTrigger{ Kind::PenBarrel, pointerId };
    }
    bool IsHold() const noexcept { return kind != Kind::TapOnly && (kind == Kind::PenBarrel || code != 0); }
};

// Human-readable display label (e.g. "Alt + `", "Ctrl + Z", "Right Click", "Mouse 4", "Unbound").
std::wstring FormatInputBinding(const InputBinding& binding);
// Formats an ActionBinding pair (e.g. "Alt + `" or "Alt + ` / Mouse 4").
std::wstring FormatActionBinding(const ActionBinding& binding);

// Persistent user preferences for drawing feel, custom palette/sizes, shapes,
// hotkeys/mouse buttons, and overlay aesthetics. Stored as plain UTF-8
// key=value lines in %APPDATA%\WindFreezeDraw\config.ini with zero dependencies.
struct AppConfig {
    // --- Brush & Smoothing ---
    bool smoothingEnabled = true;             // Mouse stroke smoothing
    float smoothingStrength = 0.50f;          // 0.0 (crisp/raw) .. 1.0 (silky stabilized)
    bool stylusSmoothingEnabled = false;      // Stylus (Windows Ink) stroke smoothing
    float stylusSmoothingStrength = 0.25f;    // 0.0 (crisp/raw) .. 1.0 (silky stabilized)
    float drawingSensitivity = 1.00f;         // 0.15x .. 2.50x cursor/mouse speed multiplier
    bool sensitivityAlwaysWhileFrozen = false;// false = only while drawing; true = always while frozen
    bool eraserWholeStroke = false;           // false = partial pixel erase; true = erase full trace on touch
    float highlighterOpacity = kHighlighterAlpha; // 0.15 .. 0.75

    // Custom Small / Medium / Large preset widths (in DIPs).
    std::array<float, 3> penSizesDip = { 3.0f, 6.0f, 11.0f };
    std::array<float, 3> highlighterSizesDip = { 16.0f, 26.0f, 40.0f };
    std::array<float, 3> eraserSizesDip = { 18.0f, 32.0f, 52.0f };

    // --- Shapes ---
    bool shapeFilled = false;
    float shapeFillAlpha = 0.22f;     // 0.08 .. 0.65
    bool shapeDashed = false;
    float rectCornerRadiusDip = 8.0f; // 0.0 (sharp) .. 28.0 (rounded)
    bool arrowDoubleHeaded = false;
    bool shapeSnapEnabled = true;
    float shapeSnapRadiusDip = 12.0f; // 4.0 .. 32.0 DIPs

    // --- Custom Palette (6 editable swatches) ---
    std::array<D2D1_COLOR_F, kColorPaletteCount> palette = kColorPalette;

    // --- Hotkeys & Mouse Button Mappings (Primary + Secondary per action) ---
    ActionBinding hotkeyToggleFreeze = ActionBinding::Pair(InputBinding::Key(VK_OEM_3, MOD_ALT));
    ActionBinding hotkeyRadialMenu = ActionBinding::Pair(InputBinding::Mouse(MouseBindButton::Right));
    ActionBinding hotkeyUndo = ActionBinding::Pair(InputBinding::Key('Z', MOD_CONTROL));
    ActionBinding hotkeyRedo =
        ActionBinding::Pair(InputBinding::Key('Y', MOD_CONTROL), InputBinding::Key('Z', MOD_CONTROL | MOD_SHIFT));
    ActionBinding hotkeyClear = ActionBinding::Pair(InputBinding::Key('C', 0));
    ActionBinding hotkeyToggleEraser = ActionBinding::Pair(InputBinding::Key('E', 0));
    ActionBinding hotkeyToggleConfig = ActionBinding::Pair(InputBinding::None());

    // --- Overlay ---
    bool showBottomGlow = true;
    float bottomGlowIntensity = 1.0f; // 0.0 .. 1.5
    bool rememberCanvasState = true;  // keep drawings & undo/redo across close/reopen
    bool penPressureEnabled = true;   // variable-width strokes from Windows Ink pen pressure
    // Off: the toolbox, wheel and settings are hidden from OBS / screenshots
    // (only the drawing is recorded). On: they show up in captures too.
    bool showUiInCapture = false;

    static AppConfig Default() noexcept { return AppConfig{}; }

    void ResetHotkeys() noexcept {
        hotkeyToggleFreeze = ActionBinding::Pair(InputBinding::Key(VK_OEM_3, MOD_ALT));
        hotkeyRadialMenu = ActionBinding::Pair(InputBinding::Mouse(MouseBindButton::Right));
        hotkeyUndo = ActionBinding::Pair(InputBinding::Key('Z', MOD_CONTROL));
        hotkeyRedo =
            ActionBinding::Pair(InputBinding::Key('Y', MOD_CONTROL), InputBinding::Key('Z', MOD_CONTROL | MOD_SHIFT));
        hotkeyClear = ActionBinding::Pair(InputBinding::Key('C', 0));
        hotkeyToggleEraser = ActionBinding::Pair(InputBinding::Key('E', 0));
        hotkeyToggleConfig = ActionBinding::Pair(InputBinding::None());
    }

    void Sanitize() noexcept {
        const AppConfig defaults{};
        smoothingStrength = ClampSetting(smoothingStrength, 0.0f, 1.0f, defaults.smoothingStrength);
        stylusSmoothingStrength =
            ClampSetting(stylusSmoothingStrength, 0.0f, 1.0f, defaults.stylusSmoothingStrength);
        drawingSensitivity = ClampSetting(drawingSensitivity, 0.15f, 2.50f, defaults.drawingSensitivity);
        highlighterOpacity = ClampSetting(highlighterOpacity, 0.15f, 0.75f, defaults.highlighterOpacity);

        for (size_t i = 0; i < 3; ++i) {
            penSizesDip[i] = ClampSetting(penSizesDip[i], 1.5f, 28.0f, defaults.penSizesDip[i]);
            highlighterSizesDip[i] = ClampSetting(highlighterSizesDip[i], 8.0f, 68.0f, defaults.highlighterSizesDip[i]);
            eraserSizesDip[i] = ClampSetting(eraserSizesDip[i], 10.0f, 96.0f, defaults.eraserSizesDip[i]);
        }

        shapeFillAlpha = ClampSetting(shapeFillAlpha, 0.08f, 0.65f, defaults.shapeFillAlpha);
        rectCornerRadiusDip = ClampSetting(rectCornerRadiusDip, 0.0f, 28.0f, defaults.rectCornerRadiusDip);
        shapeSnapRadiusDip = ClampSetting(shapeSnapRadiusDip, 4.0f, 32.0f, defaults.shapeSnapRadiusDip);

        for (D2D1_COLOR_F& c : palette) {
            c.r = ClampSetting(c.r, 0.0f, 1.0f, 1.0f);
            c.g = ClampSetting(c.g, 0.0f, 1.0f, 1.0f);
            c.b = ClampSetting(c.b, 0.0f, 1.0f, 1.0f);
            c.a = 1.0f;
        }

        // Never allow Right Click as a global freeze shortcut (would hijack
        // Windows context menus everywhere).
        const auto stripGlobalRight = [](InputBinding& b) {
            if (b.kind == BindingKind::MouseButton &&
                static_cast<MouseBindButton>(b.code) == MouseBindButton::Right) {
                b = InputBinding::None();
            }
        };
        stripGlobalRight(hotkeyToggleFreeze.primary);
        stripGlobalRight(hotkeyToggleFreeze.secondary);
        hotkeyToggleFreeze.Sanitize();
        hotkeyRadialMenu.Sanitize();
        hotkeyUndo.Sanitize();
        hotkeyRedo.Sanitize();
        hotkeyClear.Sanitize();
        hotkeyToggleEraser.Sanitize();
        hotkeyToggleConfig.Sanitize();

        bottomGlowIntensity = ClampSetting(bottomGlowIntensity, 0.0f, 1.5f, defaults.bottomGlowIntensity);
    }
};

inline bool ColorNearlyEqual(const D2D1_COLOR_F& a, const D2D1_COLOR_F& b) noexcept {
    constexpr float kEps = 0.0005f;
    return std::fabs(a.r - b.r) < kEps && std::fabs(a.g - b.g) < kEps &&
           std::fabs(a.b - b.b) < kEps && std::fabs(a.a - b.a) < kEps;
}

inline bool FloatNearlyEqual(float a, float b) noexcept {
    return std::fabs(a - b) < 0.0005f;
}

inline bool operator==(const AppConfig& a, const AppConfig& b) noexcept {
    if (a.smoothingEnabled != b.smoothingEnabled ||
        !FloatNearlyEqual(a.smoothingStrength, b.smoothingStrength) ||
        a.stylusSmoothingEnabled != b.stylusSmoothingEnabled ||
        !FloatNearlyEqual(a.stylusSmoothingStrength, b.stylusSmoothingStrength) ||
        !FloatNearlyEqual(a.drawingSensitivity, b.drawingSensitivity) ||
        a.sensitivityAlwaysWhileFrozen != b.sensitivityAlwaysWhileFrozen ||
        a.eraserWholeStroke != b.eraserWholeStroke ||
        !FloatNearlyEqual(a.highlighterOpacity, b.highlighterOpacity) ||
        a.shapeFilled != b.shapeFilled ||
        !FloatNearlyEqual(a.shapeFillAlpha, b.shapeFillAlpha) ||
        a.shapeDashed != b.shapeDashed ||
        !FloatNearlyEqual(a.rectCornerRadiusDip, b.rectCornerRadiusDip) ||
        a.arrowDoubleHeaded != b.arrowDoubleHeaded ||
        a.shapeSnapEnabled != b.shapeSnapEnabled ||
        !FloatNearlyEqual(a.shapeSnapRadiusDip, b.shapeSnapRadiusDip) ||
        a.hotkeyToggleFreeze != b.hotkeyToggleFreeze ||
        a.hotkeyRadialMenu != b.hotkeyRadialMenu ||
        a.hotkeyUndo != b.hotkeyUndo ||
        a.hotkeyRedo != b.hotkeyRedo ||
        a.hotkeyClear != b.hotkeyClear ||
        a.hotkeyToggleEraser != b.hotkeyToggleEraser ||
        a.hotkeyToggleConfig != b.hotkeyToggleConfig ||
        a.showBottomGlow != b.showBottomGlow ||
        !FloatNearlyEqual(a.bottomGlowIntensity, b.bottomGlowIntensity) ||
        a.rememberCanvasState != b.rememberCanvasState ||
        a.penPressureEnabled != b.penPressureEnabled ||
        a.showUiInCapture != b.showUiInCapture) {
        return false;
    }
    for (size_t i = 0; i < 3; ++i) {
        if (!FloatNearlyEqual(a.penSizesDip[i], b.penSizesDip[i]) ||
            !FloatNearlyEqual(a.highlighterSizesDip[i], b.highlighterSizesDip[i]) ||
            !FloatNearlyEqual(a.eraserSizesDip[i], b.eraserSizesDip[i])) {
            return false;
        }
    }
    for (size_t i = 0; i < kColorPaletteCount; ++i) {
        if (!ColorNearlyEqual(a.palette[i], b.palette[i])) {
            return false;
        }
    }
    return true;
}

inline bool operator!=(const AppConfig& a, const AppConfig& b) noexcept {
    return !(a == b);
}

inline D2D1_COLOR_F GetColorForTool(ToolType tool, int colorIndex, const AppConfig& config) noexcept {
    return GetColorForTool(tool, colorIndex, config.palette, config.highlighterOpacity);
}

inline float GetStrokeWidthPx(ToolType tool, BrushSize size, float dpiScale, const AppConfig& config) noexcept {
    return GetStrokeWidthPx(tool, size, dpiScale, config.penSizesDip,
                            config.highlighterSizesDip, config.eraserSizesDip);
}

// Returns %APPDATA%\WindFreezeDraw\config.ini (empty if unavailable).
std::wstring GetDefaultConfigPath();

// Loads configuration from `path` (or GetDefaultConfigPath() if empty).
// Missing files leave `outConfig` at defaults and return false cleanly.
bool LoadConfig(AppConfig& outConfig, const std::wstring& path = {});

// Persists configuration atomically to `path` (or GetDefaultConfigPath() if empty).
bool SaveConfig(const AppConfig& config, const std::wstring& path = {});

} // namespace wind
