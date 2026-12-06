#include "ConfigPanel.h"

#include "CursorManager.h"

#include <windowsx.h>

#include <d2d1effects.h>
#include <dwrite_3.h>

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <cwctype>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "../graphics/GraphicsDevice.h"

namespace wind {

namespace {

constexpr wchar_t kWindowClassName[] = L"WindConfigPanelClass";
constexpr wchar_t kWindowTitle[] = L"Wind Configuration";

constexpr UINT_PTR kExitTimerId = 1;
constexpr double kAnimSeconds = 0.185;
constexpr UINT kExitTimerSlackMs = 15;

constexpr UINT_PTR kDrainTimerId = 2;
constexpr UINT kDrainTimeoutMs = 700;

// Private messages posted by the low-level hooks (never handled inside the hook).
constexpr UINT kMsgHookEdit = WM_APP + 0x41;    // wParam: EditOp, lParam: character
constexpr UINT kMsgHookRecord = WM_APP + 0x42;  // wParam: RecordOp, lParam: MAKELPARAM(code, modifiers)
constexpr UINT kMsgHookOutside = WM_APP + 0x43;     // Left / right click outside while capturing
constexpr UINT kMsgHookDrained = WM_APP + 0x44;     // Every swallowed release arrived
constexpr UINT kMsgOutsideDismiss = WM_APP + 0x45;  // Click outside standalone settings window

enum EditOp : WPARAM {
    kEditChar = 1,
    kEditBackspace,
    kEditDelete,
    kEditCommit,
    kEditCancel,
    kEditPaste,
    kEditSelectAll,
    kEditDeselect,
};

enum RecordOp : WPARAM {
    kRecordKey = 1,
    kRecordMouse,
    kRecordCancel,
    kRecordClear,
};

constexpr UINT kMouseUpX1 = 1;
constexpr UINT kMouseUpX2 = 2;
constexpr UINT kMouseUpMiddle = 4;
constexpr UINT kMouseUpRight = 8;

// --- Shell (DIPs, multiplied by the monitor scale) ---------------------------
// Centered macOS Liquid Glass settings window with a left category sidebar and
// a spacious right content pane (584 x 468 DIP).
constexpr float kPanelWidthDip = 584.0f;
constexpr float kPanelHeightDip = 468.0f;
constexpr float kSidebarWidthDip = 154.0f;
constexpr float kHeaderHeightDip = 48.0f;
constexpr float kOuterRadiusDip = 16.0f;
constexpr float kShadowPadSideDip = 24.0f;
constexpr float kShadowPadTopDip = 18.0f;
constexpr float kShadowPadBottomDip = 34.0f;
constexpr float kEnterFromScale = 0.96f;
constexpr float kExitToScale = 0.97f;

// Layered Apple elevation shadow (baked once per Show()), same recipe as the toolbox.
// Airy and quiet: a soft ambient lift, a faint key and a whisper of contact,
// so the glass floats without a muddy dark halo.
constexpr float kAmbientShadowSigmaDip = 6.25f;
constexpr float kAmbientShadowDropDip = 4.0f;
constexpr float kAmbientShadowAlpha = 0.15f;
constexpr float kKeyShadowSigmaDip = 1.8f;
constexpr float kKeyShadowDropDip = 1.5f;
constexpr float kKeyShadowAlpha = 0.085f;
constexpr float kContactShadowSigmaDip = 0.5f;
constexpr float kContactShadowDropDip = 0.75f;
constexpr float kContactShadowAlpha = 0.07f;

// Frosted vibrancy backdrop.
constexpr float kBackdropBlurSigmaDip = 12.0f;
constexpr float kBackdropSaturation = 1.25f; // calm: no milky over-bright wash on light wallpapers

// Frost micro-grain tile.
constexpr UINT kGrainTilePx = 64;
constexpr float kGrainAlpha = 0.022f;
constexpr float kGrainLuminanceSpan = 0.68f;

// --- Palette ------------------------------------------------------------------
constexpr D2D1_COLOR_F kGlassTop{ 0.085f, 0.090f, 0.105f, 0.66f };
constexpr D2D1_COLOR_F kGlassBottom{ 0.062f, 0.066f, 0.080f, 0.74f };
constexpr float kGlassOpaqueTopAlpha = 0.86f;
constexpr float kGlassOpaqueBottomAlpha = 0.92f;
constexpr D2D1_COLOR_F kKeyline{ 0.0f, 0.0f, 0.0f, 0.14f }; // edge separation on white, not an outline
constexpr D2D1_COLOR_F kTitleColor{ 1.0f, 1.0f, 1.0f, 0.92f };
constexpr D2D1_COLOR_F kLabelColor{ 1.0f, 1.0f, 1.0f, 0.88f };
constexpr D2D1_COLOR_F kReadoutColor{ 1.0f, 1.0f, 1.0f, 0.80f };
constexpr D2D1_COLOR_F kCaptionColor{ 1.0f, 1.0f, 1.0f, 0.46f };
constexpr D2D1_COLOR_F kSeparator{ 1.0f, 1.0f, 1.0f, 0.07f };
constexpr D2D1_COLOR_F kAccent{ 0.039f, 0.518f, 1.000f, 1.0f };      // macOS System Blue #0A84FF
constexpr D2D1_COLOR_F kAccentHover{ 0.161f, 0.588f, 1.000f, 1.0f };
constexpr D2D1_COLOR_F kAccentText{ 0.600f, 0.800f, 1.000f, 1.0f };  // Blue-white label on a blue wash
constexpr D2D1_COLOR_F kSystemRed{ 1.000f, 0.271f, 0.227f, 1.0f };
constexpr D2D1_COLOR_F kWhite{ 1.0f, 1.0f, 1.0f, 1.0f };

// Gemini activation glow (Overlay tab preview): electric blue -> luminous cyan
// -> indigo-violet -> soft orchid-rose along the bottom horizon.
struct GlowStop {
    float t;
    D2D1_COLOR_F color;
};
constexpr GlowStop kGeminiGlowStops[] = {
    { 0.00f, { 0.259f, 0.522f, 0.957f, 1.0f } }, // #4285F4
    { 0.36f, { 0.267f, 0.831f, 1.000f, 1.0f } }, // #44D4FF
    { 0.70f, { 0.545f, 0.420f, 1.000f, 1.0f } }, // #8B6BFF
    { 1.00f, { 0.851f, 0.396f, 0.439f, 1.0f } }, // #D96570
};
constexpr float kGlowPreviewBodyHeight = 0.60f; // e-fold height of the glow body, fraction of the well
constexpr float kGlowPreviewBodyAlpha = 1.00f;  // at 150% intensity
constexpr float kGlowPreviewHorizonDip = 1.7f;  // caustic horizon half-thickness
constexpr float kGlowPreviewHorizonAlpha = 1.00f;
constexpr float kGlowPreviewHorizonWhite = 0.60f; // how far the horizon core whitens
constexpr float kGlowPreviewCoreWhite = 0.22f;    // luminous lift low in the glow body
constexpr float kGlowPreviewDotPitchDip = 5.0f; // staggered (hex) micro-dot pitch
constexpr float kGlowPreviewDotAlpha = 0.55f;
constexpr float kGlowPreviewDotWhite = 0.45f;
constexpr float kDisabledAlpha = 0.38f;

// --- Controls ------------------------------------------------------------------
constexpr int kCtlClose = 0;
constexpr int kCtlTab0 = 1; // .. 5
constexpr int kCtlHeader = 6;
// Brush.
constexpr int kCtlSmoothSourceSeg0 = 7; // .. 8 (Mouse | Stylus)
constexpr int kCtlSmoothToggle = 9;
constexpr int kCtlSmoothStrength = 10;
constexpr int kCtlDrawingSensitivity = 11;
constexpr int kCtlScopeSeg0 = 12; // .. 13 (While Drawing | Always)
constexpr int kCtlHighlighterOpacity = 14;
constexpr int kCtlEraserModeSeg0 = 15; // .. 16 (Partial | Full Trace)
constexpr int kCtlPresetSeg0 = 17; // .. 19
constexpr int kCtlPresetSmall = 20;
constexpr int kCtlPresetMedium = 21;
constexpr int kCtlPresetLarge = 22;
// Shapes.
constexpr int kCtlFillToggle = 23;
constexpr int kCtlFillOpacity = 24;
constexpr int kCtlDashedToggle = 25;
constexpr int kCtlCornerRadius = 26;
constexpr int kCtlDoubleArrowToggle = 27;
constexpr int kCtlSnapToggle = 28;
constexpr int kCtlSnapRadius = 29;
// Colors.
constexpr int kCtlSwatch0 = 30; // .. 35
constexpr int kCtlSvSquare = 36;
constexpr int kCtlHue = 37;
constexpr int kCtlHexField = 38;
constexpr int kCtlResetPalette = 39;
// Hotkeys (7 actions x 2 slots: Primary + Secondary).
constexpr int kCtlHotkeyBind0 = 40;  // .. 53 (14 binding pills)
constexpr int kCtlHotkeyClear0 = 54; // .. 67 (14 clear buttons)
constexpr int kCtlResetHotkeys = 68;
// Overlay.
constexpr int kCtlGlowToggle = 69;
constexpr int kCtlGlowIntensity = 70;
constexpr int kCtlRememberCanvasToggle = 71;
constexpr int kCtlPenPressureToggle = 72;
constexpr int kCtlShowUiCaptureToggle = 73;
constexpr int kCtlResetAll = 74;
// Typeable readout pill of every slider (same order as kSliderControls).
constexpr int kCtlReadout0 = 75; // .. 84
constexpr int kCtlCount = 85;

constexpr int kSliderControls[] = {
    kCtlSmoothStrength, kCtlDrawingSensitivity, kCtlHighlighterOpacity,
    kCtlPresetSmall,    kCtlPresetMedium,       kCtlPresetLarge,
    kCtlFillOpacity,    kCtlCornerRadius,       kCtlSnapRadius,
    kCtlGlowIntensity,
};
constexpr int kSliderCount = static_cast<int>(std::size(kSliderControls));
static_assert(kCtlReadout0 + kSliderCount == kCtlCount, "readout ids out of sync");

constexpr int kTabBrush = 0;
constexpr int kTabShapes = 1;
constexpr int kTabColors = 2;
constexpr int kTabHotkeys = 3;
constexpr int kTabOverlay = 4;

constexpr int kFmtPercent = 0;
constexpr int kFmtPx = 1;
constexpr int kFmtCorner = 2;
constexpr int kFmtMultiplier = 3;

// Drawing Sensitivity (pointer gain while drawing); 1.00x is the 1:1 default.
constexpr float kSensitivityMin = 0.15f;
constexpr float kSensitivityMax = 2.50f;
constexpr float kSensitivityStep = 0.05f;
constexpr float kSensitivityDefault = 1.00f;

// Wheel: one notch (120) = one step; Shift = 5 steps. Hue: 6 deg, Shift = 1 deg.
constexpr float kWheelCoarseMultiplier = 5.0f;
constexpr float kHueWheelDeg = 6.0f;
constexpr float kHueWheelFineDeg = 1.0f;

constexpr const wchar_t* kTabLabels[] = { L"Brush", L"Shapes", L"Colors", L"Hotkeys", L"Overlay" };
constexpr const wchar_t* kTabTitles[] = { L"Brush & Pen", L"Shapes", L"Color Palette",
                                          L"Shortcuts & Wheel", L"Overlay & Input" };
constexpr const wchar_t* kPresetLabels[] = { L"Pen", L"Highlighter", L"Eraser" };
constexpr const wchar_t* kSmoothSourceLabels[] = { L"Mouse", L"Stylus" };
constexpr const wchar_t* kScopeLabels[] = { L"While Drawing", L"Always" };
constexpr const wchar_t* kEraserModeLabels[] = { L"Partial", L"Full Trace" };
constexpr const wchar_t* kHotkeyNames[] = {
    L"Toggle Freeze",   L"Quick Wheel",  L"Undo Stroke",    L"Redo Stroke",
    L"Clear Canvas",    L"Toggle Eraser", L"Settings Window",
};
constexpr const wchar_t* kHotkeyScopes[] = {
    L"Global shortcut", L"While frozen", L"While frozen", L"While frozen",
    L"While frozen",    L"While frozen", L"While frozen",
};

// Panel-local layout rectangles in DIPs.
// Left sidebar: 0..154 DIP. Right content pane: 154..584 DIP (24 DIP inner margin).
struct DipRect {
    float l;
    float t;
    float r;
    float b;
};

constexpr float kColL = 178.0f;
constexpr float kColR = 562.0f;
constexpr float kColCenter = (kColL + kColR) * 0.5f;

constexpr DipRect kSidebarTitleRect{ 18.0f, 12.0f, 142.0f, 40.0f };
constexpr DipRect kSidebarFooterRect{ 18.0f, 430.0f, 142.0f, 456.0f };
constexpr float kSidebarItemL = 12.0f;
constexpr float kSidebarItemR = 142.0f;
constexpr float kSidebarItemTop = 58.0f;
constexpr float kSidebarItemHeight = 32.0f;
constexpr float kSidebarItemPitch = 38.0f;

constexpr DipRect kTitleRect{ kColL, 11.0f, 520.0f, 39.0f };
constexpr DipRect kCloseRect{ 544.0f, 14.0f, 564.0f, 34.0f };
constexpr DipRect kCloseHitRect{ 538.0f, 8.0f, 570.0f, 40.0f };
constexpr DipRect kHeaderRect{ 0.0f, 0.0f, kPanelWidthDip, kHeaderHeightDip };
constexpr float kMiniTrackRadiusDip = 7.0f;
constexpr float kFieldRadiusDip = 6.0f;

DipRect SidebarTabRect(size_t index) {
    const float t = kSidebarItemTop + kSidebarItemPitch * static_cast<float>(index);
    return DipRect{ kSidebarItemL, t, kSidebarItemR, t + kSidebarItemHeight };
}

// Brush tab.
constexpr DipRect kSmoothSourceSegTrack{ kColR - 180.0f, 66.0f, kColR - 50.0f, 88.0f };
constexpr DipRect kScopeLabelRect{ kColL, 186.0f, 350.0f, 208.0f };
constexpr DipRect kScopeSegTrack{ kColR - 176.0f, 186.0f, kColR, 208.0f };
constexpr DipRect kEraserModeLabelRect{ kColL, 264.0f, 350.0f, 286.0f };
constexpr DipRect kEraserModeSegTrack{ kColR - 176.0f, 264.0f, kColR, 286.0f };
constexpr float kBrushSeparatorY = 298.0f;
constexpr DipRect kPresetLabelRect{ kColL, 310.0f, 290.0f, 332.0f };
constexpr DipRect kPresetSegTrack{ 330.0f, 310.0f, kColR, 332.0f };

// Shapes tab.
constexpr DipRect kShapePreviewRect{ kColL, 314.0f, kColR, 438.0f };

// Colors tab.
constexpr float kSwatchCenterX = kColCenter;
constexpr float kSwatchCenterY = 86.0f;
constexpr float kSwatchPitchDip = 54.0f;
constexpr float kSwatchDiameterDip = 25.0f;
constexpr DipRect kSvRect{ kColL, 116.0f, kColR, 342.0f };
constexpr float kSvRadiusDip = 10.0f;
constexpr DipRect kHueRow{ kColL, 356.0f, kColR, 376.0f };
constexpr float kHueBarDip = 12.0f;
constexpr float kHueKnobDip = 9.0f;
constexpr DipRect kColorPreviewRect{ kColL, 408.0f, kColL + 28.0f, 434.0f };
constexpr DipRect kHexRect{ kColL + 38.0f, 408.0f, kColL + 124.0f, 434.0f };
constexpr DipRect kResetPaletteRect{ kColR - 122.0f, 408.0f, kColR, 434.0f };

// Hotkeys tab (7 actions x 2 side-by-side Primary / Secondary pills).
constexpr DipRect kHotkeyColAction{ kColL, 56.0f, 318.0f, 72.0f };
constexpr DipRect kHotkeyColPrimary{ 324.0f, 56.0f, 420.0f, 72.0f };
constexpr DipRect kHotkeyColSecondary{ 448.0f, 56.0f, 544.0f, 72.0f };
constexpr float kHotkeyRowTop = 76.0f;
constexpr float kHotkeyRowPitch = 40.0f;
constexpr float kHotkeyPrimaryL = 324.0f;
constexpr float kHotkeyPrimaryR = 420.0f;
constexpr float kHotkeySecondaryL = 448.0f;
constexpr float kHotkeySecondaryR = 544.0f;
constexpr DipRect kHotkeyCaptionRect{ kColL, 366.0f, kColR, 402.0f };
constexpr DipRect kResetHotkeysRect{ kColCenter - 68.0f, 416.0f, kColCenter + 68.0f, 442.0f };

// Overlay tab.
constexpr DipRect kGlowCaptionRect{ kColL, 148.0f, kColR, 180.0f };
constexpr DipRect kGlowPreviewRect{ kColL, 296.0f, kColR, 398.0f };
constexpr DipRect kResetAllRect{ kColCenter - 80.0f, 416.0f, kColCenter + 80.0f, 442.0f };

DipRect HotkeyRowRect(int action) {
    const float t = kHotkeyRowTop + kHotkeyRowPitch * static_cast<float>(action);
    return DipRect{ kColL, t, kColR, t + 32.0f };
}

DipRect HotkeyPillRect(int slot) {
    const int action = slot / 2;
    const bool secondary = (slot % 2) != 0;
    const DipRect row = HotkeyRowRect(action);
    const float l = secondary ? kHotkeySecondaryL : kHotkeyPrimaryL;
    const float r = secondary ? kHotkeySecondaryR : kHotkeyPrimaryR;
    return DipRect{ l, row.t + 3.0f, r, row.t + 29.0f };
}

DipRect HotkeyClearRect(int slot) {
    const int action = slot / 2;
    const bool secondary = (slot % 2) != 0;
    const DipRect row = HotkeyRowRect(action);
    const float pillR = secondary ? kHotkeySecondaryR : kHotkeyPrimaryR;
    return DipRect{ pillR + 2.0f, row.t + 7.0f, pillR + 18.0f, row.t + 25.0f };
}

struct SliderLayout {
    DipRect label;
    DipRect readout; // Typeable value pill
    DipRect track;
    float knobDip;
};

bool SliderLayoutFor(int control, SliderLayout& out) {
    const auto twoLine = [](float top) {
        return SliderLayout{ { kColL, top, kColR - 64.0f, top + 20.0f },
                             { kColR - 56.0f, top, kColR, top + 20.0f },
                             { kColL, top + 20.0f, kColR, top + 40.0f },
                             8.0f };
    };
    const auto inlineRow = [](float top) {
        return SliderLayout{ { kColL, top, kColL + 68.0f, top + 24.0f },
                             { kColR - 56.0f, top + 2.0f, kColR, top + 22.0f },
                             { kColL + 72.0f, top, kColR - 66.0f, top + 24.0f },
                             7.0f };
    };
    const auto compactTwoLine = [](float top) {
        return SliderLayout{ { kColL, top, kColR - 64.0f, top + 18.0f },
                             { kColR - 56.0f, top, kColR, top + 18.0f },
                             { kColL, top + 18.0f, kColR, top + 36.0f },
                             7.5f };
    };
    switch (control) {
    case kCtlSmoothStrength: out = compactTwoLine(96.0f); return true;
    case kCtlDrawingSensitivity: out = compactTwoLine(140.0f); return true;
    case kCtlHighlighterOpacity: out = compactTwoLine(218.0f); return true;
    case kCtlPresetSmall: out = inlineRow(344.0f); return true;
    case kCtlPresetMedium: out = inlineRow(376.0f); return true;
    case kCtlPresetLarge: out = inlineRow(408.0f); return true;
    case kCtlFillOpacity: out = compactTwoLine(92.0f); return true;
    case kCtlCornerRadius: out = compactTwoLine(164.0f); return true;
    case kCtlSnapRadius: out = compactTwoLine(266.0f); return true;
    case kCtlGlowIntensity: out = twoLine(102.0f); return true;
    default: return false;
    }
}

bool ToggleRowFor(int control, DipRect& out) {
    switch (control) {
    case kCtlSmoothToggle: out = { kColL, 66.0f, kColR, 88.0f }; return true;
    case kCtlFillToggle: out = { kColL, 64.0f, kColR, 86.0f }; return true;
    case kCtlDashedToggle: out = { kColL, 136.0f, kColR, 158.0f }; return true;
    case kCtlDoubleArrowToggle: out = { kColL, 208.0f, kColR, 230.0f }; return true;
    case kCtlSnapToggle: out = { kColL, 238.0f, kColR, 260.0f }; return true;
    case kCtlGlowToggle: out = { kColL, 68.0f, kColR, 92.0f }; return true;
    case kCtlRememberCanvasToggle: out = { kColL, 192.0f, kColR, 216.0f }; return true;
    case kCtlPenPressureToggle: out = { kColL, 224.0f, kColR, 248.0f }; return true;
    case kCtlShowUiCaptureToggle: out = { kColL, 256.0f, kColR, 280.0f }; return true;
    default: return false;
    }
}

bool IsReadoutControl(int control) {
    return control >= kCtlReadout0 && control < kCtlReadout0 + kSliderCount;
}

int SliderForReadout(int control) {
    return IsReadoutControl(control) ? kSliderControls[control - kCtlReadout0] : -1;
}

int ReadoutForSlider(int control) {
    for (int i = 0; i < kSliderCount; ++i) {
        if (kSliderControls[i] == control) {
            return kCtlReadout0 + i;
        }
    }
    return -1;
}

bool IsTextField(int control) {
    return IsReadoutControl(control) || control == kCtlHexField;
}

HCURSOR CursorFor(int control) {
    if (IsTextField(control)) {
        return CursorManager::IBeam();
    }
    return control >= 0 && control != kCtlHeader ? CursorManager::Hand() : CursorManager::Arrow();
}

// Which tab owns a control (-1: always present).
int ControlTab(int control) {
    if (IsReadoutControl(control)) {
        control = SliderForReadout(control);
    }
    if (control >= kCtlSmoothSourceSeg0 && control <= kCtlPresetLarge) {
        return kTabBrush;
    }
    if (control >= kCtlFillToggle && control <= kCtlSnapRadius) {
        return kTabShapes;
    }
    if (control >= kCtlSwatch0 && control <= kCtlResetPalette) {
        return kTabColors;
    }
    if (control >= kCtlHotkeyBind0 && control <= kCtlResetHotkeys) {
        return kTabHotkeys;
    }
    if (control >= kCtlGlowToggle && control <= kCtlResetAll) {
        return kTabOverlay;
    }
    return -1;
}

bool IsDragControl(int control) {
    SliderLayout unused{};
    return SliderLayoutFor(control, unused) || control == kCtlSvSquare || control == kCtlHue;
}

bool IsModifierVk(UINT vk) {
    switch (vk) {
    case VK_SHIFT:
    case VK_LSHIFT:
    case VK_RSHIFT:
    case VK_CONTROL:
    case VK_LCONTROL:
    case VK_RCONTROL:
    case VK_MENU:
    case VK_LMENU:
    case VK_RMENU:
    case VK_LWIN:
    case VK_RWIN:
        return true;
    default:
        return false;
    }
}

bool KeyDown(int vk) {
    return (GetAsyncKeyState(vk) & 0x8000) != 0;
}

// Keys that are safe as an unmodified *global* shortcut (they never type text).
bool IsStandaloneGlobalKey(UINT vk) {
    return (vk >= VK_F1 && vk <= VK_F24) || vk == VK_PAUSE || vk == VK_SCROLL || vk == VK_SNAPSHOT ||
           vk == VK_APPS || (vk >= VK_BROWSER_BACK && vk <= VK_LAUNCH_APP2);
}

std::wstring Trimmed(const std::wstring& text) {
    const auto first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) {
        return {};
    }
    const auto last = text.find_last_not_of(L" \t\r\n");
    return text.substr(first, last - first + 1);
}

int HexDigit(wchar_t c) {
    if (c >= L'0' && c <= L'9') {
        return c - L'0';
    }
    if (c >= L'a' && c <= L'f') {
        return c - L'a' + 10;
    }
    if (c >= L'A' && c <= L'F') {
        return c - L'A' + 10;
    }
    return -1;
}

// "#RRGGBB", "RRGGBB", "#RGB" or "RGB" (shorthand doubles each digit).
bool ParseHexColor(const std::wstring& raw, D2D1_COLOR_F& out) {
    std::wstring text = Trimmed(raw);
    if (!text.empty() && text.front() == L'#') {
        text.erase(text.begin());
    }
    if (text.size() == 3) {
        text = std::wstring{ text[0], text[0], text[1], text[1], text[2], text[2] };
    }
    if (text.size() != 6) {
        return false;
    }
    int bytes[3]{};
    for (size_t i = 0; i < 3; ++i) {
        const int hi = HexDigit(text[i * 2]);
        const int lo = HexDigit(text[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        bytes[i] = hi * 16 + lo;
    }
    out = D2D1_COLOR_F{ static_cast<float>(bytes[0]) / 255.0f, static_cast<float>(bytes[1]) / 255.0f,
                        static_cast<float>(bytes[2]) / 255.0f, 1.0f };
    return true;
}

// Lenient decimal parse: accepts "45", "45%", "1,35", "1.35x", "8.5 px".
bool ParseNumber(const std::wstring& raw, float& out) {
    std::wstring digits;
    bool seenSeparator = false;
    for (const wchar_t c : raw) {
        if (c >= L'0' && c <= L'9') {
            digits.push_back(c);
        } else if ((c == L'.' || c == L',') && !seenSeparator) {
            digits.push_back(L'.');
            seenSeparator = true;
        } else if (c == L' ' || c == L'%' || c == L'x' || c == L'X' || c == L'p' || c == L'P' || c == 0x00D7) {
            continue;
        } else {
            return false;
        }
    }
    if (digits.empty() || digits == L".") {
        return false;
    }
    wchar_t* end = nullptr;
    const double v = std::wcstod(digits.c_str(), &end);
    if (!end || *end != L'\0' || !std::isfinite(v)) {
        return false;
    }
    out = static_cast<float>(v);
    return true;
}

ConfigPanel* g_hookOwner = nullptr; // Low-level hooks carry no user data.
ConfigPanel* g_outsideDismissOwner = nullptr;

constexpr D2D1_COLOR_F WithAlpha(D2D1_COLOR_F c, float a) {
    c.a = a;
    return c;
}

constexpr D2D1_POINT_2F Pt(float x, float y) {
    return D2D1_POINT_2F{ x, y };
}

double NowSeconds() {
    static const double invFrequency = []() {
        LARGE_INTEGER freq{};
        QueryPerformanceFrequency(&freq);
        return freq.QuadPart > 0 ? 1.0 / static_cast<double>(freq.QuadPart) : 0.0;
    }();
    LARGE_INTEGER counter{};
    QueryPerformanceCounter(&counter);
    return static_cast<double>(counter.QuadPart) * invFrequency;
}

bool SameMonitor(const MonitorInfo& a, const MonitorInfo& b) {
    return a.handle == b.handle && a.dpiX == b.dpiX && a.dpiY == b.dpiY &&
           EqualRect(&a.bounds, &b.bounds) != FALSE;
}

bool RectContains(const D2D1_RECT_F& r, float x, float y) {
    return x >= r.left && x < r.right && y >= r.top && y < r.bottom;
}

D2D1_POINT_2F RectCenter(const D2D1_RECT_F& r) {
    return Pt((r.left + r.right) * 0.5f, (r.top + r.bottom) * 0.5f);
}

D2D1_RECT_F Inflate(const D2D1_RECT_F& r, float dx, float dy) {
    return D2D1::RectF(r.left - dx, r.top - dy, r.right + dx, r.bottom + dy);
}

// HSV <-> sRGB (all channels 0..1, hue wraps at 1).
D2D1_COLOR_F HsvToRgb(float h, float s, float v) {
    h -= std::floor(h);
    const float hh = h * 6.0f;
    const int sector = static_cast<int>(hh) % 6;
    const float f = hh - std::floor(hh);
    const float p = v * (1.0f - s);
    const float q = v * (1.0f - s * f);
    const float t = v * (1.0f - s * (1.0f - f));
    switch (sector) {
    case 0: return D2D1_COLOR_F{ v, t, p, 1.0f };
    case 1: return D2D1_COLOR_F{ q, v, p, 1.0f };
    case 2: return D2D1_COLOR_F{ p, v, t, 1.0f };
    case 3: return D2D1_COLOR_F{ p, q, v, 1.0f };
    case 4: return D2D1_COLOR_F{ t, p, v, 1.0f };
    default: return D2D1_COLOR_F{ v, p, q, 1.0f };
    }
}

void RgbToHsv(const D2D1_COLOR_F& c, float& h, float& s, float& v) {
    const float mx = std::max({ c.r, c.g, c.b });
    const float mn = std::min({ c.r, c.g, c.b });
    const float d = mx - mn;
    v = mx;
    s = mx > 0.0f ? d / mx : 0.0f;
    if (d <= 1e-6f) {
        h = 0.0f;
    } else if (mx == c.r) {
        h = std::fmod((c.g - c.b) / d, 6.0f) / 6.0f;
    } else if (mx == c.g) {
        h = ((c.b - c.r) / d + 2.0f) / 6.0f;
    } else {
        h = ((c.r - c.g) / d + 4.0f) / 6.0f;
    }
    if (h < 0.0f) {
        h += 1.0f;
    }
}

unsigned int ToByte(float v) {
    return static_cast<unsigned int>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
}

// Apple G2 continuous-curvature squircle; identical math to FloatingToolbox.
ComPtr<ID2D1PathGeometry> BuildSquircleGeometry(ID2D1Factory* factory, const D2D1_RECT_F& rect, float radius) {
    if (!factory) {
        return nullptr;
    }
    const float w = rect.right - rect.left;
    const float h = rect.bottom - rect.top;
    if (w <= 0.0f || h <= 0.0f) {
        return nullptr;
    }

    const float px = std::min(radius * 1.40f, w * 0.5f);
    const float py = std::min(radius * 1.40f, h * 0.5f);
    const float p = std::max(0.0f, std::min(px, py));

    ComPtr<ID2D1PathGeometry> path;
    if (FAILED(factory->CreatePathGeometry(&path))) {
        return nullptr;
    }
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(path->Open(&sink))) {
        return nullptr;
    }

    const float L = rect.left;
    const float T = rect.top;
    const float R = rect.right;
    const float B = rect.bottom;

    const auto addCorner = [&](D2D1_POINT_2F v, D2D1_POINT_2F u, D2D1_POINT_2F wDir) {
        const float m = 0.19f * p;
        const float c1 = 0.56f * p;
        const float c2 = 0.155f * p;
        const D2D1_POINT_2F mid = Pt(v.x + m * (u.x + wDir.x), v.y + m * (u.y + wDir.y));
        const D2D1_POINT_2F cp1 = Pt(v.x + c1 * u.x, v.y + c1 * u.y);
        const D2D1_POINT_2F cp2 = Pt(mid.x + c2 * (u.x - wDir.x), mid.y + c2 * (u.y - wDir.y));
        const D2D1_POINT_2F cp3 = Pt(mid.x + c2 * (wDir.x - u.x), mid.y + c2 * (wDir.y - u.y));
        const D2D1_POINT_2F cp4 = Pt(v.x + c1 * wDir.x, v.y + c1 * wDir.y);
        const D2D1_POINT_2F end = Pt(v.x + p * wDir.x, v.y + p * wDir.y);
        sink->AddBezier(D2D1::BezierSegment(cp1, cp2, mid));
        sink->AddBezier(D2D1::BezierSegment(cp3, cp4, end));
    };

    sink->BeginFigure(Pt(L + p, T), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(Pt(R - p, T));
    addCorner(Pt(R, T), Pt(-1.0f, 0.0f), Pt(0.0f, 1.0f));
    sink->AddLine(Pt(R, B - p));
    addCorner(Pt(R, B), Pt(0.0f, -1.0f), Pt(-1.0f, 0.0f));
    sink->AddLine(Pt(L + p, B));
    addCorner(Pt(L, B), Pt(1.0f, 0.0f), Pt(0.0f, -1.0f));
    sink->AddLine(Pt(L, T + p));
    addCorner(Pt(L, T), Pt(0.0f, 1.0f), Pt(1.0f, 0.0f));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);

    if (FAILED(sink->Close())) {
        return nullptr;
    }
    return path;
}

bool CreateTargetBitmap(ID2D1DeviceContext* context, UINT width, UINT height, ComPtr<ID2D1Bitmap1>& out) {
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    const HRESULT hr = context->CreateBitmap(D2D1::SizeU(width, height), nullptr, 0, &props, &out);
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: CreateBitmap (baked layer)", hr);
        out.Reset();
        return false;
    }
    return true;
}

} // namespace

// ============================================================================
// Lifetime
// ============================================================================

ConfigPanel::~ConfigPanel() {
    Shutdown();
}

bool ConfigPanel::Initialize(HINSTANCE hInstance, GraphicsDevice* graphics, ConfigPanelCallbacks callbacks) {
    static_assert(static_cast<size_t>(kCtlCount) == kControlCount, "ConfigPanel control table out of sync");
    static_assert(std::size(kTabLabels) == kTabCount, "ConfigPanel tab table out of sync");

    if (!graphics) {
        DebugLog(L"ConfigPanel: Initialize requires a non-null GraphicsDevice.");
        return false;
    }

    hInstance_ = hInstance;
    graphics_ = graphics;
    callbacks_ = std::move(callbacks);

    if (!dwriteFactory_) {
        const HRESULT hr = DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                               reinterpret_cast<IUnknown**>(dwriteFactory_.ReleaseAndGetAddressOf()));
        if (FAILED(hr)) {
            DebugLogHr(L"ConfigPanel: DWriteCreateFactory", hr);
            dwriteFactory_.Reset();
            return false;
        }
    }
    if (!tabularTypography_ && SUCCEEDED(dwriteFactory_->CreateTypography(&tabularTypography_))) {
        const DWRITE_FONT_FEATURE tabular{ DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1 };
        tabularTypography_->AddFontFeature(tabular);
    }

    if (graphics_->GetD2DFactory()) {
        EnsureFactoryResources();
    }
    return EnsureWindow();
}

void ConfigPanel::Shutdown() {
    // No callbacks during teardown: the owner may be mid-destruction.
    callbacks_ = ConfigPanelCallbacks{};
    HideImmediate();
    RemoveOutsideDismissHook();
    RemoveInputHooks(); // belt and braces: never leave a low-level hook behind
    captureNotified_ = false;

    if (hwnd_) {
        DestroyWindow(hwnd_); // WM_NCDESTROY clears hwnd_.
        hwnd_ = nullptr;
    }
    if (classRegistered_) {
        UnregisterClassW(kWindowClassName, hInstance_);
        classRegistered_ = false;
    }

    dashStroke_.Reset();
    roundStroke_.Reset();
    factory_.Reset();
    tabularTypography_.Reset();
    dwriteFactory_.Reset();
    graphics_ = nullptr;
    hInstance_ = nullptr;
}

bool ConfigPanel::EnsureWindow() {
    if (hwnd_ && IsWindow(hwnd_)) {
        return true;
    }
    hwnd_ = nullptr;

    if (!classRegistered_) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = 0;
        wc.lpfnWndProc = &ConfigPanel::WndProc;
        wc.hInstance = hInstance_;
        wc.hCursor = nullptr; // WM_SETCURSOR owns cursor selection via live hit-test
        wc.hbrBackground = nullptr;
        wc.lpszClassName = kWindowClassName;

        if (RegisterClassExW(&wc)) {
            classRegistered_ = true;
        } else if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
            DebugLogHr(L"ConfigPanel: RegisterClassExW", HRESULT_FROM_WIN32(GetLastError()));
            return false;
        }
    }

    const HWND hwnd = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOREDIRECTIONBITMAP,
        kWindowClassName, kWindowTitle, WS_POPUP,
        0, 0, 1, 1, nullptr, nullptr, hInstance_, this);
    if (!hwnd) {
        DebugLogHr(L"ConfigPanel: CreateWindowExW", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    hwnd_ = hwnd;
    CursorManager::DisableWindowsInkFeedback(hwnd_);

    // Before the window is ever shown: OBS never captures the panel.
    captureAffinity_.Apply(hwnd_, config_.showUiInCapture, L"ConfigPanel");
    return true;
}

// Factory-scoped stroke styles survive across activations; they are rebuilt
// when GraphicsDevice::RecoverFromDeviceLost() hands out a new factory.
bool ConfigPanel::EnsureFactoryResources() {
    ID2D1Factory1* factory = graphics_ ? graphics_->GetD2DFactory() : nullptr;
    if (!factory) {
        return false;
    }
    if (factory_.Get() == factory && roundStroke_ && dashStroke_) {
        return true;
    }

    roundStroke_.Reset();
    dashStroke_.Reset();
    factory_ = factory;

    ID2D1Factory* base = factory;
    HRESULT hr = base->CreateStrokeStyle(
        D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                    D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_SOLID, 0.0f),
        nullptr, 0, &roundStroke_);
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: CreateStrokeStyle (round)", hr);
        roundStroke_.Reset();
        return false;
    }
    // Same dash rhythm as StrokeEngine (3.0 dash / 2.2 gap, in stroke widths).
    constexpr float kDashes[] = { 3.0f, 2.2f };
    hr = base->CreateStrokeStyle(
        D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT, D2D1_CAP_STYLE_FLAT,
                                    D2D1_LINE_JOIN_ROUND, 10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f),
        kDashes, static_cast<UINT32>(std::size(kDashes)), &dashStroke_);
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: CreateStrokeStyle (dash)", hr);
        dashStroke_.Reset();
        return false;
    }
    return true;
}

bool ConfigPanel::CreateTextFormats() {
    titleFormat_.Reset();
    tabFormat_.Reset();
    labelFormat_.Reset();
    readoutFormat_.Reset();
    captionFormat_.Reset();
    miniFormat_.Reset();
    if (!dwriteFactory_) {
        return false;
    }

    // Prefer the Windows 11 variable UI face; fall back to classic Segoe UI.
    constexpr wchar_t kVariableFamily[] = L"Segoe UI Variable Text";
    constexpr wchar_t kClassicFamily[] = L"Segoe UI";
    bool variable = false;
    ComPtr<IDWriteFontCollection> fonts;
    if (SUCCEEDED(dwriteFactory_->GetSystemFontCollection(&fonts, FALSE)) && fonts) {
        UINT32 index = 0;
        BOOL exists = FALSE;
        variable = SUCCEEDED(fonts->FindFamilyName(kVariableFamily, &index, &exists)) && exists != FALSE;
    }

    const auto make = [&](float sizeDip, DWRITE_FONT_WEIGHT weight, ComPtr<IDWriteTextFormat>& out) {
        const float size = sizeDip * scale_;
        HRESULT hr = dwriteFactory_->CreateTextFormat(variable ? kVariableFamily : kClassicFamily, nullptr, weight,
                                                      DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size,
                                                      L"en-us", &out);
        bool useAxes = variable;
        if (FAILED(hr) && variable) {
            useAxes = false;
            hr = dwriteFactory_->CreateTextFormat(kClassicFamily, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                                  DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &out);
        }
        if (FAILED(hr)) {
            DebugLogHr(L"ConfigPanel: CreateTextFormat", hr);
            out.Reset();
            return false;
        }
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        // The variable face only ships Regular / Semibold / Bold named
        // instances; pin the weight axis so Medium (500) renders as Medium.
        if (useAxes) {
            ComPtr<IDWriteTextFormat3> format3;
            if (SUCCEEDED(out.As(&format3))) {
                const DWRITE_FONT_AXIS_VALUE axis{ DWRITE_FONT_AXIS_TAG_WEIGHT, static_cast<float>(weight) };
                format3->SetFontAxisValues(&axis, 1);
            }
        }
        return true;
    };

    return make(14.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, titleFormat_) &&
           make(12.0f, DWRITE_FONT_WEIGHT_MEDIUM, tabFormat_) &&
           make(12.0f, DWRITE_FONT_WEIGHT_REGULAR, labelFormat_) &&
           make(11.5f, DWRITE_FONT_WEIGHT_MEDIUM, readoutFormat_) &&
           make(11.0f, DWRITE_FONT_WEIGHT_REGULAR, captionFormat_) &&
           make(11.0f, DWRITE_FONT_WEIGHT_MEDIUM, miniFormat_);
}

// ============================================================================
// Show / Dismiss / Hide
// ============================================================================

bool ConfigPanel::Show(const MonitorInfo& monitor, const AppConfig& config, int activeColorIndex,
                       float anchorTopYDip, ID2D1Bitmap1* backdropBitmap, ConfigTab initialTab,
                       bool dismissOnOutsideClick) {
    if (!graphics_ || !graphics_->IsInitialized()) {
        DebugLog(L"ConfigPanel: Show without an initialized GraphicsDevice.");
        return false;
    }
    if (!monitor.IsValid()) {
        DebugLog(L"ConfigPanel: Show with an invalid monitor.");
        return false;
    }
    if (!EnsureWindow() || !EnsureFactoryResources()) {
        return false;
    }

    AppConfig sanitized = config;
    sanitized.Sanitize();
    const int slot = std::clamp(activeColorIndex, 0, static_cast<int>(kColorPaletteCount) - 1);
    const size_t tab = std::min(static_cast<size_t>(initialTab), kTabCount - 1);

    // A re-show replaces the edited config: abandon any half-typed value.
    CancelInputCapture();
    activeTab_ = tab;
    dismissOnOutsideClick_ = dismissOnOutsideClick;

    // Already up at the same spot: refresh in place, gliding back in if an
    // exit animation was in flight.
    if (visible_ && surface_ && SameMonitor(monitor, monitor_) && FloatNearlyEqual(anchorTopYDip, anchorTopYDip_)) {
        if (dismissing_) {
            KillTimer(hwnd_, kExitTimerId);
            dismissing_ = false;
            CursorManager::SetWindowClickThrough(hwnd_, false);
            if (!StartMotion(1.0f, 1.0f, true, true)) {
                HideImmediate();
                return false;
            }
        }
        if (dismissOnOutsideClick_) {
            InstallOutsideDismissHook();
        } else {
            RemoveOutsideDismissHook();
        }
        if (backdropBitmap) {
            BakeBackdrop(backdropBitmap);
        } else {
            backdropBitmap_.Reset();
        }
        config_ = sanitized;
        editSlot_ = slot;
        SyncHsvFromPalette(true);
        Render();
        return true;
    }

    HideImmediate();

    monitor_ = monitor;
    anchorTopYDip_ = anchorTopYDip;
    dismissOnOutsideClick_ = dismissOnOutsideClick;
    config_ = sanitized;
    editSlot_ = slot;
    SyncHsvFromPalette(true);
    hovered_ = -1;
    pressed_ = -1;
    drag_ = DragKind::None;
    presentCount_ = 0;
    ComputeLayout(monitor, anchorTopYDip);

    SetWindowPos(hwnd_, HWND_TOPMOST, monitor.bounds.left + windowX_, monitor.bounds.top + windowY_, windowWidth_,
                 windowHeight_, SWP_NOACTIVATE);

    if (!AllocateResources()) {
        ReleaseResources();
        graphics_->TrimMemory();
        return false;
    }
    if (backdropBitmap) {
        BakeBackdrop(backdropBitmap);
    }
    // One present, then the centered scale/fade entrance (starts at opacity 0).
    if (!Render(false) || !StartMotion(1.0f, 1.0f, true, false)) {
        ReleaseResources();
        graphics_->TrimMemory();
        return false;
    }

    visible_ = true;
    dismissing_ = false;
    CursorManager::SetWindowClickThrough(hwnd_, false);
    SetWindowPos(hwnd_, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (dismissOnOutsideClick_) {
        InstallOutsideDismissHook();
    }
    if (const auto cb = callbacks_.onCursorRefresh) {
        cb();
    }
    return true;
}

void ConfigPanel::Dismiss() {
    if (!visible_ || dismissing_) {
        return;
    }
    RemoveOutsideDismissHook();
    if (!hwnd_ || !surface_) {
        HideImmediate();
        return;
    }

    // Commit any active typed field cleanly before closing (e.g. user typed a
    // value and clicked straight onto the canvas to draw).
    if (editField_ >= 0) {
        EndEdit(true);
    }
    CancelInputCapture();
    const bool commitDrag = drag_ == DragKind::Control && config_ != dragStartConfig_;
    drag_ = DragKind::None;
    pressed_ = -1;
    hovered_ = -1;
    if (GetCapture() == hwnd_) {
        ReleaseCapture();
    }
    dismissing_ = true;
    CursorManager::SetWindowClickThrough(hwnd_, true);

    if (!StartMotion(kExitToScale, 0.0f, false, true)) {
        HideImmediate();
    } else {
        const UINT delayMs = static_cast<UINT>(std::ceil(motion_.duration * 1000.0)) + kExitTimerSlackMs;
        if (SetTimer(hwnd_, kExitTimerId, delayMs, nullptr) == 0) {
            HideImmediate();
        }
    }
    if (commitDrag) {
        NotifyConfig(true);
    }
    if (const auto cb = callbacks_.onCursorRefresh) {
        cb();
    }
}

void ConfigPanel::HideImmediate() {
    const bool wasVisible = visible_;
    RemoveOutsideDismissHook();
    CancelInputCapture();
    const bool commitDrag = drag_ == DragKind::Control && config_ != dragStartConfig_;
    drag_ = DragKind::None;
    pressed_ = -1;

    if (hwnd_) {
        KillTimer(hwnd_, kExitTimerId);
        if (GetCapture() == hwnd_) {
            ReleaseCapture();
        }
        ShowWindow(hwnd_, SW_HIDE);
        CursorManager::SetWindowClickThrough(hwnd_, false);
    }

    const bool hadResources = surface_ || dcompTarget_;
    ReleaseResources();
    if (hadResources && graphics_) {
        graphics_->TrimMemory();
    }

    visible_ = false;
    dismissing_ = false;
    trackingMouse_ = false;
    hovered_ = -1;
    motion_ = Motion{};

    if (commitDrag) {
        NotifyConfig(true);
    }
    if (wasVisible) {
        if (const auto cb = callbacks_.onCursorRefresh) {
            cb();
        }
    }
}

void ConfigPanel::FinishDismiss() {
    if (dismissing_) {
        HideImmediate();
    }
}

void ConfigPanel::UpdateConfig(const AppConfig& config, int activeColorIndex) {
    AppConfig sanitized = config;
    sanitized.Sanitize();
    const int slot = std::clamp(activeColorIndex, 0, static_cast<int>(kColorPaletteCount) - 1);
    if (sanitized == config_ && slot == editSlot_) {
        return; // typically the echo of our own onConfigChanged
    }
    const bool slotChanged = slot != editSlot_;
    config_ = sanitized;
    editSlot_ = slot;
    SyncHsvFromPalette(slotChanged);
    if (visible_ && surface_) {
        Render();
    }
}

void ConfigPanel::SelectTab(ConfigTab tab) {
    const size_t index = std::min(static_cast<size_t>(tab), kTabCount - 1);
    EndEdit(true);
    EndRecording();
    if (index == activeTab_) {
        return;
    }
    activeTab_ = index;
    hovered_ = -1;
    wheelTarget_ = -1;
    if (visible_ && surface_) {
        Render();
    }
    if (const auto cb = callbacks_.onCursorRefresh) {
        cb();
    }
}

bool ConfigPanel::IsVisible() const {
    return visible_;
}

bool ConfigPanel::IsCapturingInput() const {
    return editField_ >= 0 || recordingSlot_ >= 0;
}

bool ConfigPanel::ContainsScreenPoint(POINT screenPt) const {
    if (!visible_ || dismissing_ || !hwnd_) {
        return false;
    }
    POINT client = screenPt;
    if (!ScreenToClient(hwnd_, &client)) {
        return false;
    }
    return IsPointInPanel(client);
}

bool ConfigPanel::IsDismissing() const {
    return dismissing_;
}

HWND ConfigPanel::GetHwnd() const {
    return hwnd_;
}

uint64_t ConfigPanel::GetPresentCount() const {
    return presentCount_;
}

// ============================================================================
// Layout & resources
// ============================================================================

D2D1_RECT_F ConfigPanel::Px(float left, float top, float right, float bottom) const {
    const float s = scale_;
    return D2D1::RectF(panelRect_.left + std::round(left * s), panelRect_.top + std::round(top * s),
                       panelRect_.left + std::round(right * s), panelRect_.top + std::round(bottom * s));
}

D2D1_RECT_F ConfigPanel::ToggleSwitchRect(int control) const {
    DipRect row{};
    if (!ToggleRowFor(control, row)) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    const D2D1_RECT_F r = Px(row.l, row.t, row.r, row.b);
    const float w = std::round(34.0f * scale_);
    const float h = std::round(20.0f * scale_);
    const float top = std::round((r.top + r.bottom - h) * 0.5f);
    return D2D1::RectF(r.right - w, top, r.right, top + h);
}

D2D1_RECT_F ConfigPanel::SliderTrackRect(int control) const {
    SliderLayout layout{};
    if (!SliderLayoutFor(control, layout)) {
        return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
    return Px(layout.track.l, layout.track.t, layout.track.r, layout.track.b);
}

void ConfigPanel::ComputeLayout(const MonitorInfo& monitor, float anchorTopYDip) {
    const float s = std::max(0.5f, monitor.ScaleX());
    scale_ = s;
    shadowPadSide_ = std::round(kShadowPadSideDip * s);
    shadowPadTop_ = std::round(kShadowPadTopDip * s);
    shadowPadBottom_ = std::round(kShadowPadBottomDip * s);
    panelWidth_ = std::round(kPanelWidthDip * s);
    panelHeight_ = std::round(kPanelHeightDip * s);
    panelRect_ = D2D1::RectF(shadowPadSide_, shadowPadTop_, shadowPadSide_ + panelWidth_,
                             shadowPadTop_ + panelHeight_);

    swapWidth_ = static_cast<UINT>(panelWidth_ + 2.0f * shadowPadSide_);
    swapHeight_ = static_cast<UINT>(shadowPadTop_ + panelHeight_ + shadowPadBottom_);

    // Centered desktop window: no vertical slide overhang needed.
    windowWidth_ = static_cast<int>(swapWidth_);
    windowHeight_ = static_cast<int>(swapHeight_);
    visualRestY_ = 0.0f;
    visualHiddenY_ = 0.0f;

    float panelTop = 0.0f;
    if (anchorTopYDip > 0.0f) {
        panelTop = std::round(anchorTopYDip * s);
    } else {
        panelTop = std::round((static_cast<float>(monitor.Height()) - panelHeight_) * 0.5f);
    }
    panelTop = std::clamp(panelTop, 0.0f, std::max(0.0f, static_cast<float>(monitor.Height()) - panelHeight_));
    windowX_ = (monitor.Width() - windowWidth_) / 2;
    windowY_ = static_cast<int>(panelTop - shadowPadTop_);

    // Hit rectangles (swap-chain pixels).
    hitRects_.fill(D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f));
    const auto set = [this](int id, const DipRect& d) {
        hitRects_[static_cast<size_t>(id)] = Px(d.l, d.t, d.r, d.b);
    };
    set(kCtlClose, kCloseHitRect);
    set(kCtlHeader, kHeaderRect);
    for (size_t i = 0; i < kTabCount; ++i) {
        set(kCtlTab0 + static_cast<int>(i), SidebarTabRect(i));
    }
    const auto setSegments = [&](int first, int count, const DipRect& track) {
        const float w = (track.r - track.l) / static_cast<float>(count);
        for (int i = 0; i < count; ++i) {
            const float l = track.l + w * static_cast<float>(i);
            set(first + i, DipRect{ l, track.t, l + w, track.b });
        }
    };
    setSegments(kCtlSmoothSourceSeg0, 2, kSmoothSourceSegTrack);
    setSegments(kCtlPresetSeg0, 3, kPresetSegTrack);
    setSegments(kCtlScopeSeg0, 2, kScopeSegTrack);
    setSegments(kCtlEraserModeSeg0, 2, kEraserModeSegTrack);
    for (int id = 0; id < kCtlCount; ++id) {
        DipRect row{};
        SliderLayout slider{};
        if (ToggleRowFor(id, row)) {
            if (id == kCtlSmoothToggle) {
                // Keep the Mouse/Stylus segmented pill on the same row clickable
                // without accidentally toggling the switch.
                set(id, DipRect{ kColR - 44.0f, row.t - 2.0f, kColR, row.b + 2.0f });
            } else {
                set(id, row);
            }
        } else if (SliderLayoutFor(id, slider)) {
            set(id, DipRect{ slider.track.l, slider.track.t - 3.0f, slider.track.r, slider.track.b + 3.0f });
            set(ReadoutForSlider(id), slider.readout);
        }
    }
    for (int i = 0; i < static_cast<int>(kColorPaletteCount); ++i) {
        const float cx = kSwatchCenterX + (static_cast<float>(i) - 2.5f) * kSwatchPitchDip;
        set(kCtlSwatch0 + i, DipRect{ cx - kSwatchPitchDip * 0.5f, kSwatchCenterY - 18.0f,
                                      cx + kSwatchPitchDip * 0.5f, kSwatchCenterY + 18.0f });
    }
    set(kCtlSvSquare, DipRect{ kSvRect.l - 4.0f, kSvRect.t - 4.0f, kSvRect.r + 4.0f, kSvRect.b + 4.0f });
    set(kCtlHue, DipRect{ kHueRow.l, kHueRow.t - 2.0f, kHueRow.r, kHueRow.b + 2.0f });
    set(kCtlHexField, kHexRect);
    set(kCtlResetPalette, kResetPaletteRect);
    for (int i = 0; i < static_cast<int>(kHotkeySlotCount); ++i) {
        set(kCtlHotkeyBind0 + i, HotkeyPillRect(i));
        set(kCtlHotkeyClear0 + i, HotkeyClearRect(i));
    }
    set(kCtlResetHotkeys, kResetHotkeysRect);
    set(kCtlResetAll, kResetAllRect);
}

bool ConfigPanel::AllocateResources() {
    ID2D1DeviceContext* context = graphics_->GetD2DContext();
    IDCompositionDevice* dcomp = graphics_->GetDCompDevice();
    if (!context || !dcomp) {
        return false;
    }

    // 1. DirectComposition surface (avoids UI MPO/VRR side effects and Present(0, 0) stalls).
    HRESULT hr = dcomp->CreateSurface(swapWidth_, swapHeight_, DXGI_FORMAT_B8G8R8A8_UNORM,
                                      DXGI_ALPHA_MODE_PREMULTIPLIED, &surface_);
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: CreateSurface", hr);
        return false;
    }

    // 2. Offscreen D2D render target (must remain drawable so PresentBitmapToDCompSurface can blit it).
    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
    hr = context->CreateBitmap(D2D1::SizeU(swapWidth_, swapHeight_), nullptr, 0, &props, &backBitmap_);
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: CreateBitmap", hr);
        return false;
    }

    // 3. Brushes (through the base interface: ID2D1DeviceContext declares its
    //    own CreateGradientStopCollection overload set).
    ID2D1RenderTarget* renderTarget = context;
    hr = renderTarget->CreateSolidColorBrush(kWhite, &brush_);
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: CreateSolidColorBrush", hr);
        return false;
    }
    const auto makeStops = [&](const D2D1_GRADIENT_STOP* stops, UINT32 count,
                               ComPtr<ID2D1GradientStopCollection>& outStops) {
        const HRESULT ghr = renderTarget->CreateGradientStopCollection(stops, count, D2D1_GAMMA_2_2,
                                                                       D2D1_EXTEND_MODE_CLAMP, &outStops);
        if (FAILED(ghr)) {
            DebugLogHr(L"ConfigPanel: CreateGradientStopCollection", ghr);
            return false;
        }
        return true;
    };
    const auto makeLinear = [&](const D2D1_GRADIENT_STOP* stops, UINT32 count, D2D1_POINT_2F start,
                                D2D1_POINT_2F end, ComPtr<ID2D1GradientStopCollection>& outStops,
                                ComPtr<ID2D1LinearGradientBrush>& outBrush) {
        if (!makeStops(stops, count, outStops)) {
            return false;
        }
        const HRESULT ghr = renderTarget->CreateLinearGradientBrush(
            D2D1::LinearGradientBrushProperties(start, end), outStops.Get(), &outBrush);
        if (FAILED(ghr)) {
            DebugLogHr(L"ConfigPanel: CreateLinearGradientBrush", ghr);
            return false;
        }
        return true;
    };

    const D2D1_POINT_2F panelTop = Pt(0.0f, panelRect_.top);
    const D2D1_POINT_2F panelBottom = Pt(0.0f, panelRect_.bottom);
    const D2D1_GRADIENT_STOP glass[] = {
        { 0.00f, kGlassTop },
        { 1.00f, kGlassBottom },
    };
    // Standalone (tray) mode: rich dense macOS dark HUD.
    const D2D1_GRADIENT_STOP glassOpaque[] = {
        { 0.00f, WithAlpha(kGlassTop, kGlassOpaqueTopAlpha) },
        { 1.00f, WithAlpha(kGlassBottom, kGlassOpaqueBottomAlpha) },
    };
    const D2D1_GRADIENT_STOP sheen[] = {
        { 0.00f, { 1.0f, 1.0f, 1.0f, 0.022f } },
        { 0.24f, { 1.0f, 1.0f, 1.0f, 0.0f } },
        { 1.00f, { 1.0f, 1.0f, 1.0f, 0.0f } },
    };
    const D2D1_GRADIENT_STOP rim[] = {
        { 0.00f, { 1.0f, 1.0f, 1.0f, 0.10f } },
        { 0.12f, { 1.0f, 1.0f, 1.0f, 0.045f } },
        { 0.55f, { 1.0f, 1.0f, 1.0f, 0.030f } },
        { 1.00f, { 1.0f, 1.0f, 1.0f, 0.055f } },
    };
    const D2D1_GRADIENT_STOP chipRim[] = {
        { 0.00f, { 1.0f, 1.0f, 1.0f, 0.11f } },
        { 1.00f, { 1.0f, 1.0f, 1.0f, 0.02f } },
    };

    // Saturation / value square: hue base, white -> clear (saturation) and
    // clear -> black (value) overlays reproduce HSV exactly in sRGB space.
    const D2D1_RECT_F sv = Px(kSvRect.l, kSvRect.t, kSvRect.r, kSvRect.b);
    const D2D1_GRADIENT_STOP svWhite[] = {
        { 0.00f, { 1.0f, 1.0f, 1.0f, 1.0f } },
        { 1.00f, { 1.0f, 1.0f, 1.0f, 0.0f } },
    };
    const D2D1_GRADIENT_STOP svBlack[] = {
        { 0.00f, { 0.0f, 0.0f, 0.0f, 0.0f } },
        { 1.00f, { 0.0f, 0.0f, 0.0f, 1.0f } },
    };

    // Hue rainbow mapped onto the knob's travel, so the knob centre always
    // sits on its own pure hue.
    const D2D1_RECT_F hueRow = Px(kHueRow.l, kHueRow.t, kHueRow.r, kHueRow.b);
    const float hueKnob = std::round(kHueKnobDip * scale_);
    D2D1_GRADIENT_STOP hue[7]{};
    for (size_t i = 0; i < std::size(hue); ++i) {
        const float t = static_cast<float>(i) / 6.0f;
        hue[i] = { t, HsvToRgb(t, 1.0f, 1.0f) };
    }

    if (!makeLinear(glass, 2, panelTop, panelBottom, glassStops_, glassBrush_) ||
        !makeLinear(glassOpaque, 2, panelTop, panelBottom, glassOpaqueStops_, glassOpaqueBrush_) ||
        !makeLinear(sheen, 3, panelTop, panelBottom, sheenStops_, sheenBrush_) ||
        !makeLinear(rim, 4, panelTop, panelBottom, rimStops_, rimBrush_) ||
        !makeLinear(chipRim, 2, Pt(0.0f, 0.0f), Pt(0.0f, 1.0f), chipRimStops_, chipRimBrush_) ||
        !makeLinear(svWhite, 2, Pt(sv.left, 0.0f), Pt(sv.right, 0.0f), svWhiteStops_, svWhiteBrush_) ||
        !makeLinear(svBlack, 2, Pt(0.0f, sv.top), Pt(0.0f, sv.bottom), svBlackStops_, svBlackBrush_) ||
        !makeLinear(hue, 7, Pt(hueRow.left + hueKnob, 0.0f), Pt(hueRow.right - hueKnob, 0.0f), hueStops_,
                    hueBrush_)) {
        return false;
    }

    // Frost grain and the Overlay tab's glow preview: both optional.
    CreateGrainBrush(context);
    BakeGlowPreview(context);

    if (!CreateTextFormats()) {
        return false;
    }

    // Shell geometries: single glass clip, -0.75 px specular bevel, +0.25 px
    // dark hairline (the two 1 px strokes abut exactly).
    if (factory_) {
        const float outerR = kOuterRadiusDip * scale_;
        panelGeometry_ = BuildSquircleGeometry(factory_.Get(), panelRect_, outerR);
        panelInnerGeometry_ = BuildSquircleGeometry(factory_.Get(), Inflate(panelRect_, -0.75f, -0.75f),
                                                    std::max(1.0f, outerR - 0.75f));
        panelOuterGeometry_ =
            BuildSquircleGeometry(factory_.Get(), Inflate(panelRect_, 0.25f, 0.25f), outerR + 0.25f);
    }

    // Elevation shadow: optional, the keyline keeps the panel crisp without it.
    BakeShadow();

    // 4. Composition tree: target -> root -> content(swap chain, scale, opacity).
    hr = dcomp->CreateTargetForHwnd(hwnd_, TRUE, &dcompTarget_);
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: CreateTargetForHwnd", hr);
        return false;
    }
    hr = dcomp->CreateVisual(&rootVisual_);
    if (SUCCEEDED(hr)) {
        hr = dcomp->CreateVisual(&contentVisual_);
    }
    if (SUCCEEDED(hr)) {
        hr = dcomp->CreateScaleTransform(&scaleTransform_);
    }
    if (SUCCEEDED(hr)) {
        hr = dcomp->CreateEffectGroup(&effectGroup_);
    }
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: create composition objects", hr);
        return false;
    }

    const D2D1_POINT_2F pivot = RectCenter(panelRect_);
    hr = contentVisual_->SetContent(surface_.Get());
    if (SUCCEEDED(hr)) {
        hr = contentVisual_->SetOffsetX(0.0f);
    }
    if (SUCCEEDED(hr)) {
        hr = contentVisual_->SetOffsetY(0.0f);
    }
    if (SUCCEEDED(hr)) {
        hr = scaleTransform_->SetCenterX(pivot.x);
    }
    if (SUCCEEDED(hr)) {
        hr = scaleTransform_->SetCenterY(pivot.y);
    }
    if (SUCCEEDED(hr)) {
        hr = scaleTransform_->SetScaleX(kEnterFromScale);
    }
    if (SUCCEEDED(hr)) {
        hr = scaleTransform_->SetScaleY(kEnterFromScale);
    }
    if (SUCCEEDED(hr)) {
        hr = contentVisual_->SetTransform(scaleTransform_.Get());
    }
    if (SUCCEEDED(hr)) {
        hr = effectGroup_->SetOpacity(0.0f);
    }
    if (SUCCEEDED(hr)) {
        hr = contentVisual_->SetEffect(effectGroup_.Get());
    }
    if (SUCCEEDED(hr)) {
        hr = rootVisual_->AddVisual(contentVisual_.Get(), FALSE, nullptr);
    }
    if (SUCCEEDED(hr)) {
        hr = dcompTarget_->SetRoot(rootVisual_.Get());
    }
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: build composition tree", hr);
        return false;
    }
    return true;
}

void ConfigPanel::ReleaseResources() {
    if (graphics_ && graphics_->GetD2DContext()) {
        graphics_->GetD2DContext()->SetTarget(nullptr);
    }

    IDCompositionDevice* dcomp = graphics_ ? graphics_->GetDCompDevice() : nullptr;
    const bool hadComposition = dcompTarget_ || rootVisual_ || contentVisual_;
    if (contentVisual_) {
        contentVisual_->SetTransform(nullptr);
        contentVisual_->SetEffect(nullptr);
        contentVisual_->SetContent(nullptr);
    }
    if (rootVisual_) {
        rootVisual_->RemoveAllVisuals();
    }
    if (dcompTarget_) {
        dcompTarget_->SetRoot(nullptr);
    }
    if (hadComposition && dcomp) {
        dcomp->Commit();
    }

    dcompTarget_.Reset();
    effectGroup_.Reset();
    scaleTransform_.Reset();
    contentVisual_.Reset();
    rootVisual_.Reset();
    if (hadComposition && dcomp) {
        // Flush the target's destruction so the HWND can be re-targeted.
        dcomp->Commit();
    }

    backdropBitmap_.Reset();
    shadowBitmap_.Reset();
    panelOuterGeometry_.Reset();
    panelInnerGeometry_.Reset();
    panelGeometry_.Reset();
    grainBrush_.Reset();
    grainBitmap_.Reset();
    glowPreviewBitmap_.Reset();
    hueBrush_.Reset();
    hueStops_.Reset();
    svBlackBrush_.Reset();
    svBlackStops_.Reset();
    svWhiteBrush_.Reset();
    svWhiteStops_.Reset();
    chipRimBrush_.Reset();
    chipRimStops_.Reset();
    rimBrush_.Reset();
    rimStops_.Reset();
    sheenBrush_.Reset();
    sheenStops_.Reset();
    glassOpaqueBrush_.Reset();
    glassOpaqueStops_.Reset();
    glassBrush_.Reset();
    glassStops_.Reset();
    brush_.Reset();
    backBitmap_.Reset();
    surface_.Reset();

    miniFormat_.Reset();
    captionFormat_.Reset();
    readoutFormat_.Reset();
    labelFormat_.Reset();
    tabFormat_.Reset();
    titleFormat_.Reset();
}

// 64x64 deterministic triangular-noise frost tile (identical to the toolbox).
bool ConfigPanel::CreateGrainBrush(ID2D1DeviceContext* context) {
    grainBrush_.Reset();
    grainBitmap_.Reset();

    std::vector<uint32_t> pixels(static_cast<size_t>(kGrainTilePx) * kGrainTilePx);
    uint32_t seed = 0x9E3779B9u;
    const auto next = [&seed]() {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        return static_cast<float>(seed >> 8) * (1.0f / 16777216.0f);
    };
    const float alphaByte = std::round(kGrainAlpha * 255.0f);
    for (uint32_t& px : pixels) {
        const float n = next() + next() - 1.0f;
        const float grey = std::clamp(0.5f + n * kGrainLuminanceSpan, 0.0f, 1.0f);
        const auto c = static_cast<uint32_t>(std::min(alphaByte, std::round(grey * alphaByte)));
        const auto a = static_cast<uint32_t>(alphaByte);
        px = (a << 24) | (c << 16) | (c << 8) | c;
    }

    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    HRESULT hr = context->CreateBitmap(D2D1::SizeU(kGrainTilePx, kGrainTilePx), pixels.data(),
                                       kGrainTilePx * sizeof(uint32_t), &props, &grainBitmap_);
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: CreateBitmap (frost grain)", hr);
        grainBitmap_.Reset();
        return false;
    }
    hr = context->CreateBitmapBrush(grainBitmap_.Get(),
                                    D2D1::BitmapBrushProperties1(D2D1_EXTEND_MODE_WRAP, D2D1_EXTEND_MODE_WRAP,
                                                                 D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR),
                                    &grainBrush_);
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: CreateBitmapBrush (frost grain)", hr);
        grainBrush_.Reset();
        grainBitmap_.Reset();
        return false;
    }
    return true;
}

// Bakes the Overlay tab's live preview of the Gemini-style activation glow into
// a well-sized premultiplied bitmap: a blue -> cyan -> violet -> rose gradient
// rising softly from the bottom edge with a gently swelling crest, a bright
// glassy caustic horizon right on the edge, and a crisp staggered micro-dot
// texture riding the glow. Authored at 150% so the draw opacity maps
// bottomGlowIntensity 0..1.5 linearly. Once per Show(); released on hide.
bool ConfigPanel::BakeGlowPreview(ID2D1DeviceContext* context) {
    glowPreviewBitmap_.Reset();
    const D2D1_RECT_F well = Px(kGlowPreviewRect.l, kGlowPreviewRect.t, kGlowPreviewRect.r, kGlowPreviewRect.b);
    const long widthPx = std::lround(well.right - well.left);
    const long heightPx = std::lround(well.bottom - well.top);
    if (!context || widthPx <= 0 || heightPx <= 0) {
        return false;
    }
    const auto width = static_cast<UINT>(widthPx);
    const auto height = static_cast<UINT>(heightPx);
    const float s = scale_;
    const float w = static_cast<float>(width);
    const float h = static_cast<float>(height);

    const auto gradientAt = [](float t) {
        t = std::clamp(t, 0.0f, 1.0f);
        size_t i = 1;
        while (i + 1 < std::size(kGeminiGlowStops) && t > kGeminiGlowStops[i].t) {
            ++i;
        }
        const GlowStop& a = kGeminiGlowStops[i - 1];
        const GlowStop& b = kGeminiGlowStops[i];
        float f = (t - a.t) / std::max(1e-4f, b.t - a.t);
        f = f * f * (3.0f - 2.0f * f);
        return D2D1::ColorF(a.color.r + (b.color.r - a.color.r) * f, a.color.g + (b.color.g - a.color.g) * f,
                            a.color.b + (b.color.b - a.color.b) * f, 1.0f);
    };
    const auto toWhite = [](D2D1_COLOR_F c, float k) {
        return D2D1::ColorF(c.r + (1.0f - c.r) * k, c.g + (1.0f - c.g) * k, c.b + (1.0f - c.b) * k, 1.0f);
    };
    const auto toByte = [](float v) {
        return static_cast<uint32_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f));
    };

    constexpr float kTwoPi = 6.2831853f;
    constexpr float kPi = 3.14159265f;
    const float bodyHeight = kGlowPreviewBodyHeight * h;
    const float horizon = kGlowPreviewHorizonDip * s;
    const float colPitch = kGlowPreviewDotPitchDip * s;
    const float rowPitch = colPitch * 0.8660254f;

    std::vector<uint32_t> pixels(static_cast<size_t>(width) * height, 0u);
    for (UINT py = 0; py < height; ++py) {
        const float d = h - (static_cast<float>(py) + 0.5f); // distance above the bottom edge
        for (UINT px = 0; px < width; ++px) {
            const float x = static_cast<float>(px) + 0.5f;
            const float u = x / w;
            // Liquid crest: the body height swells gently along the horizon,
            // and the far ends stay a little quieter than the middle.
            const float crest = 1.0f + 0.16f * std::sin(kTwoPi * (u * 1.15f + 0.08f));
            const float ends = 0.70f + 0.30f * std::sin(kPi * u);
            const float k = d / (bodyHeight * crest);
            const float body = std::min(1.0f, (0.74f * std::exp(-1.8f * k * k) + 0.30f * std::exp(-3.5f * k)) * ends);
            const float hz = std::exp(-(d / horizon) * (d / horizon)) * ends;

            const D2D1_COLOR_F hue = gradientAt(u + 0.04f * std::sin(kTwoPi * (d / h) * 0.75f));
            const float core = kGlowPreviewCoreWhite * std::exp(-3.0f * k);
            const D2D1_COLOR_F glowColor = toWhite(hue, std::min(1.0f, core + kGlowPreviewHorizonWhite * hz));
            const float glowA = std::min(1.0f, kGlowPreviewBodyAlpha * body + kGlowPreviewHorizonAlpha * hz);

            // Staggered micro-dots anchored to the bottom edge; dots grow
            // slightly where the glow is brightest and vanish where it ends.
            float dotA = 0.0f;
            const float presence = std::clamp((body - 0.05f) / 0.45f, 0.0f, 1.0f);
            if (presence > 0.0f) {
                const auto row = static_cast<int>(std::floor(d / rowPitch));
                float minDist = colPitch;
                for (int r = row - 1; r <= row + 1; ++r) {
                    if (r < 0) {
                        continue;
                    }
                    const float cy = (static_cast<float>(r) + 0.5f) * rowPitch;
                    const float offset = (r & 1) ? colPitch * 0.5f : 0.0f;
                    const float col = std::round((x - offset) / colPitch);
                    const float cx = col * colPitch + offset;
                    minDist = std::min(minDist, std::hypot(x - cx, d - cy));
                }
                const float dotR = (0.50f + 0.40f * presence) * s;
                const float coverage = std::clamp(dotR + 0.5f - minDist, 0.0f, 1.0f);
                dotA = coverage * kGlowPreviewDotAlpha * presence * presence * (3.0f - 2.0f * presence);
            }
            const D2D1_COLOR_F dotColor = toWhite(hue, kGlowPreviewDotWhite);

            // Premultiplied "dots over glow".
            const float a = dotA + glowA * (1.0f - dotA);
            const float r = dotColor.r * dotA + glowColor.r * glowA * (1.0f - dotA);
            const float g = dotColor.g * dotA + glowColor.g * glowA * (1.0f - dotA);
            const float b = dotColor.b * dotA + glowColor.b * glowA * (1.0f - dotA);
            pixels[static_cast<size_t>(py) * width + px] =
                (toByte(a) << 24) | (toByte(r) << 16) | (toByte(g) << 8) | toByte(b);
        }
    }

    const D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_NONE, D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    const HRESULT hr = context->CreateBitmap(D2D1::SizeU(width, height), pixels.data(), width * sizeof(uint32_t),
                                             &props, &glowPreviewBitmap_);
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: CreateBitmap (glow preview)", hr);
        glowPreviewBitmap_.Reset();
        return false;
    }
    return true;
}

// Ambient + key + contact elevation shadow baked once per Show(), with the
// panel footprint punched out so the translucent glass never darkens.
bool ConfigPanel::BakeShadow() {
    shadowBitmap_.Reset();
    ID2D1DeviceContext* context = graphics_ ? graphics_->GetD2DContext() : nullptr;
    if (!context || !brush_ || swapWidth_ == 0 || swapHeight_ == 0) {
        return false;
    }

    ComPtr<ID2D1Bitmap1> silhouette;
    ComPtr<ID2D1Bitmap1> baked;
    if (!CreateTargetBitmap(context, swapWidth_, swapHeight_, silhouette) ||
        !CreateTargetBitmap(context, swapWidth_, swapHeight_, baked)) {
        return false;
    }

    const float s = scale_;
    const float outerR = kOuterRadiusDip * s;
    const D2D1_ROUNDED_RECT fallback = D2D1::RoundedRect(panelRect_, outerR, outerR);

    context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    context->SetTransform(D2D1::Matrix3x2F::Identity());

    context->SetTarget(silhouette.Get());
    context->BeginDraw();
    context->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 1.0f));
    if (panelGeometry_) {
        context->FillGeometry(panelGeometry_.Get(), brush_.Get());
    } else {
        context->FillRoundedRectangle(fallback, brush_.Get());
    }
    HRESULT hr = context->EndDraw();
    context->SetTarget(nullptr);
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: EndDraw (shadow silhouette)", hr);
        return false;
    }

    struct ShadowLayer {
        float sigmaDip;
        float dropDip;
        float alpha;
    };
    constexpr ShadowLayer kLayers[] = {
        { kAmbientShadowSigmaDip, kAmbientShadowDropDip, kAmbientShadowAlpha },
        { kKeyShadowSigmaDip, kKeyShadowDropDip, kKeyShadowAlpha },
        { kContactShadowSigmaDip, kContactShadowDropDip, kContactShadowAlpha },
    };
    std::array<ComPtr<ID2D1Effect>, std::size(kLayers)> shadows;
    for (size_t i = 0; i < shadows.size(); ++i) {
        hr = context->CreateEffect(CLSID_D2D1Shadow, &shadows[i]);
        if (SUCCEEDED(hr)) {
            shadows[i]->SetInput(0, silhouette.Get());
            hr = shadows[i]->SetValue(D2D1_SHADOW_PROP_BLUR_STANDARD_DEVIATION, kLayers[i].sigmaDip * s);
        }
        if (SUCCEEDED(hr)) {
            hr = shadows[i]->SetValue(D2D1_SHADOW_PROP_COLOR, D2D1::Vector4F(0.0f, 0.0f, 0.0f, kLayers[i].alpha));
        }
        if (SUCCEEDED(hr)) {
            hr = shadows[i]->SetValue(D2D1_SHADOW_PROP_OPTIMIZATION, D2D1_SHADOW_OPTIMIZATION_QUALITY);
        }
        if (FAILED(hr)) {
            DebugLogHr(L"ConfigPanel: create shadow effect", hr);
            return false;
        }
    }

    context->SetTarget(baked.Get());
    context->BeginDraw();
    context->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    for (size_t i = 0; i < shadows.size(); ++i) {
        const D2D1_POINT_2F offset = Pt(0.0f, kLayers[i].dropDip * s);
        context->DrawImage(shadows[i].Get(), &offset);
    }
    context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_COPY);
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    if (panelGeometry_) {
        context->FillGeometry(panelGeometry_.Get(), brush_.Get());
    } else {
        context->FillRoundedRectangle(fallback, brush_.Get());
    }
    context->SetPrimitiveBlend(D2D1_PRIMITIVE_BLEND_SOURCE_OVER);
    hr = context->EndDraw();
    context->SetTarget(nullptr);
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: EndDraw (shadow bake)", hr);
        return false;
    }

    shadowBitmap_ = std::move(baked);
    return true;
}

// One-shot frosted vibrancy sample of the frozen desktop directly behind the
// resting panel: Crop -> Border(CLAMP) -> GaussianBlur -> Saturation, stored
// in a panel-sized bitmap. Render() only blits it.
bool ConfigPanel::BakeBackdrop(ID2D1Bitmap1* source) {
    backdropBitmap_.Reset();
    ID2D1DeviceContext* context = graphics_ ? graphics_->GetD2DContext() : nullptr;
    if (!context || !source || panelWidth_ < 1.0f || panelHeight_ < 1.0f) {
        return false;
    }
    const D2D1_SIZE_U srcSize = source->GetPixelSize();
    if (srcSize.width == 0 || srcSize.height == 0) {
        return false;
    }

    // Resting panel in monitor-relative physical pixels.
    const float originX = static_cast<float>(windowX_) + panelRect_.left;
    const float originY = static_cast<float>(windowY_) + visualRestY_ + panelRect_.top;
    const UINT width = static_cast<UINT>(std::ceil(panelWidth_));
    const UINT height = static_cast<UINT>(std::ceil(panelHeight_));
    const float sigma = kBackdropBlurSigmaDip * scale_;
    const float pad = std::ceil(3.0f * sigma);

    const D2D1_RECT_F cropRect = D2D1::RectF(
        std::max(0.0f, originX - pad), std::max(0.0f, originY - pad),
        std::min(static_cast<float>(srcSize.width), originX + static_cast<float>(width) + pad),
        std::min(static_cast<float>(srcSize.height), originY + static_cast<float>(height) + pad));
    if (cropRect.right <= cropRect.left || cropRect.bottom <= cropRect.top) {
        return false;
    }

    ComPtr<ID2D1Effect> crop;
    ComPtr<ID2D1Effect> border;
    ComPtr<ID2D1Effect> blur;
    ComPtr<ID2D1Effect> saturation;
    HRESULT hr = context->CreateEffect(CLSID_D2D1Crop, &crop);
    if (SUCCEEDED(hr)) {
        crop->SetInput(0, source);
        hr = crop->SetValue(D2D1_CROP_PROP_RECT,
                            D2D1::Vector4F(cropRect.left, cropRect.top, cropRect.right, cropRect.bottom));
    }
    if (SUCCEEDED(hr)) {
        hr = context->CreateEffect(CLSID_D2D1Border, &border);
    }
    if (SUCCEEDED(hr)) {
        border->SetInputEffect(0, crop.Get());
        hr = border->SetValue(D2D1_BORDER_PROP_EDGE_MODE_X, D2D1_BORDER_EDGE_MODE_CLAMP);
    }
    if (SUCCEEDED(hr)) {
        hr = border->SetValue(D2D1_BORDER_PROP_EDGE_MODE_Y, D2D1_BORDER_EDGE_MODE_CLAMP);
    }
    if (SUCCEEDED(hr)) {
        hr = context->CreateEffect(CLSID_D2D1GaussianBlur, &blur);
    }
    if (SUCCEEDED(hr)) {
        blur->SetInputEffect(0, border.Get());
        hr = blur->SetValue(D2D1_GAUSSIANBLUR_PROP_STANDARD_DEVIATION, sigma);
    }
    if (SUCCEEDED(hr)) {
        hr = blur->SetValue(D2D1_GAUSSIANBLUR_PROP_BORDER_MODE, D2D1_BORDER_MODE_HARD);
    }
    if (SUCCEEDED(hr)) {
        hr = blur->SetValue(D2D1_GAUSSIANBLUR_PROP_OPTIMIZATION, D2D1_GAUSSIANBLUR_OPTIMIZATION_QUALITY);
    }
    if (SUCCEEDED(hr)) {
        hr = context->CreateEffect(CLSID_D2D1Saturation, &saturation);
    }
    if (SUCCEEDED(hr)) {
        saturation->SetInputEffect(0, blur.Get());
        hr = saturation->SetValue(D2D1_SATURATION_PROP_SATURATION, kBackdropSaturation);
    }
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: build backdrop effect graph", hr);
        return false;
    }

    ComPtr<ID2D1Bitmap1> baked;
    if (!CreateTargetBitmap(context, width, height, baked)) {
        return false;
    }

    context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    context->SetTransform(D2D1::Matrix3x2F::Identity());
    context->SetTarget(baked.Get());
    context->BeginDraw();
    context->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    const D2D1_POINT_2F origin = Pt(0.0f, 0.0f);
    const D2D1_RECT_F sample = D2D1::RectF(originX, originY, originX + static_cast<float>(width),
                                           originY + static_cast<float>(height));
    context->DrawImage(saturation.Get(), &origin, &sample, D2D1_INTERPOLATION_MODE_LINEAR,
                       D2D1_COMPOSITE_MODE_SOURCE_COPY);
    hr = context->EndDraw();
    context->SetTarget(nullptr);
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: EndDraw (backdrop bake)", hr);
        return false;
    }

    backdropBitmap_ = std::move(baked);
    return true;
}

// ============================================================================
// DirectComposition animation
// ============================================================================

void ConfigPanel::CurrentMotionValues(float& scale, float& opacity) const {
    if (motion_.duration <= 0.0) {
        scale = motion_.toScale;
        opacity = motion_.toOpacity;
        return;
    }
    const double u = std::clamp((NowSeconds() - motion_.startSec) / motion_.duration, 0.0, 1.0);
    const double inv = 1.0 - u;
    const double eased = motion_.easeOut ? (1.0 - inv * inv * inv) : (u * u * u);
    scale = motion_.fromScale + static_cast<float>(eased) * (motion_.toScale - motion_.fromScale);
    opacity = motion_.fromOpacity + static_cast<float>(eased) * (motion_.toOpacity - motion_.fromOpacity);
}

bool ConfigPanel::StartMotion(float toScale, float toOpacity, bool easeOut, bool fromCurrent) {
    IDCompositionDevice* dcomp = graphics_ ? graphics_->GetDCompDevice() : nullptr;
    if (!dcomp || !contentVisual_ || !scaleTransform_ || !effectGroup_) {
        return false;
    }

    float fromScale = kEnterFromScale;
    float fromOpacity = 0.0f;
    if (fromCurrent) {
        CurrentMotionValues(fromScale, fromOpacity);
    }

    const double fraction = std::clamp(static_cast<double>(std::fabs(toOpacity - fromOpacity)), 0.0, 1.0);
    const double duration = fromCurrent ? kAnimSeconds * std::max(fraction, 0.35) : kAnimSeconds;

    const auto apply = [&](float start, float end, auto&& setter) -> HRESULT {
        ComPtr<IDCompositionAnimation> anim;
        HRESULT ahr = dcomp->CreateAnimation(&anim);
        if (FAILED(ahr)) {
            return ahr;
        }
        const double d = duration;
        const double delta = static_cast<double>(end) - static_cast<double>(start);
        float c1 = 0.0f;
        float c2 = 0.0f;
        const float c3 = static_cast<float>(delta / (d * d * d));
        if (easeOut) {
            // easeOut(u) = 1 - (1 - u)^3 = 3u - 3u^2 + u^3, u = t / D.
            c1 = static_cast<float>(3.0 * delta / d);
            c2 = static_cast<float>(-3.0 * delta / (d * d));
        }
        // Ease-in for the exit: u^3 (c1 = c2 = 0).
        ahr = anim->AddCubic(0.0, start, c1, c2, c3);
        if (SUCCEEDED(ahr)) {
            ahr = anim->End(d, end);
        }
        if (SUCCEEDED(ahr)) {
            ahr = setter(anim.Get());
        }
        return ahr;
    };

    HRESULT hr = apply(fromScale, toScale, [&](IDCompositionAnimation* a) { return scaleTransform_->SetScaleX(a); });
    if (SUCCEEDED(hr)) {
        hr = apply(fromScale, toScale, [&](IDCompositionAnimation* a) { return scaleTransform_->SetScaleY(a); });
    }
    if (SUCCEEDED(hr)) {
        hr = apply(fromOpacity, toOpacity, [&](IDCompositionAnimation* a) { return effectGroup_->SetOpacity(a); });
    }
    if (SUCCEEDED(hr)) {
        hr = dcomp->Commit();
    }
    if (FAILED(hr)) {
        DebugLogHr(L"ConfigPanel: start composition animation", hr);
        return false;
    }

    motion_.startSec = NowSeconds();
    motion_.duration = duration;
    motion_.fromScale = fromScale;
    motion_.toScale = toScale;
    motion_.fromOpacity = fromOpacity;
    motion_.toOpacity = toOpacity;
    motion_.easeOut = easeOut;
    return true;
}

// ============================================================================
// Rendering
// ============================================================================

bool ConfigPanel::Render(bool commit) {
    if (!surface_ || !backBitmap_ || !brush_) {
        return false;
    }
    // Every show and every edit (including this panel's own toggle) renders.
    captureAffinity_.Apply(hwnd_, config_.showUiInCapture, L"ConfigPanel");

    ID2D1DeviceContext* context = graphics_->GetD2DContext();
    const D2D1_TEXT_ANTIALIAS_MODE previousTextMode = context->GetTextAntialiasMode();

    context->SetTarget(backBitmap_.Get());
    context->SetUnitMode(D2D1_UNIT_MODE_PIXELS);
    context->SetTransform(D2D1::Matrix3x2F::Identity());
    context->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    // Transparent premultiplied target: ClearType would fringe, use grayscale.
    context->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    context->BeginDraw();
    context->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    DrawScene(context);
    HRESULT hr = context->EndDraw();
    // The D2D context is shared: never leave it targeting our back buffer.
    context->SetTarget(nullptr);
    context->SetTextAntialiasMode(previousTextMode);
    if (FAILED(hr)) {
        DebugLogHr(IsDeviceLostHr(hr) ? L"ConfigPanel: EndDraw (device lost)" : L"ConfigPanel: EndDraw", hr);
        return false;
    }

    if (!graphics_->PresentBitmapToDCompSurface(surface_.Get(), backBitmap_.Get(), swapWidth_, swapHeight_,
                                                commit, L"ConfigPanel")) {
        return false;
    }
    ++presentCount_;
    return true;
}

void ConfigPanel::DrawScene(ID2D1DeviceContext* context) {
    DrawGlass(context);
    DrawSidebar(context);
    DrawHeader(context);
    switch (static_cast<int>(activeTab_)) {
    case kTabBrush: DrawBrushTab(context); break;
    case kTabShapes: DrawShapesTab(context); break;
    case kTabColors: DrawColorsTab(context); break;
    case kTabHotkeys: DrawHotkeysTab(context); break;
    default: DrawOverlayTab(context); break;
    }
    context->SetTransform(D2D1::Matrix3x2F::Identity());
}

void ConfigPanel::DrawGlass(ID2D1DeviceContext* context) {
    const float outerR = kOuterRadiusDip * scale_;
    const D2D1_ROUNDED_RECT fallback = D2D1::RoundedRect(panelRect_, outerR, outerR);

    if (shadowBitmap_) {
        const D2D1_RECT_F full =
            D2D1::RectF(0.0f, 0.0f, static_cast<float>(swapWidth_), static_cast<float>(swapHeight_));
        context->DrawBitmap(shadowBitmap_.Get(), &full, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR, nullptr,
                            nullptr);
    }

    // Backdrop, vibrancy tint, frost grain and sheen under one anti-aliased
    // squircle clip, so the outer edge is resolved exactly once.
    const bool frosted = static_cast<bool>(backdropBitmap_);
    ID2D1Brush* tint = frosted ? glassBrush_.Get() : glassOpaqueBrush_.Get();
    if (panelGeometry_) {
        context->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), panelGeometry_.Get(),
                                                  D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
                           nullptr);
        if (frosted) {
            const D2D1_SIZE_U size = backdropBitmap_->GetPixelSize();
            const D2D1_RECT_F dest =
                D2D1::RectF(panelRect_.left, panelRect_.top, panelRect_.left + static_cast<float>(size.width),
                            panelRect_.top + static_cast<float>(size.height));
            context->DrawBitmap(backdropBitmap_.Get(), &dest, 1.0f, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                                nullptr, nullptr);
        }
        if (tint) {
            context->FillRectangle(panelRect_, tint);
        }
        if (grainBrush_) {
            context->FillRectangle(panelRect_, grainBrush_.Get());
        }
        if (sheenBrush_) {
            context->FillRectangle(panelRect_, sheenBrush_.Get());
        }
        context->PopLayer();
    } else {
        if (tint) {
            context->FillRoundedRectangle(fallback, tint);
        }
        if (sheenBrush_) {
            context->FillRoundedRectangle(fallback, sheenBrush_.Get());
        }
    }

    // Crisp outer dark hairline + Liquid Glass specular bevel.
    brush_->SetColor(kKeyline);
    if (panelOuterGeometry_) {
        context->DrawGeometry(panelOuterGeometry_.Get(), brush_.Get(), 1.0f);
    } else {
        context->DrawRoundedRectangle(
            D2D1::RoundedRect(Inflate(panelRect_, 0.25f, 0.25f), outerR + 0.25f, outerR + 0.25f), brush_.Get(),
            1.0f);
    }
    if (rimBrush_) {
        if (panelInnerGeometry_) {
            context->DrawGeometry(panelInnerGeometry_.Get(), rimBrush_.Get(), 1.0f);
        } else {
            context->DrawRoundedRectangle(
                D2D1::RoundedRect(Inflate(panelRect_, -0.75f, -0.75f), outerR - 0.75f, outerR - 0.75f),
                rimBrush_.Get(), 1.0f);
        }
    }
}

void ConfigPanel::DrawSidebarIcon(ID2D1DeviceContext* context, size_t tab, D2D1_POINT_2F c,
                                  const D2D1_COLOR_F& color) {
    const float s = scale_;
    const float sw = 1.45f * s;
    brush_->SetColor(color);
    switch (static_cast<int>(tab)) {
    case kTabBrush: {
        // Angled artist paintbrush: tapered handle with rounded cap, ferrule
        // band, and curved teardrop bristle tip pointing down-left.
        const float bsw = 1.35f * s;
        if (factory_) {
            // Bristle tip (teardrop curve from ferrule to down-left tip).
            ComPtr<ID2D1PathGeometry> bristles;
            if (SUCCEEDED(factory_->CreatePathGeometry(&bristles))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(bristles->Open(&sink))) {
                    sink->BeginFigure(Pt(c.x - 1.2f * s, c.y - 0.6f * s), D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddBezier(D2D1::BezierSegment(Pt(c.x - 3.6f * s, c.y + 0.4f * s),
                                                        Pt(c.x - 3.6f * s, c.y + 3.6f * s),
                                                        Pt(c.x - 5.4f * s, c.y + 5.2f * s)));
                    sink->AddBezier(D2D1::BezierSegment(Pt(c.x - 1.8f * s, c.y + 5.4f * s),
                                                        Pt(c.x + 1.0f * s, c.y + 3.6f * s),
                                                        Pt(c.x + 0.6f * s, c.y + 1.2f * s)));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    if (SUCCEEDED(sink->Close())) {
                        brush_->SetColor(WithAlpha(color, color.a * 0.24f));
                        context->FillGeometry(bristles.Get(), brush_.Get());
                        brush_->SetColor(color);
                        context->DrawGeometry(bristles.Get(), brush_.Get(), bsw, roundStroke_.Get());
                    }
                }
            }
            // Diagonal handle from ferrule up-right with rounded end cap.
            ComPtr<ID2D1PathGeometry> handle;
            if (SUCCEEDED(factory_->CreatePathGeometry(&handle))) {
                ComPtr<ID2D1GeometrySink> sink;
                if (SUCCEEDED(handle->Open(&sink))) {
                    sink->BeginFigure(Pt(c.x - 1.2f * s, c.y - 0.6f * s), D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddLine(Pt(c.x + 3.5f * s, c.y - 5.3f * s));
                    sink->AddBezier(D2D1::BezierSegment(Pt(c.x + 4.4f * s, c.y - 6.0f * s),
                                                        Pt(c.x + 6.0f * s, c.y - 4.4f * s),
                                                        Pt(c.x + 5.3f * s, c.y - 3.5f * s)));
                    sink->AddLine(Pt(c.x + 0.6f * s, c.y + 1.2f * s));
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                    if (SUCCEEDED(sink->Close())) {
                        brush_->SetColor(color);
                        context->DrawGeometry(handle.Get(), brush_.Get(), bsw, roundStroke_.Get());
                    }
                }
            }
        }
        break;
    }
    case kTabShapes: {
        // Overlapping rounded square + circle.
        const D2D1_RECT_F sq = D2D1::RectF(c.x - 5.2f * s, c.y - 4.5f * s, c.x + 1.5f * s, c.y + 2.2f * s);
        context->DrawRoundedRectangle(D2D1::RoundedRect(sq, 1.8f * s, 1.8f * s), brush_.Get(), sw);
        context->DrawEllipse(D2D1::Ellipse(Pt(c.x + 2.5f * s, c.y + 2.2f * s), 3.3f * s, 3.3f * s),
                             brush_.Get(), sw);
        break;
    }
    case kTabColors: {
        // Three-dot palette triad.
        context->FillEllipse(D2D1::Ellipse(Pt(c.x, c.y - 3.4f * s), 2.1f * s, 2.1f * s), brush_.Get());
        context->FillEllipse(D2D1::Ellipse(Pt(c.x - 3.4f * s, c.y + 2.4f * s), 2.1f * s, 2.1f * s), brush_.Get());
        context->FillEllipse(D2D1::Ellipse(Pt(c.x + 3.4f * s, c.y + 2.4f * s), 2.1f * s, 2.1f * s), brush_.Get());
        break;
    }
    case kTabHotkeys: {
        // Minimal keycap icon.
        const D2D1_RECT_F cap = D2D1::RectF(c.x - 5.8f * s, c.y - 4.2f * s, c.x + 5.8f * s, c.y + 4.2f * s);
        context->DrawRoundedRectangle(D2D1::RoundedRect(cap, 2.2f * s, 2.2f * s), brush_.Get(), sw);
        context->DrawLine(Pt(c.x - 2.6f * s, c.y), Pt(c.x + 2.6f * s, c.y), brush_.Get(), sw, roundStroke_.Get());
        break;
    }
    default: {
        // Layered display / sparkle frame.
        const D2D1_RECT_F frame = D2D1::RectF(c.x - 5.8f * s, c.y - 4.4f * s, c.x + 5.8f * s, c.y + 2.6f * s);
        context->DrawRoundedRectangle(D2D1::RoundedRect(frame, 1.8f * s, 1.8f * s), brush_.Get(), sw);
        context->DrawLine(Pt(c.x - 2.5f * s, c.y + 5.0f * s), Pt(c.x + 2.5f * s, c.y + 5.0f * s),
                          brush_.Get(), sw, roundStroke_.Get());
        break;
    }
    }
}

void ConfigPanel::DrawSidebar(ID2D1DeviceContext* context) {
    const float s = scale_;
    const float sidebarRight = panelRect_.left + std::round(kSidebarWidthDip * s);

    // Recessed macOS sidebar glass wash clipped inside the outer squircle.
    if (panelGeometry_) {
        context->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), panelGeometry_.Get(),
                                                  D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
                           nullptr);
    }
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.16f));
    context->FillRectangle(D2D1::RectF(panelRect_.left, panelRect_.top, sidebarRight, panelRect_.bottom),
                           brush_.Get());
    if (panelGeometry_) {
        context->PopLayer();
    }

    // Crisp vertical divider between sidebar and content pane.
    brush_->SetColor(kSeparator);
    context->FillRectangle(D2D1::RectF(sidebarRight, panelRect_.top + 1.0f, sidebarRight + 1.0f, panelRect_.bottom - 1.0f),
                           brush_.Get());

    DrawLabel(context, L"Settings", titleFormat_.Get(),
              Px(kSidebarTitleRect.l, kSidebarTitleRect.t, kSidebarTitleRect.r, kSidebarTitleRect.b), kTitleColor,
              DWRITE_TEXT_ALIGNMENT_LEADING);

    const float itemRadius = 8.0f * s;
    const float drop = std::max(1.0f, std::round(s));
    for (size_t i = 0; i < kTabCount; ++i) {
        const int id = kCtlTab0 + static_cast<int>(i);
        const D2D1_RECT_F r = hitRects_[static_cast<size_t>(id)];
        const bool isActive = i == activeTab_;
        const bool hovered = hovered_ == id;
        const bool pressed = pressed_ == id && hovered;

        if (isActive) {
            brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.11f));
            FillSquircle(context, D2D1::RectF(r.left, r.top + drop, r.right, r.bottom + drop), itemRadius,
                         brush_.Get());
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.13f + (pressed ? 0.05f : (hovered ? 0.025f : 0.0f))));
            FillSquircle(context, r, itemRadius, brush_.Get());
            if (chipRimBrush_) {
                chipRimBrush_->SetStartPoint(Pt(0.0f, r.top));
                chipRimBrush_->SetEndPoint(Pt(0.0f, r.bottom));
                DrawSquircle(context, Inflate(r, -0.5f, -0.5f), itemRadius - 0.5f, chipRimBrush_.Get(), 1.0f);
            }
        } else if (hovered || pressed) {
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, pressed ? 0.085f : 0.05f));
            FillSquircle(context, r, itemRadius, brush_.Get());
        }

        const D2D1_COLOR_F iconColor = isActive ? kAccentText
                                                : D2D1::ColorF(1.0f, 1.0f, 1.0f, hovered ? 0.78f : 0.54f);
        const D2D1_COLOR_F textColor = isActive ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f)
                                                : D2D1::ColorF(1.0f, 1.0f, 1.0f, hovered ? 0.88f : 0.68f);

        const float cy = std::round((r.top + r.bottom) * 0.5f);
        const float iconCx = std::round(r.left + 16.0f * s);
        DrawSidebarIcon(context, i, Pt(iconCx, cy), iconColor);

        const D2D1_RECT_F textRect = D2D1::RectF(r.left + std::round(32.0f * s), r.top, r.right - 6.0f * s, r.bottom);
        DrawLabel(context, kTabLabels[i], tabFormat_.Get(), textRect, textColor, DWRITE_TEXT_ALIGNMENT_LEADING);
    }

    DrawLabel(context, L"Click outside to close", captionFormat_.Get(),
              Px(kSidebarFooterRect.l, kSidebarFooterRect.t, kSidebarFooterRect.r, kSidebarFooterRect.b),
              D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f), DWRITE_TEXT_ALIGNMENT_LEADING);
}

void ConfigPanel::DrawHeader(ID2D1DeviceContext* context) {
    const float s = scale_;
    const size_t tab = std::min(activeTab_, kTabCount - 1);
    DrawLabel(context, kTabTitles[tab], titleFormat_.Get(),
              Px(kTitleRect.l, kTitleRect.t, kTitleRect.r, kTitleRect.b), kTitleColor,
              DWRITE_TEXT_ALIGNMENT_LEADING);

    // Subtle hairline separating the content titlebar from the active page.
    const D2D1_RECT_F headerSep = Px(kSidebarWidthDip, kHeaderHeightDip, kPanelWidthDip, kHeaderHeightDip);
    brush_->SetColor(kSeparator);
    context->FillRectangle(D2D1::RectF(headerSep.left, headerSep.top, headerSep.right, headerSep.top + 1.0f),
                           brush_.Get());

    // macOS close button: quiet frosted disc at rest, System Red on hover.
    const D2D1_RECT_F closeRect = Px(kCloseRect.l, kCloseRect.t, kCloseRect.r, kCloseRect.b);
    const D2D1_POINT_2F c = RectCenter(closeRect);
    const float r = (closeRect.right - closeRect.left) * 0.5f;
    const bool hovered = hovered_ == kCtlClose;
    const bool pressed = pressed_ == kCtlClose && hovered;
    if (pressed) {
        brush_->SetColor(D2D1::ColorF(0.80f, 0.19f, 0.16f, 1.0f));
    } else if (hovered) {
        brush_->SetColor(kSystemRed);
    } else {
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.09f));
    }
    context->FillEllipse(D2D1::Ellipse(c, r, r), brush_.Get());
    if (!hovered) {
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f));
        context->DrawEllipse(D2D1::Ellipse(c, r - 0.5f, r - 0.5f), brush_.Get(), 1.0f);
    }
    const float k = 3.5f * s;
    brush_->SetColor(hovered ? D2D1::ColorF(0.30f, 0.02f, 0.0f, 0.85f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.66f));
    context->DrawLine(Pt(c.x - k, c.y - k), Pt(c.x + k, c.y + k), brush_.Get(), 1.5f * s, roundStroke_.Get());
    context->DrawLine(Pt(c.x - k, c.y + k), Pt(c.x + k, c.y - k), brush_.Get(), 1.5f * s, roundStroke_.Get());
}

void ConfigPanel::DrawBrushTab(ID2D1DeviceContext* context) {
    const bool stylusSmooth = smoothSource_ == 1;
    DrawToggle(context, kCtlSmoothToggle, L"Stroke Smoothing",
               stylusSmooth ? config_.stylusSmoothingEnabled : config_.smoothingEnabled);
    DrawSegmented(context,
                  Px(kSmoothSourceSegTrack.l, kSmoothSourceSegTrack.t, kSmoothSourceSegTrack.r,
                     kSmoothSourceSegTrack.b),
                  kMiniTrackRadiusDip, kSmoothSourceLabels, std::size(kSmoothSourceLabels),
                  smoothSource_, kCtlSmoothSourceSeg0, miniFormat_.Get());
    DrawSlider(context, kCtlSmoothStrength,
               stylusSmooth ? L"Stylus Smoothing Strength" : L"Mouse Smoothing Strength");
    DrawSlider(context, kCtlDrawingSensitivity, L"Drawing Sensitivity");

    // Sensitivity scope: only while a stroke is in progress, or always while frozen.
    DrawLabel(context, L"Apply Sensitivity", labelFormat_.Get(),
              Px(kScopeLabelRect.l, kScopeLabelRect.t, kScopeLabelRect.r, kScopeLabelRect.b), kLabelColor,
              DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawSegmented(context, Px(kScopeSegTrack.l, kScopeSegTrack.t, kScopeSegTrack.r, kScopeSegTrack.b),
                  kMiniTrackRadiusDip, kScopeLabels, std::size(kScopeLabels),
                  config_.sensitivityAlwaysWhileFrozen ? 1u : 0u, kCtlScopeSeg0, miniFormat_.Get());

    DrawSlider(context, kCtlHighlighterOpacity, L"Highlighter Opacity");

    // Eraser mode: partial pixel erase or remove entire touched trace.
    DrawLabel(context, L"Eraser Mode", labelFormat_.Get(),
              Px(kEraserModeLabelRect.l, kEraserModeLabelRect.t, kEraserModeLabelRect.r, kEraserModeLabelRect.b),
              kLabelColor, DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawSegmented(context,
                  Px(kEraserModeSegTrack.l, kEraserModeSegTrack.t, kEraserModeSegTrack.r, kEraserModeSegTrack.b),
                  kMiniTrackRadiusDip, kEraserModeLabels, std::size(kEraserModeLabels),
                  config_.eraserWholeStroke ? 1u : 0u, kCtlEraserModeSeg0, miniFormat_.Get());

    const D2D1_RECT_F sep = Px(kColL, kBrushSeparatorY, kColR, kBrushSeparatorY);
    brush_->SetColor(kSeparator);
    context->FillRectangle(D2D1::RectF(sep.left, sep.top, sep.right, sep.top + 1.0f), brush_.Get());

    DrawLabel(context, L"Preset Sizes", labelFormat_.Get(),
              Px(kPresetLabelRect.l, kPresetLabelRect.t, kPresetLabelRect.r, kPresetLabelRect.b), kLabelColor,
              DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawSegmented(context, Px(kPresetSegTrack.l, kPresetSegTrack.t, kPresetSegTrack.r, kPresetSegTrack.b),
                  kMiniTrackRadiusDip, kPresetLabels, std::size(kPresetLabels), presetTool_, kCtlPresetSeg0,
                  miniFormat_.Get());
    DrawSlider(context, kCtlPresetSmall, L"Small");
    DrawSlider(context, kCtlPresetMedium, L"Medium");
    DrawSlider(context, kCtlPresetLarge, L"Large");
}

void ConfigPanel::DrawShapesTab(ID2D1DeviceContext* context) {
    DrawToggle(context, kCtlFillToggle, L"Fill Shapes (Rect / Ellipse)", config_.shapeFilled);
    DrawSlider(context, kCtlFillOpacity, L"Fill Opacity");
    DrawToggle(context, kCtlDashedToggle, L"Dashed Stroke", config_.shapeDashed);
    DrawSlider(context, kCtlCornerRadius, L"Rectangle Corner Radius");
    DrawToggle(context, kCtlDoubleArrowToggle, L"Double-Headed Arrows", config_.arrowDoubleHeaded);
    DrawToggle(context, kCtlSnapToggle, L"Shape Snapping", config_.shapeSnapEnabled);
    DrawSlider(context, kCtlSnapRadius, L"Snap Radius");

    // Live vector preview strip.
    const float s = scale_;
    const D2D1_RECT_F well =
        Px(kShapePreviewRect.l, kShapePreviewRect.t, kShapePreviewRect.r, kShapePreviewRect.b);
    const float wellR = 10.0f * s;
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.20f));
    FillSquircle(context, well, wellR, brush_.Get());
    brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f));
    DrawSquircle(context, Inflate(well, -0.5f, -0.5f), wellR - 0.5f, brush_.Get(), 1.0f);

    const D2D1_COLOR_F ink = config_.palette[static_cast<size_t>(editSlot_)];
    const float strokeW = 2.0f * s;
    ID2D1StrokeStyle* style = config_.shapeDashed ? dashStroke_.Get() : roundStroke_.Get();
    const float cellW = (well.right - well.left) / 3.0f;
    const float cy = std::round((well.top + well.bottom) * 0.5f);
    const float hw = std::round(33.0f * s);
    const float hh = std::round(19.0f * s);

    // Rectangle (live corner radius).
    {
        const float cx = std::round(well.left + cellW * 0.5f);
        const D2D1_RECT_F rect = D2D1::RectF(cx - hw, cy - hh, cx + hw, cy + hh);
        const float radius = std::min(config_.rectCornerRadiusDip * s, hh);
        const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rect, radius, radius);
        if (config_.shapeFilled) {
            brush_->SetColor(WithAlpha(ink, config_.shapeFillAlpha));
            context->FillRoundedRectangle(rr, brush_.Get());
        }
        brush_->SetColor(ink);
        if (radius >= 0.5f) {
            context->DrawRoundedRectangle(rr, brush_.Get(), strokeW, style);
        } else {
            context->DrawRectangle(rect, brush_.Get(), strokeW, style);
        }
    }
    // Ellipse.
    {
        const float cx = std::round(well.left + cellW * 1.5f);
        const D2D1_ELLIPSE e = D2D1::Ellipse(Pt(cx, cy), hw, hh);
        if (config_.shapeFilled) {
            brush_->SetColor(WithAlpha(ink, config_.shapeFillAlpha));
            context->FillEllipse(e, brush_.Get());
        }
        brush_->SetColor(ink);
        context->DrawEllipse(e, brush_.Get(), strokeW, style);
    }
    // Arrow (single or double headed).
    {
        const float cx = std::round(well.left + cellW * 2.5f);
        const D2D1_POINT_2F a = Pt(cx - hw, cy + hh * 0.75f);
        const D2D1_POINT_2F b = Pt(cx + hw, cy - hh * 0.75f);
        const float dx = b.x - a.x;
        const float dy = b.y - a.y;
        const float len = std::sqrt(dx * dx + dy * dy);
        const D2D1_POINT_2F d = Pt(dx / len, dy / len);
        const D2D1_POINT_2F n = Pt(-d.y, d.x);
        const float headLen = std::round(10.0f * s);
        const float halfBase = headLen * 0.55f;
        const bool both = config_.arrowDoubleHeaded;

        const D2D1_POINT_2F lineStart = both ? Pt(a.x + d.x * headLen * 0.8f, a.y + d.y * headLen * 0.8f) : a;
        const D2D1_POINT_2F lineEnd = Pt(b.x - d.x * headLen * 0.8f, b.y - d.y * headLen * 0.8f);
        brush_->SetColor(ink);
        context->DrawLine(lineStart, lineEnd, brush_.Get(), strokeW, style);

        const auto head = [&](D2D1_POINT_2F tip, float dirSign) {
            const D2D1_POINT_2F base = Pt(tip.x - dirSign * d.x * headLen, tip.y - dirSign * d.y * headLen);
            ComPtr<ID2D1PathGeometry> path;
            ComPtr<ID2D1GeometrySink> sink;
            if (!factory_ || FAILED(factory_->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) {
                return;
            }
            sink->BeginFigure(tip, D2D1_FIGURE_BEGIN_FILLED);
            sink->AddLine(Pt(base.x + n.x * halfBase, base.y + n.y * halfBase));
            sink->AddLine(Pt(base.x - n.x * halfBase, base.y - n.y * halfBase));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            if (SUCCEEDED(sink->Close())) {
                context->FillGeometry(path.Get(), brush_.Get());
                context->DrawGeometry(path.Get(), brush_.Get(), 1.0f * s, roundStroke_.Get());
            }
        };
        head(b, 1.0f);
        if (both) {
            head(a, -1.0f);
        }
    }
}

void ConfigPanel::DrawColorsTab(ID2D1DeviceContext* context) {
    const float s = scale_;

    // Palette swatches with the macOS concentric selection ring.
    for (int i = 0; i < static_cast<int>(kColorPaletteCount); ++i) {
        const int id = kCtlSwatch0 + i;
        const D2D1_POINT_2F c =
            Pt(panelRect_.left + std::round((kSwatchCenterX + (static_cast<float>(i) - 2.5f) * kSwatchPitchDip) * s),
               panelRect_.top + std::round(kSwatchCenterY * s));
        const bool active = i == editSlot_;
        const bool hovered = hovered_ == id;
        const bool pressed = pressed_ == id && hovered;
        const float baseR = kSwatchDiameterDip * 0.5f * s;
        float r = baseR;
        if (pressed) {
            r *= 0.92f;
        } else if (hovered) {
            r += 0.75f * s;
        }
        if (active) {
            const float ringR = baseR + 3.5f * s;
            brush_->SetColor(kWhite);
            context->DrawEllipse(D2D1::Ellipse(c, ringR, ringR), brush_.Get(), 2.0f * s);
        }
        brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.28f));
        context->DrawEllipse(D2D1::Ellipse(c, r + 0.5f, r + 0.5f), brush_.Get(), 1.0f);
        brush_->SetColor(config_.palette[static_cast<size_t>(i)]);
        context->FillEllipse(D2D1::Ellipse(c, r, r), brush_.Get());
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, hovered ? 0.32f : 0.20f));
        context->DrawEllipse(D2D1::Ellipse(c, r - 0.5f, r - 0.5f), brush_.Get(), 1.0f);
    }

    const D2D1_COLOR_F current = config_.palette[static_cast<size_t>(editSlot_)];

    // Saturation / value square.
    const D2D1_RECT_F sv = Px(kSvRect.l, kSvRect.t, kSvRect.r, kSvRect.b);
    const float svR = kSvRadiusDip * s;
    const ComPtr<ID2D1PathGeometry> svGeometry = BuildSquircleGeometry(factory_.Get(), sv, svR);
    if (svGeometry) {
        context->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), svGeometry.Get(),
                                                  D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
                           nullptr);
    }
    brush_->SetColor(HsvToRgb(hue_, 1.0f, 1.0f));
    context->FillRectangle(sv, brush_.Get());
    if (svWhiteBrush_) {
        context->FillRectangle(sv, svWhiteBrush_.Get());
    }
    if (svBlackBrush_) {
        context->FillRectangle(sv, svBlackBrush_.Get());
    }
    if (svGeometry) {
        context->PopLayer();
    }
    brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f));
    DrawSquircle(context, Inflate(sv, -0.5f, -0.5f), svR - 0.5f, brush_.Get(), 1.0f);

    // Loupe reticle: dark outline, white ring, live colour core.
    {
        const D2D1_POINT_2F p = Pt(sv.left + sat_ * (sv.right - sv.left), sv.top + (1.0f - val_) * (sv.bottom - sv.top));
        const bool dragging = pressed_ == kCtlSvSquare;
        const float r = 7.0f * s * (dragging ? 1.18f : 1.0f);
        const float ring = 2.5f * s;
        brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.38f));
        context->DrawEllipse(D2D1::Ellipse(p, r + ring * 0.5f + 0.5f, r + ring * 0.5f + 0.5f), brush_.Get(), 1.0f);
        brush_->SetColor(current);
        context->FillEllipse(D2D1::Ellipse(p, r - ring * 0.5f, r - ring * 0.5f), brush_.Get());
        brush_->SetColor(kWhite);
        context->DrawEllipse(D2D1::Ellipse(p, r, r), brush_.Get(), ring);
        brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f));
        context->DrawEllipse(D2D1::Ellipse(p, r - ring * 0.5f - 0.5f, r - ring * 0.5f - 0.5f), brush_.Get(), 1.0f);
    }

    // Hue rainbow pill + knob showing the pure hue.
    {
        const D2D1_RECT_F row = Px(kHueRow.l, kHueRow.t, kHueRow.r, kHueRow.b);
        const float knobR = std::round(kHueKnobDip * s);
        const float cy = std::round((row.top + row.bottom) * 0.5f);
        const float barH = std::round(kHueBarDip * s);
        const D2D1_RECT_F bar = D2D1::RectF(row.left, cy - barH * 0.5f, row.right, cy + barH * 0.5f);
        const D2D1_ROUNDED_RECT pill = D2D1::RoundedRect(bar, barH * 0.5f, barH * 0.5f);
        if (hueBrush_) {
            context->FillRoundedRectangle(pill, hueBrush_.Get());
        }
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.18f));
        context->DrawRoundedRectangle(D2D1::RoundedRect(Inflate(bar, -0.5f, -0.5f), barH * 0.5f - 0.5f,
                                                        barH * 0.5f - 0.5f),
                                      brush_.Get(), 1.0f);
        const float kx = row.left + knobR + hue_ * (row.right - row.left - 2.0f * knobR);
        const bool active = hovered_ == kCtlHue || pressed_ == kCtlHue;
        const float r = knobR + (active ? 0.5f * s : 0.0f);
        DrawKnob(context, Pt(kx, cy), r, kWhite, pressed_ == kCtlHue);
        brush_->SetColor(HsvToRgb(hue_, 1.0f, 1.0f));
        context->FillEllipse(D2D1::Ellipse(Pt(kx, cy), r - 2.75f * s, r - 2.75f * s), brush_.Get());
    }

    // Bottom bar: live swatch + hex readout, Reset Palette pill.
    {
        const D2D1_RECT_F preview =
            Px(kColorPreviewRect.l, kColorPreviewRect.t, kColorPreviewRect.r, kColorPreviewRect.b);
        const float pr = 7.0f * s;
        brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.30f));
        DrawSquircle(context, Inflate(preview, 0.5f, 0.5f), pr + 0.5f, brush_.Get(), 1.0f);
        brush_->SetColor(current);
        FillSquircle(context, preview, pr, brush_.Get());
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.24f));
        DrawSquircle(context, Inflate(preview, -0.5f, -0.5f), pr - 0.5f, brush_.Get(), 1.0f);

        wchar_t hex[16]{};
        swprintf_s(hex, L"#%02X%02X%02X", ToByte(current.r), ToByte(current.g), ToByte(current.b));
        DrawReadoutField(context, kCtlHexField, hex, true);
        DrawPillButton(context, kCtlResetPalette, L"Reset Palette");
    }
}

void ConfigPanel::DrawHotkeysTab(ID2D1DeviceContext* context) {
    // Column headers for Primary & Secondary binds.
    DrawLabel(context, L"Action", captionFormat_.Get(),
              Px(kHotkeyColAction.l, kHotkeyColAction.t, kHotkeyColAction.r, kHotkeyColAction.b), kCaptionColor,
              DWRITE_TEXT_ALIGNMENT_LEADING);
    DrawLabel(context, L"Primary", captionFormat_.Get(),
              Px(kHotkeyColPrimary.l, kHotkeyColPrimary.t, kHotkeyColPrimary.r, kHotkeyColPrimary.b), kCaptionColor,
              DWRITE_TEXT_ALIGNMENT_CENTER);
    DrawLabel(context, L"Secondary", captionFormat_.Get(),
              Px(kHotkeyColSecondary.l, kHotkeyColSecondary.t, kHotkeyColSecondary.r, kHotkeyColSecondary.b),
              kCaptionColor, DWRITE_TEXT_ALIGNMENT_CENTER);

    for (int action = 0; action < static_cast<int>(kHotkeyActionCount); ++action) {
        const DipRect row = HotkeyRowRect(action);
        DrawLabel(context, kHotkeyNames[action], labelFormat_.Get(),
                  Px(row.l, row.t, kHotkeyPrimaryL - 6.0f, row.t + 17.0f), kLabelColor,
                  DWRITE_TEXT_ALIGNMENT_LEADING);
        DrawLabel(context, kHotkeyScopes[action], captionFormat_.Get(),
                  Px(row.l, row.t + 17.0f, kHotkeyPrimaryL - 6.0f, row.b), kCaptionColor,
                  DWRITE_TEXT_ALIGNMENT_LEADING);
        const int primarySlot = action * 2;
        const int secondarySlot = action * 2 + 1;
        DrawBindingPill(context, primarySlot);
        DrawClearButton(context, primarySlot);
        DrawBindingPill(context, secondarySlot);
        DrawClearButton(context, secondarySlot);
        if (action + 1 < static_cast<int>(kHotkeyActionCount)) {
            const float y = row.b + (kHotkeyRowPitch - (row.b - row.t)) * 0.5f;
            const D2D1_RECT_F sep = Px(kColL, y, kColR, y);
            brush_->SetColor(WithAlpha(kSeparator, 0.06f));
            context->FillRectangle(D2D1::RectF(sep.left, sep.top, sep.right, sep.top + 1.0f), brush_.Get());
        }
    }

    DrawLabel(context,
              L"Click any Primary or Secondary slot, then press a key combo or mouse button "
              L"(Right / Middle / Mouse 4 / 5). Esc cancels, Backspace clears.",
              captionFormat_.Get(),
              Px(kHotkeyCaptionRect.l, kHotkeyCaptionRect.t, kHotkeyCaptionRect.r, kHotkeyCaptionRect.b),
              kCaptionColor, DWRITE_TEXT_ALIGNMENT_LEADING, false, true);

    DrawPillButton(context, kCtlResetHotkeys, L"Reset Hotkeys");
}

void ConfigPanel::DrawOverlayTab(ID2D1DeviceContext* context) {
    const float s = scale_;
    DrawToggle(context, kCtlGlowToggle, L"Activation Glow", config_.showBottomGlow);
    DrawSlider(context, kCtlGlowIntensity, L"Glow Intensity");
    DrawLabel(context,
              L"A Gemini-style glassy gradient with a dot texture pulses briefly along the bottom edge "
              L"when you freeze the screen, then fades away.",
              captionFormat_.Get(), Px(kGlowCaptionRect.l, kGlowCaptionRect.t, kGlowCaptionRect.r, kGlowCaptionRect.b),
              kCaptionColor, DWRITE_TEXT_ALIGNMENT_LEADING, false, true);
    DrawToggle(context, kCtlRememberCanvasToggle, L"Remember Canvas on Close", config_.rememberCanvasState);
    DrawToggle(context, kCtlPenPressureToggle, L"Windows Ink Pen Pressure", config_.penPressureEnabled);
    DrawToggle(context, kCtlShowUiCaptureToggle, L"Show UI in Screen Capture", config_.showUiInCapture);

    // Live Gemini glow preview well (baked at 150%; opacity tracks intensity).
    const D2D1_RECT_F well = Px(kGlowPreviewRect.l, kGlowPreviewRect.t, kGlowPreviewRect.r, kGlowPreviewRect.b);
    const float wellR = 10.0f * s;
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f));
    FillSquircle(context, well, wellR, brush_.Get());
    if (config_.showBottomGlow && config_.bottomGlowIntensity > 0.0f && glowPreviewBitmap_) {
        const ComPtr<ID2D1PathGeometry> clip = BuildSquircleGeometry(factory_.Get(), well, wellR);
        if (clip) {
            context->PushLayer(D2D1::LayerParameters1(D2D1::InfiniteRect(), clip.Get(),
                                                      D2D1_ANTIALIAS_MODE_PER_PRIMITIVE),
                               nullptr);
        }
        const float opacity = std::clamp(config_.bottomGlowIntensity / 1.5f, 0.0f, 1.0f);
        const D2D1_SIZE_U size = glowPreviewBitmap_->GetPixelSize();
        const D2D1_RECT_F dest = D2D1::RectF(well.left, well.top, well.left + static_cast<float>(size.width),
                                             well.top + static_cast<float>(size.height));
        context->DrawBitmap(glowPreviewBitmap_.Get(), &dest, opacity, D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR,
                            nullptr, nullptr);
        if (clip) {
            context->PopLayer();
        }
    }
    brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f));
    DrawSquircle(context, Inflate(well, -0.5f, -0.5f), wellR - 0.5f, brush_.Get(), 1.0f);
    DrawLabel(context, L"Preview", captionFormat_.Get(),
              D2D1::RectF(well.left + std::round(10.0f * s), well.top + std::round(6.0f * s), well.right,
                          well.top + std::round(22.0f * s)),
              D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.34f), DWRITE_TEXT_ALIGNMENT_LEADING);

    DrawPillButton(context, kCtlResetAll, L"Reset All Defaults");
}

// --- Primitive helpers ----------------------------------------------------------

void ConfigPanel::DrawLabel(ID2D1DeviceContext* context, const wchar_t* text, IDWriteTextFormat* format,
                            const D2D1_RECT_F& rect, const D2D1_COLOR_F& color, DWRITE_TEXT_ALIGNMENT align,
                            bool tabular, bool wrap) {
    if (!brush_) {
        return;
    }
    const ComPtr<IDWriteTextLayout> layout =
        MakeTextLayout(text, format, rect.right - rect.left, rect.bottom - rect.top, align, tabular, wrap);
    if (!layout) {
        return;
    }
    brush_->SetColor(color);
    context->DrawTextLayout(Pt(rect.left, rect.top), layout.Get(), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
}

ComPtr<IDWriteTextLayout> ConfigPanel::MakeTextLayout(const wchar_t* text, IDWriteTextFormat* format, float width,
                                                      float height, DWRITE_TEXT_ALIGNMENT align, bool tabular,
                                                      bool wrap) const {
    if (!dwriteFactory_ || !format || !text) {
        return nullptr;
    }
    const auto length = static_cast<UINT32>(std::wcslen(text));
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwriteFactory_->CreateTextLayout(text, length, format, std::max(1.0f, width), std::max(1.0f, height),
                                                &layout))) {
        return nullptr;
    }
    layout->SetTextAlignment(align);
    layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    layout->SetWordWrapping(wrap ? DWRITE_WORD_WRAPPING_WRAP : DWRITE_WORD_WRAPPING_NO_WRAP);
    if (tabular && tabularTypography_) {
        layout->SetTypography(tabularTypography_.Get(), DWRITE_TEXT_RANGE{ 0, length });
    }
    return layout;
}

void ConfigPanel::FillSquircle(ID2D1DeviceContext* context, const D2D1_RECT_F& rect, float radius,
                               ID2D1Brush* brush) {
    const ComPtr<ID2D1PathGeometry> geometry = BuildSquircleGeometry(factory_.Get(), rect, radius);
    if (geometry) {
        context->FillGeometry(geometry.Get(), brush);
    } else {
        context->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush);
    }
}

void ConfigPanel::DrawSquircle(ID2D1DeviceContext* context, const D2D1_RECT_F& rect, float radius,
                               ID2D1Brush* brush, float strokeWidth) {
    const ComPtr<ID2D1PathGeometry> geometry = BuildSquircleGeometry(factory_.Get(), rect, std::max(0.5f, radius));
    if (geometry) {
        context->DrawGeometry(geometry.Get(), brush, strokeWidth);
    } else {
        context->DrawRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush, strokeWidth);
    }
}

// macOS segmented control: recessed frosted track, elevated white-glass
// active segment with a top-lit specular rim, hairline dividers between
// unselected neighbours.
void ConfigPanel::DrawSegmented(ID2D1DeviceContext* context, const D2D1_RECT_F& track, float radiusDip,
                                const wchar_t* const* labels, size_t count, size_t active, int firstControl,
                                IDWriteTextFormat* format) {
    if (count == 0) {
        return;
    }
    const float s = scale_;
    const float radius = radiusDip * s;
    brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.07f));
    FillSquircle(context, track, radius, brush_.Get());
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.10f));
    DrawSquircle(context, Inflate(track, -0.5f, -0.5f), radius - 0.5f, brush_.Get(), 1.0f);

    const float inset = std::max(1.0f, std::round(2.0f * s));
    const float inner = track.right - track.left - 2.0f * inset;
    const float segRadius = std::max(1.0f, radius - inset);
    const float drop = std::max(1.0f, std::round(s));
    for (size_t i = 0; i < count; ++i) {
        const float x0 = std::round(track.left + inset + inner * static_cast<float>(i) / static_cast<float>(count));
        const float x1 =
            std::round(track.left + inset + inner * static_cast<float>(i + 1) / static_cast<float>(count));
        const D2D1_RECT_F seg = D2D1::RectF(x0, track.top + inset, x1, track.bottom - inset);
        const int id = firstControl + static_cast<int>(i);
        const bool isActive = i == active;
        const bool hovered = hovered_ == id;
        const bool pressed = pressed_ == id && hovered;

        if (i > 0 && !isActive && i - 1 != active) {
            const float h = (seg.bottom - seg.top) * 0.5f;
            const float cy = (seg.top + seg.bottom) * 0.5f;
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.08f));
            context->FillRectangle(D2D1::RectF(x0 - 0.5f, std::round(cy - h * 0.5f), x0 + 0.5f, std::round(cy + h * 0.5f)),
                                   brush_.Get());
        }

        if (isActive) {
            brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.10f));
            FillSquircle(context, D2D1::RectF(seg.left, seg.top + drop, seg.right, seg.bottom + drop), segRadius,
                         brush_.Get());
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f + (pressed ? 0.06f : (hovered ? 0.03f : 0.0f))));
            FillSquircle(context, seg, segRadius, brush_.Get());
            if (chipRimBrush_) {
                chipRimBrush_->SetStartPoint(Pt(0.0f, seg.top));
                chipRimBrush_->SetEndPoint(Pt(0.0f, seg.bottom));
                DrawSquircle(context, Inflate(seg, -0.5f, -0.5f), segRadius - 0.5f, chipRimBrush_.Get(), 1.0f);
            }
        } else if (hovered || pressed) {
            brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, pressed ? 0.09f : 0.05f));
            FillSquircle(context, seg, segRadius, brush_.Get());
        }

        const D2D1_COLOR_F textColor = isActive ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f)
                                                : D2D1::ColorF(1.0f, 1.0f, 1.0f, hovered ? 0.86f : 0.64f);
        DrawLabel(context, labels[i], format, seg, textColor, DWRITE_TEXT_ALIGNMENT_CENTER);
    }
}

// macOS pill switch: System Blue when on, frosted white when off, crisp white
// thumb with a soft drop shadow.
void ConfigPanel::DrawToggle(ID2D1DeviceContext* context, int control, const wchar_t* label, bool on) {
    DipRect row{};
    if (!ToggleRowFor(control, row)) {
        return;
    }
    const float s = scale_;
    DrawLabel(context, label, labelFormat_.Get(), Px(row.l, row.t, row.r, row.b), kLabelColor,
              DWRITE_TEXT_ALIGNMENT_LEADING);

    const D2D1_RECT_F sw = ToggleSwitchRect(control);
    const float h = sw.bottom - sw.top;
    const float radius = h * 0.5f;
    const bool hovered = hovered_ == control;
    const bool pressed = pressed_ == control && hovered;

    brush_->SetColor(on ? (hovered ? kAccentHover : kAccent) : D2D1::ColorF(1.0f, 1.0f, 1.0f, hovered ? 0.24f : 0.18f));
    context->FillRoundedRectangle(D2D1::RoundedRect(sw, radius, radius), brush_.Get());
    brush_->SetColor(on ? D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.10f) : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.06f));
    context->DrawRoundedRectangle(D2D1::RoundedRect(Inflate(sw, -0.5f, -0.5f), radius - 0.5f, radius - 0.5f),
                                  brush_.Get(), 1.0f);

    const float inset = std::max(1.0f, std::round(2.0f * s));
    const float knobR = radius - inset;
    const float cx = on ? sw.right - inset - knobR : sw.left + inset + knobR;
    DrawKnob(context, Pt(cx, (sw.top + sw.bottom) * 0.5f), knobR, kWhite, pressed);
}

void ConfigPanel::DrawKnob(ID2D1DeviceContext* context, D2D1_POINT_2F center, float radius,
                           const D2D1_COLOR_F& fill, bool pressed) {
    const float s = scale_;
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.14f));
    context->FillEllipse(D2D1::Ellipse(Pt(center.x, center.y + 1.0f * s), radius + 1.0f * s, radius + 1.0f * s),
                         brush_.Get());
    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.24f));
    context->FillEllipse(D2D1::Ellipse(Pt(center.x, center.y + 0.5f * s), radius + 0.5f, radius + 0.5f),
                         brush_.Get());
    D2D1_COLOR_F f = fill;
    if (pressed) {
        f.r *= 0.90f;
        f.g *= 0.90f;
        f.b *= 0.91f;
    }
    brush_->SetColor(f);
    context->FillEllipse(D2D1::Ellipse(center, radius, radius), brush_.Get());
}

void ConfigPanel::DrawSlider(ID2D1DeviceContext* context, int control, const wchar_t* label) {
    SliderLayout layout{};
    SliderSpec spec{};
    if (!SliderLayoutFor(control, layout) || !GetSlider(control, spec) || !spec.value) {
        return;
    }
    const float s = scale_;
    const float a = spec.enabled ? 1.0f : kDisabledAlpha;
    const float value = *spec.value;

    DrawLabel(context, label, labelFormat_.Get(), Px(layout.label.l, layout.label.t, layout.label.r, layout.label.b),
              WithAlpha(kLabelColor, kLabelColor.a * a), DWRITE_TEXT_ALIGNMENT_LEADING);

    wchar_t readout[32]{};
    if (spec.format == kFmtPercent) {
        swprintf_s(readout, L"%ld%%", std::lround(value * 100.0f));
    } else if (spec.format == kFmtPx) {
        swprintf_s(readout, L"%.1f px", static_cast<double>(value));
    } else if (spec.format == kFmtMultiplier) {
        swprintf_s(readout, L"%.2f×", static_cast<double>(value));
    } else if (value < 0.5f) {
        swprintf_s(readout, L"Sharp");
    } else {
        swprintf_s(readout, L"%ld px", std::lround(value));
    }
    DrawReadoutField(context, ReadoutForSlider(control), readout, spec.enabled);

    const D2D1_RECT_F track = Px(layout.track.l, layout.track.t, layout.track.r, layout.track.b);
    const float knobR = std::round(layout.knobDip * s);
    const float cy = std::round((track.top + track.bottom) * 0.5f);
    const float barH = std::max(2.0f, std::round(4.0f * s));
    const D2D1_RECT_F bar = D2D1::RectF(track.left, cy - barH * 0.5f, track.right, cy + barH * 0.5f);
    const float x0 = track.left + knobR;
    const float x1 = track.right - knobR;
    const float range = spec.maxValue - spec.minValue;
    const float t = range > 0.0f ? std::clamp((value - spec.minValue) / range, 0.0f, 1.0f) : 0.0f;
    const float kx = x0 + t * (x1 - x0);

    brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, spec.enabled ? 0.16f : 0.08f));
    context->FillRoundedRectangle(D2D1::RoundedRect(bar, barH * 0.5f, barH * 0.5f), brush_.Get());
    brush_->SetColor(spec.enabled ? kAccent : D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.20f));
    context->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(bar.left, bar.top, std::max(bar.left + barH, kx), bar.bottom), barH * 0.5f,
                          barH * 0.5f),
        brush_.Get());

    // Default-value detent: a crisp hairline across the track (hidden under the knob at default).
    if (range > 0.0f && spec.tickValue >= spec.minValue && spec.tickValue <= spec.maxValue) {
        const float tx = std::round(x0 + (spec.tickValue - spec.minValue) / range * (x1 - x0));
        const float hairW = std::max(1.0f, std::floor(s));
        const float tickH = barH + 2.0f * std::max(2.0f, std::round(3.0f * s));
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, spec.enabled ? 0.34f : 0.16f));
        context->FillRectangle(
            D2D1::RectF(tx - hairW * 0.5f, cy - tickH * 0.5f, tx + hairW * 0.5f, cy + tickH * 0.5f), brush_.Get());
    }

    const bool engaged = spec.enabled && (hovered_ == control || pressed_ == control);
    DrawKnob(context, Pt(kx, cy), knobR + (engaged ? 0.5f * s : 0.0f),
             spec.enabled ? kWhite : D2D1::ColorF(0.56f, 0.56f, 0.59f, 1.0f), pressed_ == control);
}

// macOS inspector-style text field: quiet glass inset at rest, brighter with
// a hairline on hover, recessed with a System Blue focus ring while typing.
void ConfigPanel::DrawReadoutField(ID2D1DeviceContext* context, int control, const wchar_t* text, bool enabled) {
    if (control < 0 || control >= kCtlCount) {
        return;
    }
    const float s = scale_;
    const D2D1_RECT_F r = hitRects_[static_cast<size_t>(control)];
    const float radius = std::min(kFieldRadiusDip * s, (r.bottom - r.top) * 0.5f);
    const bool editing = editField_ == control;
    const bool hovered = enabled && !editing && (hovered_ == control || pressed_ == control);

    if (editing) {
        brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.34f));
        FillSquircle(context, r, radius, brush_.Get());
        brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.22f));
        DrawSquircle(context, Inflate(r, -0.5f, -0.5f), radius - 0.5f, brush_.Get(), 1.0f);
        const float ring = 1.5f * s;
        brush_->SetColor(kAccent);
        DrawSquircle(context, Inflate(r, ring * 0.5f, ring * 0.5f), radius + ring * 0.5f, brush_.Get(), ring);
    } else if (hovered) {
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.11f));
        FillSquircle(context, r, radius, brush_.Get());
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.14f));
        DrawSquircle(context, Inflate(r, -0.5f, -0.5f), radius - 0.5f, brush_.Get(), 1.0f);
    } else {
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.05f));
        FillSquircle(context, r, radius, brush_.Get());
    }

    const wchar_t* shown = editing ? editBuffer_.c_str() : text;
    const float w = r.right - r.left;
    const float h = r.bottom - r.top;
    const ComPtr<IDWriteTextLayout> layout =
        MakeTextLayout(shown, readoutFormat_.Get(), w, h, DWRITE_TEXT_ALIGNMENT_CENTER, true, false);
    if (!layout) {
        return;
    }
    DWRITE_TEXT_METRICS metrics{};
    layout->GetMetrics(&metrics);
    const float textL = r.left + metrics.left;
    const float textR = textL + metrics.widthIncludingTrailingWhitespace;
    const float lineH = std::max(metrics.height, std::round(13.0f * s));
    const float lineT = std::round(r.top + (h - lineH) * 0.5f);

    if (editing && editSelectAll_ && !editBuffer_.empty()) {
        const float pad = std::round(1.5f * s);
        brush_->SetColor(WithAlpha(kAccent, 0.46f));
        context->FillRoundedRectangle(
            D2D1::RoundedRect(D2D1::RectF(std::floor(textL - pad), lineT, std::ceil(textR + pad), lineT + lineH),
                              2.0f * s, 2.0f * s),
            brush_.Get());
    }

    D2D1_COLOR_F color = editing ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.96f)
                                 : (hovered ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f) : kReadoutColor);
    if (!enabled) {
        color.a *= kDisabledAlpha;
    }
    brush_->SetColor(color);
    context->DrawTextLayout(Pt(r.left, r.top), layout.Get(), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);

    if (editing && !editSelectAll_) {
        const float caretW = std::max(1.0f, std::round(1.25f * s));
        const float x = editBuffer_.empty() ? std::round((r.left + r.right) * 0.5f) : std::round(textR + 1.0f * s);
        const float inset = std::round(1.0f * s);
        brush_->SetColor(kWhite);
        context->FillRectangle(D2D1::RectF(x, lineT + inset, x + caretW, lineT + lineH - inset), brush_.Get());
    }
}

void ConfigPanel::DrawBindingPill(ID2D1DeviceContext* context, int slot) {
    const InputBinding* binding = GetBinding(slot);
    if (!binding) {
        return;
    }
    const float s = scale_;
    const int control = kCtlHotkeyBind0 + slot;
    const D2D1_RECT_F r = hitRects_[static_cast<size_t>(control)];
    const float radius = 7.0f * s;
    const bool recording = recordingSlot_ == slot;
    const bool hovered = hovered_ == control;
    const bool pressed = pressed_ == control && hovered;

    if (recording) {
        brush_->SetColor(WithAlpha(kAccent, 0.20f));
        FillSquircle(context, r, radius, brush_.Get());
        const float ring = 1.5f * s;
        brush_->SetColor(kAccent);
        DrawSquircle(context, Inflate(r, -ring * 0.5f, -ring * 0.5f), radius - ring * 0.5f, brush_.Get(), ring);
    } else {
        const float drop = std::max(1.0f, std::round(s));
        brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.08f));
        FillSquircle(context, D2D1::RectF(r.left, r.top + drop, r.right, r.bottom + drop), radius, brush_.Get());
        brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, pressed ? 0.17f : (hovered ? 0.13f : 0.08f)));
        FillSquircle(context, r, radius, brush_.Get());
        if (chipRimBrush_) {
            chipRimBrush_->SetStartPoint(Pt(0.0f, r.top));
            chipRimBrush_->SetEndPoint(Pt(0.0f, r.bottom));
            DrawSquircle(context, Inflate(r, -0.5f, -0.5f), radius - 0.5f, chipRimBrush_.Get(), 1.0f);
        }
    }

    std::wstring text;
    D2D1_COLOR_F color = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.92f);
    if (recording) {
        color = kAccentText;
        switch (recordHint_) {
        case RecordHint::NeedsModifier: text = L"Add Ctrl / Alt"; break;
        case RecordHint::InUseByFreeze: text = L"Used by Freeze"; break;
        case RecordHint::NoGlobalRightClick: text = L"No global RMB"; break;
        default: text = L"Press bind\x2026"; break;
        }
    } else {
        text = FormatInputBinding(*binding);
        if (binding->IsEmpty()) {
            color = D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.40f);
        }
    }

    const float padX = std::round(8.0f * s);
    const float w = r.right - r.left - 2.0f * padX;
    const float h = r.bottom - r.top;
    ComPtr<IDWriteTextLayout> layout =
        MakeTextLayout(text.c_str(), readoutFormat_.Get(), w, h, DWRITE_TEXT_ALIGNMENT_CENTER, false, false);
    DWRITE_TEXT_METRICS metrics{};
    if (layout && SUCCEEDED(layout->GetMetrics(&metrics)) && metrics.widthIncludingTrailingWhitespace > w) {
        // Long chords ("Ctrl + Alt + Shift + Middle Click"): tighten the separators.
        std::wstring compact;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text.compare(i, 3, L" + ") == 0) {
                compact += L'+';
                i += 2;
            } else {
                compact += text[i];
            }
        }
        text = std::move(compact);
        layout = MakeTextLayout(text.c_str(), readoutFormat_.Get(), w, h, DWRITE_TEXT_ALIGNMENT_CENTER, false, false);
        if (layout && SUCCEEDED(layout->GetMetrics(&metrics)) && metrics.widthIncludingTrailingWhitespace > w) {
            // Still too wide: smaller face, and an ellipsis as the last resort.
            layout = MakeTextLayout(text.c_str(), miniFormat_.Get(), w, h, DWRITE_TEXT_ALIGNMENT_CENTER, false, false);
            ComPtr<IDWriteInlineObject> ellipsis;
            if (layout && dwriteFactory_ &&
                SUCCEEDED(dwriteFactory_->CreateEllipsisTrimmingSign(miniFormat_.Get(), &ellipsis))) {
                const DWRITE_TRIMMING trimming{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
                layout->SetTrimming(&trimming, ellipsis.Get());
            }
        }
    }
    if (!layout) {
        return;
    }
    brush_->SetColor(color);
    context->DrawTextLayout(Pt(r.left + padX, r.top), layout.Get(), brush_.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
}

void ConfigPanel::DrawClearButton(ID2D1DeviceContext* context, int slot) {
    const int control = kCtlHotkeyClear0 + slot;
    if (!IsControlEnabled(control) || recordingSlot_ == slot) {
        return;
    }
    const float s = scale_;
    const D2D1_POINT_2F c = RectCenter(hitRects_[static_cast<size_t>(control)]);
    const float r = 7.0f * s;
    const bool hovered = hovered_ == control;
    const bool pressed = pressed_ == control && hovered;
    brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, pressed ? 0.22f : (hovered ? 0.16f : 0.06f)));
    context->FillEllipse(D2D1::Ellipse(c, r, r), brush_.Get());
    const float k = 2.4f * s;
    brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, hovered ? 0.92f : 0.58f));
    context->DrawLine(Pt(c.x - k, c.y - k), Pt(c.x + k, c.y + k), brush_.Get(), 1.25f * s, roundStroke_.Get());
    context->DrawLine(Pt(c.x - k, c.y + k), Pt(c.x + k, c.y - k), brush_.Get(), 1.25f * s, roundStroke_.Get());
}

void ConfigPanel::DrawPillButton(ID2D1DeviceContext* context, int control, const wchar_t* label) {
    const D2D1_RECT_F r = hitRects_[static_cast<size_t>(control)];
    const float radius = (r.bottom - r.top) * 0.5f;
    const bool hovered = hovered_ == control;
    const bool pressed = pressed_ == control && hovered;
    const float drop = std::max(1.0f, std::round(scale_));

    brush_->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.09f));
    context->FillRoundedRectangle(
        D2D1::RoundedRect(D2D1::RectF(r.left, r.top + drop, r.right, r.bottom + drop), radius, radius), brush_.Get());
    brush_->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, pressed ? 0.22f : (hovered ? 0.16f : 0.11f)));
    context->FillRoundedRectangle(D2D1::RoundedRect(r, radius, radius), brush_.Get());
    if (chipRimBrush_) {
        chipRimBrush_->SetStartPoint(Pt(0.0f, r.top));
        chipRimBrush_->SetEndPoint(Pt(0.0f, r.bottom));
        context->DrawRoundedRectangle(D2D1::RoundedRect(Inflate(r, -0.5f, -0.5f), radius - 0.5f, radius - 0.5f),
                                      chipRimBrush_.Get(), 1.0f);
    }
    DrawLabel(context, label, tabFormat_.Get(), r, D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.90f),
              DWRITE_TEXT_ALIGNMENT_CENTER);
}

// ============================================================================
// Model
// ============================================================================

bool ConfigPanel::GetSlider(int control, SliderSpec& out) {
    out = SliderSpec{};
    switch (control) {
    case kCtlSmoothStrength:
        if (smoothSource_ == 1) {
            out = SliderSpec{ &config_.stylusSmoothingStrength, 0.0f, 1.0f, 0.01f, kFmtPercent,
                              config_.stylusSmoothingEnabled };
        } else {
            out = SliderSpec{ &config_.smoothingStrength, 0.0f, 1.0f, 0.01f, kFmtPercent,
                              config_.smoothingEnabled };
        }
        return true;
    case kCtlDrawingSensitivity:
        out = SliderSpec{ &config_.drawingSensitivity, kSensitivityMin, kSensitivityMax, kSensitivityStep,
                          kFmtMultiplier, true, kSensitivityDefault };
        return true;
    case kCtlHighlighterOpacity:
        out = SliderSpec{ &config_.highlighterOpacity, 0.15f, 0.75f, 0.01f, kFmtPercent, true };
        return true;
    case kCtlPresetSmall:
    case kCtlPresetMedium:
    case kCtlPresetLarge: {
        const auto i = static_cast<size_t>(control - kCtlPresetSmall);
        if (presetTool_ == 1) {
            out = SliderSpec{ &config_.highlighterSizesDip[i], 8.0f, 68.0f, 0.5f, kFmtPx, true };
        } else if (presetTool_ == 2) {
            out = SliderSpec{ &config_.eraserSizesDip[i], 10.0f, 96.0f, 0.5f, kFmtPx, true };
        } else {
            out = SliderSpec{ &config_.penSizesDip[i], 1.5f, 28.0f, 0.5f, kFmtPx, true };
        }
        return true;
    }
    case kCtlFillOpacity:
        out = SliderSpec{ &config_.shapeFillAlpha, 0.08f, 0.65f, 0.01f, kFmtPercent, config_.shapeFilled };
        return true;
    case kCtlCornerRadius:
        out = SliderSpec{ &config_.rectCornerRadiusDip, 0.0f, 28.0f, 1.0f, kFmtCorner, true };
        return true;
    case kCtlSnapRadius:
        out = SliderSpec{ &config_.shapeSnapRadiusDip, 4.0f, 32.0f, 1.0f, kFmtPx, config_.shapeSnapEnabled };
        return true;
    case kCtlGlowIntensity:
        out = SliderSpec{ &config_.bottomGlowIntensity, 0.0f, 1.5f, 0.01f, kFmtPercent, config_.showBottomGlow };
        return true;
    default:
        return false;
    }
}

bool* ConfigPanel::GetToggle(int control) {
    switch (control) {
    case kCtlSmoothToggle:
        return smoothSource_ == 1 ? &config_.stylusSmoothingEnabled : &config_.smoothingEnabled;
    case kCtlFillToggle: return &config_.shapeFilled;
    case kCtlDashedToggle: return &config_.shapeDashed;
    case kCtlDoubleArrowToggle: return &config_.arrowDoubleHeaded;
    case kCtlSnapToggle: return &config_.shapeSnapEnabled;
    case kCtlGlowToggle: return &config_.showBottomGlow;
    case kCtlRememberCanvasToggle: return &config_.rememberCanvasState;
    case kCtlPenPressureToggle: return &config_.penPressureEnabled;
    case kCtlShowUiCaptureToggle: return &config_.showUiInCapture;
    default: return nullptr;
    }
}

InputBinding* ConfigPanel::GetBinding(int slot) {
    if (slot < 0 || slot >= static_cast<int>(kHotkeySlotCount)) {
        return nullptr;
    }
    const int action = slot / 2;
    const bool secondary = (slot % 2) != 0;
    ActionBinding* pair = nullptr;
    switch (action) {
    case 0: pair = &config_.hotkeyToggleFreeze; break;
    case 1: pair = &config_.hotkeyRadialMenu; break;
    case 2: pair = &config_.hotkeyUndo; break;
    case 3: pair = &config_.hotkeyRedo; break;
    case 4: pair = &config_.hotkeyClear; break;
    case 5: pair = &config_.hotkeyToggleEraser; break;
    case 6: pair = &config_.hotkeyToggleConfig; break;
    default: return nullptr;
    }
    return secondary ? &pair->secondary : &pair->primary;
}

bool ConfigPanel::IsControlEnabled(int control) {
    if (IsReadoutControl(control)) {
        control = SliderForReadout(control);
    }
    SliderSpec spec{};
    if (GetSlider(control, spec)) {
        return spec.enabled;
    }
    if (control >= kCtlHotkeyClear0 && control < kCtlHotkeyClear0 + static_cast<int>(kHotkeySlotCount)) {
        const int slot = control - kCtlHotkeyClear0;
        const InputBinding* binding = GetBinding(slot);
        if (!binding || binding->IsEmpty()) {
            return false;
        }
        // Toggle Freeze must keep at least one active binding (can clear one
        // slot only while the other slot is populated).
        if (slot == 0 || slot == 1) {
            return !config_.hotkeyToggleFreeze.primary.IsEmpty() &&
                   !config_.hotkeyToggleFreeze.secondary.IsEmpty();
        }
        return true;
    }
    return true;
}

void ConfigPanel::SyncHsvFromPalette(bool force) {
    const D2D1_COLOR_F c = config_.palette[static_cast<size_t>(editSlot_)];
    if (!force) {
        const D2D1_COLOR_F cur = HsvToRgb(hue_, sat_, val_);
        if (std::fabs(cur.r - c.r) < 0.002f && std::fabs(cur.g - c.g) < 0.002f && std::fabs(cur.b - c.b) < 0.002f) {
            return; // our own HSV already produces this colour; keep the exact hue
        }
    }
    float h = 0.0f;
    float sat = 0.0f;
    float val = 0.0f;
    RgbToHsv(c, h, sat, val);
    // Greys and black carry no hue (and black no saturation): keep the
    // previous ones so the picker does not jump.
    if (val > 0.0001f) {
        if (sat > 0.0001f) {
            hue_ = h;
        }
        sat_ = sat;
    }
    val_ = val;
}

void ConfigPanel::ApplyHsvToPalette() {
    D2D1_COLOR_F c = HsvToRgb(hue_, sat_, val_);
    c.a = 1.0f;
    config_.palette[static_cast<size_t>(editSlot_)] = c;
}

void ConfigPanel::NotifyConfig(bool commit) {
    // Copy first: a callback may call Shutdown() / UpdateConfig().
    const AppConfig snapshot = config_;
    const auto onChanged = callbacks_.onConfigChanged;
    const auto onCommitted = commit ? callbacks_.onConfigCommitted : nullptr;
    if (onChanged) {
        onChanged(snapshot);
    }
    if (onCommitted) {
        onCommitted(snapshot);
    }
}

// ============================================================================
// Hit testing & input
// ============================================================================

bool ConfigPanel::IsPointInPanel(POINT clientPt) const {
    const float x = static_cast<float>(clientPt.x) + 0.5f;
    const float y = static_cast<float>(clientPt.y) + 0.5f - visualRestY_;
    if (!RectContains(panelRect_, x, y)) {
        return false;
    }
    if (panelGeometry_) {
        BOOL contains = FALSE;
        if (SUCCEEDED(panelGeometry_->FillContainsPoint(Pt(x, y), nullptr, &contains))) {
            return contains != FALSE;
        }
    }
    return true;
}

int ConfigPanel::HitTest(POINT clientPt) {
    if (!visible_ || dismissing_ || !IsPointInPanel(clientPt)) {
        return -1;
    }
    const float x = static_cast<float>(clientPt.x) + 0.5f;
    const float y = static_cast<float>(clientPt.y) + 0.5f - visualRestY_;
    const auto inside = [&](int id) { return RectContains(hitRects_[static_cast<size_t>(id)], x, y); };

    if (inside(kCtlClose)) {
        return kCtlClose;
    }
    for (int i = 0; i < static_cast<int>(kTabCount); ++i) {
        if (inside(kCtlTab0 + i)) {
            return kCtlTab0 + i;
        }
    }
    const int tab = static_cast<int>(activeTab_);
    for (int id = 0; id < kCtlCount; ++id) {
        if (ControlTab(id) == tab && inside(id) && IsControlEnabled(id)) {
            return id;
        }
    }
    // Titlebar drags the window in both freeze and standalone modes.
    if (inside(kCtlHeader)) {
        return kCtlHeader;
    }
    return -1;
}

void ConfigPanel::SetHover(int control) {
    if (control == hovered_) {
        return;
    }
    const auto drawn = [](int id) { return id >= 0 && id != kCtlHeader; };
    const bool repaint = drawn(control) || drawn(hovered_);
    hovered_ = control;
    if (repaint && visible_ && surface_) {
        Render();
    }
}

void ConfigPanel::BeginControlDrag(int control, POINT clientPt) {
    drag_ = DragKind::Control;
    pressed_ = control;
    hovered_ = control;
    dragStartConfig_ = config_;
    SetCapture(hwnd_);
    if (!UpdateControlDrag(clientPt)) {
        Render(); // pressed visuals even when the value did not move
    }
}

// Applies the pointer position to the dragged control. Re-renders when the
// visuals moved and reports live config changes. Returns true if it rendered.
bool ConfigPanel::UpdateControlDrag(POINT clientPt) {
    const float x = static_cast<float>(clientPt.x) + 0.5f;
    const float y = static_cast<float>(clientPt.y) + 0.5f - visualRestY_;
    const size_t slot = static_cast<size_t>(editSlot_);
    bool visualChanged = false;
    bool configChanged = false;

    if (pressed_ == kCtlSvSquare) {
        const D2D1_RECT_F sv = Px(kSvRect.l, kSvRect.t, kSvRect.r, kSvRect.b);
        const float ns = std::clamp((x - sv.left) / std::max(1.0f, sv.right - sv.left), 0.0f, 1.0f);
        const float nv = 1.0f - std::clamp((y - sv.top) / std::max(1.0f, sv.bottom - sv.top), 0.0f, 1.0f);
        if (ns != sat_ || nv != val_) {
            sat_ = ns;
            val_ = nv;
            visualChanged = true;
            const D2D1_COLOR_F before = config_.palette[slot];
            ApplyHsvToPalette();
            configChanged = !ColorNearlyEqual(before, config_.palette[slot]);
        }
    } else if (pressed_ == kCtlHue) {
        const D2D1_RECT_F row = Px(kHueRow.l, kHueRow.t, kHueRow.r, kHueRow.b);
        const float knobR = std::round(kHueKnobDip * scale_);
        const float span = std::max(1.0f, row.right - row.left - 2.0f * knobR);
        const float nh = std::clamp((x - row.left - knobR) / span, 0.0f, 1.0f);
        if (nh != hue_) {
            hue_ = nh;
            visualChanged = true;
            const D2D1_COLOR_F before = config_.palette[slot];
            ApplyHsvToPalette();
            configChanged = !ColorNearlyEqual(before, config_.palette[slot]);
        }
    } else {
        SliderSpec spec{};
        SliderLayout layout{};
        if (GetSlider(pressed_, spec) && spec.value && spec.enabled && SliderLayoutFor(pressed_, layout)) {
            const D2D1_RECT_F track = Px(layout.track.l, layout.track.t, layout.track.r, layout.track.b);
            const float knobR = std::round(layout.knobDip * scale_);
            const float span = std::max(1.0f, track.right - track.left - 2.0f * knobR);
            const float t = std::clamp((x - track.left - knobR) / span, 0.0f, 1.0f);
            float v = spec.minValue + t * (spec.maxValue - spec.minValue);
            if (spec.step > 0.0f) {
                v = spec.minValue + std::round((v - spec.minValue) / spec.step) * spec.step;
            }
            v = std::clamp(v, spec.minValue, spec.maxValue);
            if (!FloatNearlyEqual(v, *spec.value)) {
                *spec.value = v;
                visualChanged = true;
                configChanged = true;
            }
        }
    }

    if (visualChanged && visible_ && surface_) {
        Render();
    }
    if (configChanged) {
        NotifyConfig(false);
    }
    return visualChanged;
}

void ConfigPanel::EndDrag(bool commit) {
    const bool wasControl = drag_ == DragKind::Control;
    // Clear state before releasing capture so WM_CAPTURECHANGED is a no-op.
    drag_ = DragKind::None;
    pressed_ = -1;
    if (hwnd_ && GetCapture() == hwnd_) {
        ReleaseCapture();
    }
    if (!wasControl) {
        return;
    }
    if (visible_ && surface_) {
        Render();
    }
    if (commit && config_ != dragStartConfig_) {
        NotifyConfig(true);
    }
}

void ConfigPanel::ActivateControl(int control) {
    if (control == kCtlClose) {
        const auto onClosed = callbacks_.onClosed;
        Dismiss();
        if (onClosed) {
            onClosed();
        }
        return;
    }
    if (control >= kCtlTab0 && control < kCtlTab0 + static_cast<int>(kTabCount)) {
        SelectTab(static_cast<ConfigTab>(control - kCtlTab0));
        return;
    }
    if (control == kCtlSmoothSourceSeg0 || control == kCtlSmoothSourceSeg0 + 1) {
        const auto source = static_cast<size_t>(control - kCtlSmoothSourceSeg0);
        if (source != smoothSource_) {
            smoothSource_ = source;
            Render();
        }
        return;
    }
    if (control >= kCtlPresetSeg0 && control < kCtlPresetSeg0 + 3) {
        const auto tool = static_cast<size_t>(control - kCtlPresetSeg0);
        if (tool != presetTool_) {
            presetTool_ = tool;
            Render();
        }
        return;
    }
    if (control == kCtlScopeSeg0 || control == kCtlScopeSeg0 + 1) {
        const bool always = control == kCtlScopeSeg0 + 1;
        if (always != config_.sensitivityAlwaysWhileFrozen) {
            config_.sensitivityAlwaysWhileFrozen = always;
            Render();
            NotifyConfig(true);
        }
        return;
    }
    if (control == kCtlEraserModeSeg0 || control == kCtlEraserModeSeg0 + 1) {
        const bool whole = control == kCtlEraserModeSeg0 + 1;
        if (whole != config_.eraserWholeStroke) {
            config_.eraserWholeStroke = whole;
            Render();
            NotifyConfig(true);
        }
        return;
    }
    if (IsTextField(control)) {
        BeginEdit(control);
        return;
    }
    if (control >= kCtlHotkeyBind0 && control < kCtlHotkeyBind0 + static_cast<int>(kHotkeySlotCount)) {
        BeginRecording(control - kCtlHotkeyBind0);
        return;
    }
    if (control >= kCtlHotkeyClear0 && control < kCtlHotkeyClear0 + static_cast<int>(kHotkeySlotCount)) {
        const int slot = control - kCtlHotkeyClear0;
        if (InputBinding* binding = GetBinding(slot); binding && !binding->IsEmpty()) {
            *binding = InputBinding::None();
            // If primary Toggle Freeze was cleared while secondary is set,
            // promote secondary into primary so the main slot stays clean.
            if (slot == 0 && !config_.hotkeyToggleFreeze.secondary.IsEmpty()) {
                config_.hotkeyToggleFreeze.primary = config_.hotkeyToggleFreeze.secondary;
                config_.hotkeyToggleFreeze.secondary = InputBinding::None();
            }
            if (hovered_ == control) {
                hovered_ = -1; // the button disappears under the cursor
            }
            Render();
            NotifyConfig(true);
        }
        return;
    }
    if (control == kCtlResetHotkeys) {
        const AppConfig before = config_;
        config_.ResetHotkeys();
        Render();
        if (config_ != before) {
            NotifyConfig(true);
        }
        return;
    }
    if (bool* toggle = GetToggle(control)) {
        *toggle = !*toggle;
        Render();
        NotifyConfig(true);
        return;
    }
    if (control >= kCtlSwatch0 && control < kCtlSwatch0 + static_cast<int>(kColorPaletteCount)) {
        const int slot = control - kCtlSwatch0;
        editSlot_ = slot;
        SyncHsvFromPalette(true);
        Render();
        if (const auto onSelect = callbacks_.onSelectColorSlot) {
            onSelect(slot);
        }
        return;
    }
    if (control == kCtlResetPalette) {
        config_.palette = kColorPalette;
        SyncHsvFromPalette(true);
        Render();
        NotifyConfig(true);
        return;
    }
    if (control == kCtlResetAll) {
        config_ = AppConfig::Default();
        SyncHsvFromPalette(true);
        Render();
        NotifyConfig(true);
    }
}

// ============================================================================
// Scroll wheel (hover adjust)
// ============================================================================

// Wheel over a slider track / readout pill steps the value (Shift: 5 steps);
// over the hue bar it rotates the hue 6 deg (Shift: 1 deg). Every notch is
// committed. Returns true if the control consumes the wheel.
bool ConfigPanel::HandleWheel(int control, int delta, bool shift) {
    const int slider = IsReadoutControl(control) ? SliderForReadout(control) : control;
    SliderSpec spec{};
    const bool isHue = control == kCtlHue;
    const bool isSlider = !isHue && GetSlider(slider, spec) && spec.value && spec.enabled;
    if (!isHue && !isSlider) {
        wheelTarget_ = -1;
        wheelAccum_ = 0;
        return false;
    }

    const int target = isHue ? kCtlHue : slider;
    if (target != wheelTarget_) {
        wheelTarget_ = target;
        wheelAccum_ = 0;
    }
    // High-resolution wheels / touchpads send fractions of a notch: accumulate.
    wheelAccum_ += delta;
    const int notches = wheelAccum_ / WHEEL_DELTA;
    wheelAccum_ -= notches * WHEEL_DELTA;
    if (notches == 0) {
        return true;
    }
    EndEdit(true);

    bool changed = false;
    if (isHue) {
        const float deg = shift ? kHueWheelFineDeg : kHueWheelDeg;
        float h = hue_ + static_cast<float>(notches) * deg / 360.0f;
        h -= std::floor(h);
        if (h != hue_) {
            hue_ = h;
            const D2D1_COLOR_F before = config_.palette[static_cast<size_t>(editSlot_)];
            ApplyHsvToPalette();
            changed = !ColorNearlyEqual(before, config_.palette[static_cast<size_t>(editSlot_)]);
            Render(); // the knob moves even when a grey swatch does not change colour
        }
    } else {
        const float step = spec.step * (shift ? kWheelCoarseMultiplier : 1.0f);
        float v = *spec.value + static_cast<float>(notches) * step;
        if (spec.step > 0.0f) {
            v = spec.minValue + std::round((v - spec.minValue) / spec.step) * spec.step;
        }
        v = std::clamp(v, spec.minValue, spec.maxValue);
        if (!FloatNearlyEqual(v, *spec.value)) {
            *spec.value = v;
            changed = true;
            Render();
        }
    }
    if (changed) {
        NotifyConfig(true);
    }
    return true;
}

// ============================================================================
// Typeable readouts
// ============================================================================

bool ConfigPanel::BeginEdit(int field) {
    if (!IsTextField(field) || !visible_ || dismissing_ || !IsControlEnabled(field)) {
        return false;
    }
    if (field == editField_) {
        return true;
    }
    EndEdit(true);
    EndRecording();

    std::wstring initial;
    if (field == kCtlHexField) {
        const D2D1_COLOR_F c = config_.palette[static_cast<size_t>(editSlot_)];
        wchar_t hex[16]{};
        swprintf_s(hex, L"#%02X%02X%02X", ToByte(c.r), ToByte(c.g), ToByte(c.b));
        initial = hex;
    } else {
        SliderSpec spec{};
        if (!GetSlider(SliderForReadout(field), spec) || !spec.value) {
            return false;
        }
        const float v = *spec.value;
        wchar_t text[32]{};
        switch (spec.format) {
        case kFmtPercent: swprintf_s(text, L"%ld", std::lround(v * 100.0f)); break;
        case kFmtMultiplier: swprintf_s(text, L"%.2f", static_cast<double>(v)); break;
        case kFmtPx: swprintf_s(text, L"%.1f", static_cast<double>(v)); break;
        default: swprintf_s(text, L"%ld", std::lround(v)); break;
        }
        initial = text;
    }

    // Keyboard input reaches a never-activated window only through the hook.
    if (!EnsureInputHooks()) {
        return false;
    }
    editField_ = field;
    editBuffer_ = std::move(initial);
    editSelectAll_ = true;
    hookPhase_ = HookPhase::Editing;
    UpdateCaptureNotification();
    if (visible_ && surface_) {
        Render();
    }
    return true;
}

void ConfigPanel::EndEdit(bool commit) {
    if (editField_ < 0) {
        return;
    }
    const int field = editField_;
    const std::wstring text = std::move(editBuffer_);
    editField_ = -1;
    editBuffer_.clear();
    editSelectAll_ = false;
    ReleaseInputHooks();
    UpdateCaptureNotification();

    const bool changed = commit && ApplyEditValue(field, text);
    if (visible_ && surface_) {
        Render();
    }
    if (changed) {
        NotifyConfig(true);
    }
}

// Applies a typed value; invalid text simply reverts. Returns true if config_ changed.
bool ConfigPanel::ApplyEditValue(int field, const std::wstring& text) {
    if (field == kCtlHexField) {
        D2D1_COLOR_F color{};
        if (!ParseHexColor(text, color)) {
            return false;
        }
        D2D1_COLOR_F& slot = config_.palette[static_cast<size_t>(editSlot_)];
        if (ColorNearlyEqual(slot, color)) {
            return false;
        }
        slot = color;
        SyncHsvFromPalette(true);
        return true;
    }

    SliderSpec spec{};
    float typed = 0.0f;
    if (!GetSlider(SliderForReadout(field), spec) || !spec.value || !spec.enabled || !ParseNumber(text, typed)) {
        return false;
    }
    float v = spec.format == kFmtPercent ? typed / 100.0f : typed;
    v = std::clamp(v, spec.minValue, spec.maxValue);
    if (FloatNearlyEqual(v, *spec.value)) {
        return false;
    }
    *spec.value = v;
    return true;
}

void ConfigPanel::EditInsertText(const std::wstring& text) {
    if (editField_ < 0) {
        return;
    }
    const bool hex = editField_ == kCtlHexField;
    constexpr size_t maxLength = 7; // "#RRGGBB" or "100.50"
    if (editSelectAll_) {
        editBuffer_.clear();
        editSelectAll_ = false;
    }
    for (const wchar_t c : text) {
        if (editBuffer_.size() >= maxLength) {
            break;
        }
        if (hex) {
            if (c == L'#') {
                if (editBuffer_.empty()) {
                    editBuffer_.push_back(c);
                }
            } else if (HexDigit(c) >= 0) {
                editBuffer_.push_back(static_cast<wchar_t>(std::towupper(c)));
            }
        } else if (c >= L'0' && c <= L'9') {
            editBuffer_.push_back(c);
        } else if ((c == L'.' || c == L',') && editBuffer_.find(L'.') == std::wstring::npos) {
            editBuffer_.push_back(L'.');
        }
    }
}

// Ctrl+V: CF_UNICODETEXT from the Windows clipboard, filtered to the field.
void ConfigPanel::EditPaste() {
    if (editField_ < 0 || !OpenClipboard(hwnd_)) {
        return;
    }
    std::wstring text;
    if (HANDLE data = GetClipboardData(CF_UNICODETEXT)) {
        if (const auto* chars = static_cast<const wchar_t*>(GlobalLock(data))) {
            const SIZE_T capacity = GlobalSize(data) / sizeof(wchar_t);
            text.assign(chars, wcsnlen(chars, capacity));
            GlobalUnlock(data);
        }
    }
    CloseClipboard();
    text = Trimmed(text);
    if (text.empty()) {
        return;
    }
    // A pasted value replaces the whole field, like the macOS inspector.
    editSelectAll_ = true;
    EditInsertText(text);
}

// ============================================================================
// Hotkey recorder
// ============================================================================

bool ConfigPanel::BeginRecording(int slot) {
    if (!GetBinding(slot) || !visible_ || dismissing_) {
        return false;
    }
    if (slot == recordingSlot_) {
        return true;
    }
    EndEdit(true);
    EndRecording();
    if (!EnsureInputHooks()) {
        return false;
    }
    recordingSlot_ = slot;
    recordHint_ = RecordHint::None;
    hookPhase_ = HookPhase::Recording;
    UpdateCaptureNotification();
    if (visible_ && surface_) {
        Render();
    }
    return true;
}

void ConfigPanel::EndRecording() {
    if (recordingSlot_ < 0) {
        return;
    }
    recordingSlot_ = -1;
    recordHint_ = RecordHint::None;
    ReleaseInputHooks();
    UpdateCaptureNotification();
    if (visible_ && surface_) {
        Render();
    }
    if (const auto cb = callbacks_.onCursorRefresh) {
        cb();
    }
}

void ConfigPanel::OnRecordedInput(WPARAM op, LPARAM payload) {
    const int slot = recordingSlot_;
    InputBinding* target = GetBinding(slot);
    if (!target) {
        return;
    }

    InputBinding captured = InputBinding::None();
    switch (op) {
    case kRecordKey:
        captured = InputBinding::Key(LOWORD(payload), HIWORD(payload));
        break;
    case kRecordMouse:
        captured = InputBinding::Mouse(static_cast<MouseBindButton>(LOWORD(payload)), HIWORD(payload));
        break;
    case kRecordClear:
        if ((slot == 0 || slot == 1) &&
            (config_.hotkeyToggleFreeze.primary.IsEmpty() || config_.hotkeyToggleFreeze.secondary.IsEmpty())) {
            EndRecording(); // Toggle Freeze keeps at least one binding
            return;
        }
        break;
    default:
        EndRecording();
        return;
    }
    captured.Sanitize();

    const auto keepRecording = [&](RecordHint hint) {
        recordHint_ = hint;
        hookPhase_ = HookPhase::Recording;
        if (hwnd_) {
            KillTimer(hwnd_, kDrainTimerId);
        }
        if (visible_ && surface_) {
            Render();
        }
    };
    if (op != kRecordClear && captured.IsEmpty()) {
        keepRecording(RecordHint::None);
        return;
    }
    const bool isFreezeSlot = (slot == 0 || slot == 1);
    // Global freeze shortcut guardrails: no bare typing keys and no Right Click.
    if (isFreezeSlot && captured.kind == BindingKind::MouseButton &&
        static_cast<MouseBindButton>(captured.code) == MouseBindButton::Right) {
        keepRecording(RecordHint::NoGlobalRightClick);
        return;
    }
    if (isFreezeSlot && captured.kind == BindingKind::Key && captured.modifiers == 0 &&
        !IsStandaloneGlobalKey(captured.code)) {
        keepRecording(RecordHint::NeedsModifier);
        return;
    }
    if (!captured.IsEmpty()) {
        if (!isFreezeSlot && config_.hotkeyToggleFreeze.Contains(captured)) {
            keepRecording(RecordHint::InUseByFreeze);
            return;
        }
        // One action per chord: a duplicate elsewhere becomes unbound.
        const int startIdx = isFreezeSlot ? 0 : 2;
        for (int i = startIdx; i < static_cast<int>(kHotkeySlotCount); ++i) {
            InputBinding* other = GetBinding(i);
            if (i != slot && other && *other == captured) {
                *other = InputBinding::None();
            }
        }
    }

    const AppConfig before = config_;
    *target = captured;
    if (slot == 0 && config_.hotkeyToggleFreeze.primary.IsEmpty() &&
        !config_.hotkeyToggleFreeze.secondary.IsEmpty()) {
        config_.hotkeyToggleFreeze.primary = config_.hotkeyToggleFreeze.secondary;
        config_.hotkeyToggleFreeze.secondary = InputBinding::None();
    }
    EndRecording();
    if (config_ != before) {
        NotifyConfig(true);
    }
}

// ============================================================================
// Low-level hooks (alive only while editing / recording, plus a short drain)
// ============================================================================

bool ConfigPanel::EnsureInputHooks() {
    if (!hwnd_) {
        return false;
    }
    if (g_hookOwner && g_hookOwner != this) {
        return false;
    }
    KillTimer(hwnd_, kDrainTimerId);
    g_hookOwner = this;
    const HINSTANCE module = hInstance_ ? hInstance_ : GetModuleHandleW(nullptr);
    if (!keyboardHook_) {
        keyboardHook_ = SetWindowsHookExW(WH_KEYBOARD_LL, &ConfigPanel::KeyboardHookProc, module, 0);
        if (!keyboardHook_) {
            DebugLogHr(L"ConfigPanel: SetWindowsHookExW(WH_KEYBOARD_LL)", HRESULT_FROM_WIN32(GetLastError()));
            RemoveInputHooks();
            return false;
        }
    }
    if (!mouseHook_) {
        // Optional: mouse-button capture and commit-on-outside-click.
        mouseHook_ = SetWindowsHookExW(WH_MOUSE_LL, &ConfigPanel::MouseHookProc, module, 0);
        if (!mouseHook_) {
            DebugLogHr(L"ConfigPanel: SetWindowsHookExW(WH_MOUSE_LL)", HRESULT_FROM_WIN32(GetLastError()));
        }
    }
    return true;
}

// The interaction ended: unhook now, unless a swallowed key / button is still
// held (then eat only its release, at most kDrainTimeoutMs, and unhook).
void ConfigPanel::ReleaseInputHooks() {
    if (editField_ >= 0 || recordingSlot_ >= 0) {
        return;
    }
    if ((swallowedKeys_.any() || swallowedMouseUps_ != 0) && hwnd_ && (keyboardHook_ || mouseHook_)) {
        hookPhase_ = HookPhase::Draining;
        if (SetTimer(hwnd_, kDrainTimerId, kDrainTimeoutMs, nullptr) != 0) {
            return;
        }
    }
    RemoveInputHooks();
}

void ConfigPanel::RemoveInputHooks() {
    if (keyboardHook_) {
        UnhookWindowsHookEx(keyboardHook_);
        keyboardHook_ = nullptr;
    }
    if (mouseHook_) {
        UnhookWindowsHookEx(mouseHook_);
        mouseHook_ = nullptr;
    }
    if (hwnd_) {
        KillTimer(hwnd_, kDrainTimerId);
    }
    if (g_hookOwner == this) {
        g_hookOwner = nullptr;
    }
    hookPhase_ = HookPhase::Idle;
    swallowedKeys_.reset();
    swallowedMouseUps_ = 0;
}

// Hide / Dismiss / Shutdown / re-Show: abandon edits and recordings, unhook at once.
void ConfigPanel::CancelInputCapture() {
    const bool had = editField_ >= 0 || recordingSlot_ >= 0;
    editField_ = -1;
    editBuffer_.clear();
    editSelectAll_ = false;
    recordingSlot_ = -1;
    recordHint_ = RecordHint::None;
    wheelTarget_ = -1;
    wheelAccum_ = 0;
    RemoveInputHooks();
    UpdateCaptureNotification();
    if (had && visible_ && surface_ && !dismissing_) {
        Render();
    }
}

void ConfigPanel::UpdateCaptureNotification() {
    const bool active = IsCapturingInput();
    if (active == captureNotified_) {
        return;
    }
    captureNotified_ = active;
    if (const auto onCapture = callbacks_.onCaptureInputActiveChanged) {
        onCapture(active);
    }
}

void ConfigPanel::PostIfDrained() {
    if (hookPhase_ == HookPhase::Draining && swallowedKeys_.none() && swallowedMouseUps_ == 0 && hwnd_) {
        PostMessageW(hwnd_, kMsgHookDrained, 0, 0);
    }
}

LRESULT CALLBACK ConfigPanel::KeyboardHookProc(int code, WPARAM wParam, LPARAM lParam) {
    ConfigPanel* self = g_hookOwner;
    if (code == HC_ACTION && self && lParam != 0 &&
        self->OnKeyboardHook(wParam, *reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam))) {
        return 1; // swallowed
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT CALLBACK ConfigPanel::MouseHookProc(int code, WPARAM wParam, LPARAM lParam) {
    ConfigPanel* self = g_hookOwner;
    if (code == HC_ACTION && self && lParam != 0 &&
        self->OnMouseHook(wParam, *reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam))) {
        return 1; // swallowed
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

// Runs inside the hook: classify, post to hwnd_, return whether to swallow.
// Never renders or touches config_ here (hooks have a hard time budget).
bool ConfigPanel::OnKeyboardHook(WPARAM msg, const KBDLLHOOKSTRUCT& info) {
    const UINT vk = info.vkCode & 0xFF;
    const bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
    const bool up = msg == WM_KEYUP || msg == WM_SYSKEYUP;
    if (up) {
        if (swallowedKeys_.test(vk)) {
            swallowedKeys_.reset(vk);
            PostIfDrained();
            return true;
        }
        return false;
    }
    if (!down || !hwnd_ || vk == 0 || vk == VK_PACKET || IsModifierVk(vk)) {
        return false;
    }

    const bool ctrl = KeyDown(VK_CONTROL);
    const bool alt = (info.flags & LLKHF_ALTDOWN) != 0 || KeyDown(VK_MENU);
    const bool shift = KeyDown(VK_SHIFT);
    const bool win = KeyDown(VK_LWIN) || KeyDown(VK_RWIN);
    if (win) {
        return false; // Win+... always belongs to the shell
    }

    if (hookPhase_ == HookPhase::Editing) {
        if (alt) {
            return false; // Alt+Tab, Alt+` (global freeze) keep working while typing
        }
        WPARAM op = 0;
        wchar_t ch = 0;
        if (ctrl) {
            if (vk == 'V') {
                op = kEditPaste;
            } else if (vk == 'A') {
                op = kEditSelectAll;
            }
        } else if (vk == VK_RETURN || vk == VK_TAB) {
            op = kEditCommit;
        } else if (vk == VK_ESCAPE) {
            op = kEditCancel;
        } else if (vk == VK_BACK) {
            op = kEditBackspace;
        } else if (vk == VK_DELETE) {
            op = kEditDelete;
        } else if (vk == VK_LEFT || vk == VK_RIGHT || vk == VK_HOME || vk == VK_END) {
            op = kEditDeselect;
        } else if (vk >= '0' && vk <= '9') {
            if (!shift) {
                ch = static_cast<wchar_t>(vk);
            } else if (vk == '3') {
                ch = L'#';
            }
        } else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) {
            ch = static_cast<wchar_t>(L'0' + (vk - VK_NUMPAD0));
        } else if (vk >= 'A' && vk <= 'F') {
            ch = static_cast<wchar_t>(vk);
        } else if (vk == VK_DECIMAL || vk == VK_OEM_PERIOD) {
            ch = L'.';
        } else if (vk == VK_OEM_COMMA) {
            ch = L',';
        }
        if (ch != 0) {
            op = kEditChar;
        }
        if (op != 0) {
            PostMessageW(hwnd_, kMsgHookEdit, op, static_cast<LPARAM>(ch));
            if (op == kEditCommit || op == kEditCancel) {
                hookPhase_ = HookPhase::Draining;
            }
        }
        // Every other key is eaten too, so C / Z / E / Esc never reach the canvas.
        swallowedKeys_.set(vk);
        return true;
    }

    if (hookPhase_ == HookPhase::Recording) {
        const UINT mods = (ctrl ? MOD_CONTROL : 0u) | (alt ? MOD_ALT : 0u) | (shift ? MOD_SHIFT : 0u);
        if (vk == VK_ESCAPE && mods == 0) {
            PostMessageW(hwnd_, kMsgHookRecord, kRecordCancel, 0);
        } else if ((vk == VK_BACK || vk == VK_DELETE) && mods == 0) {
            PostMessageW(hwnd_, kMsgHookRecord, kRecordClear, 0);
        } else {
            PostMessageW(hwnd_, kMsgHookRecord, kRecordKey, MAKELPARAM(vk, mods));
        }
        hookPhase_ = HookPhase::Draining;
        swallowedKeys_.set(vk);
        return true;
    }
    return false;
}

void ConfigPanel::InstallOutsideDismissHook() {
    if (outsideDismissHook_ != nullptr || !hwnd_) {
        return;
    }
    if (g_outsideDismissOwner != nullptr && g_outsideDismissOwner != this) {
        return;
    }
    g_outsideDismissOwner = this;
    const HINSTANCE module = hInstance_ ? hInstance_ : GetModuleHandleW(nullptr);
    outsideDismissHook_ = SetWindowsHookExW(WH_MOUSE_LL, &ConfigPanel::OutsideDismissHookProc, module, 0);
    if (!outsideDismissHook_) {
        g_outsideDismissOwner = nullptr;
        DebugLogHr(L"ConfigPanel: SetWindowsHookExW(outside dismiss)", HRESULT_FROM_WIN32(GetLastError()));
    }
}

void ConfigPanel::RemoveOutsideDismissHook() {
    if (outsideDismissHook_ != nullptr) {
        UnhookWindowsHookEx(outsideDismissHook_);
        outsideDismissHook_ = nullptr;
    }
    if (g_outsideDismissOwner == this) {
        g_outsideDismissOwner = nullptr;
    }
}

LRESULT CALLBACK ConfigPanel::OutsideDismissHookProc(int code, WPARAM wParam, LPARAM lParam) {
    ConfigPanel* self = g_outsideDismissOwner;
    if (code == HC_ACTION && self && self->visible_ && !self->dismissing_ &&
        self->hookPhase_ == HookPhase::Idle && self->hwnd_ && lParam != 0 &&
        (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN)) {
        const auto* info = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
        const bool injected = (info->flags & (LLMHF_INJECTED | LLMHF_LOWER_IL_INJECTED)) != 0;
        if (!injected && !self->ContainsScreenPoint(info->pt)) {
            PostMessageW(self->hwnd_, kMsgOutsideDismiss, 0, 0);
        }
    }
    // Always pass through: clicking outside never consumes the user's click.
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

bool ConfigPanel::OnMouseHook(WPARAM msg, const MSLLHOOKSTRUCT& info) {
    if (!hwnd_) {
        return false;
    }
    switch (msg) {
    case WM_XBUTTONUP:
    case WM_MBUTTONUP:
    case WM_RBUTTONUP: {
        UINT bit = kMouseUpRight;
        if (msg == WM_MBUTTONUP) {
            bit = kMouseUpMiddle;
        } else if (msg == WM_XBUTTONUP) {
            bit = HIWORD(info.mouseData) == XBUTTON1 ? kMouseUpX1 : kMouseUpX2;
        }
        if ((swallowedMouseUps_ & bit) != 0) {
            swallowedMouseUps_ &= ~bit;
            PostIfDrained();
            return true;
        }
        return false;
    }
    case WM_XBUTTONDOWN:
    case WM_MBUTTONDOWN:
    case WM_RBUTTONDOWN: {
        if (hookPhase_ == HookPhase::Recording) {
            MouseBindButton button = MouseBindButton::Right;
            UINT bit = kMouseUpRight;
            if (msg == WM_MBUTTONDOWN) {
                button = MouseBindButton::Middle;
                bit = kMouseUpMiddle;
            } else if (msg == WM_XBUTTONDOWN) {
                const bool x1 = HIWORD(info.mouseData) == XBUTTON1;
                button = x1 ? MouseBindButton::XButton1 : MouseBindButton::XButton2;
                bit = x1 ? kMouseUpX1 : kMouseUpX2;
            }
            const UINT mods = (KeyDown(VK_CONTROL) ? MOD_CONTROL : 0u) | (KeyDown(VK_MENU) ? MOD_ALT : 0u) |
                              (KeyDown(VK_SHIFT) ? MOD_SHIFT : 0u);
            PostMessageW(hwnd_, kMsgHookRecord, kRecordMouse, MAKELPARAM(static_cast<UINT>(button), mods));
            hookPhase_ = HookPhase::Draining;
            swallowedMouseUps_ |= bit;
            return true;
        }
        if (msg == WM_RBUTTONDOWN && hookPhase_ == HookPhase::Editing && !ContainsScreenPoint(info.pt)) {
            PostMessageW(hwnd_, kMsgHookOutside, 0, 0);
        }
        return false;
    }
    case WM_LBUTTONDOWN:
        // Clicks inside the shell arrive through WndProc; anywhere else ends the interaction.
        if ((hookPhase_ == HookPhase::Editing || hookPhase_ == HookPhase::Recording) &&
            !ContainsScreenPoint(info.pt)) {
            PostMessageW(hwnd_, kMsgHookOutside, 0, 0);
        }
        return false;
    default:
        return false;
    }
}

LRESULT CALLBACK ConfigPanel::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    ConfigPanel* self = nullptr;
    if (msg == WM_NCCREATE) {
        const auto* createStruct = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<ConfigPanel*>(createStruct->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        if (self) {
            self->hwnd_ = hwnd;
        }
    } else {
        self = reinterpret_cast<ConfigPanel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }

    if (msg == WM_NCDESTROY) {
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        if (self && self->hwnd_ == hwnd) {
            self->hwnd_ = nullptr;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (self && self->hwnd_ == hwnd) {
        return self->HandleMessage(msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT ConfigPanel::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case CursorManager::kWmTabletQuerySystemGestureStatus:
        return CursorManager::kTabletDisableGestures;

    case WM_POINTERACTIVATE:
        return PA_NOACTIVATE;

    case WM_MOUSEACTIVATE:
        // Never take activation: no focus steal, no fullscreen-game minimize,
        // no VRR / FreeSync disruption.
        return MA_NOACTIVATE;

    case WM_NCHITTEST: {
        if (!visible_ || dismissing_) {
            return HTTRANSPARENT;
        }
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(hwnd_, &pt);
        return IsPointInPanel(pt) ? HTCLIENT : HTTRANSPARENT;
    }

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            if (!visible_ || dismissing_) {
                return FALSE;
            }
            if (CursorManager::IsPenOrTouchMouseMessage()) {
                SetCursor(CursorManager::Arrow());
                return TRUE;
            }
            int c = pressed_;
            if (c < 0) {
                POINT pt{};
                if (GetCursorPos(&pt) && ScreenToClient(hwnd_, &pt)) {
                    c = HitTest(pt);
                }
            }
            SetCursor(CursorFor(c));
            return TRUE;
        }
        break;

    case WM_MOUSEMOVE: {
        if (!trackingMouse_) {
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd_;
            if (TrackMouseEvent(&tme)) {
                trackingMouse_ = true;
            }
        }
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (drag_ == DragKind::Window) {
            POINT cursor{};
            if (GetCursorPos(&cursor)) {
                const int nx = dragWindowStart_.x + (cursor.x - dragCursorStart_.x);
                const int ny = dragWindowStart_.y + (cursor.y - dragCursorStart_.y);
                SetWindowPos(hwnd_, nullptr, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                windowX_ = nx - monitor_.bounds.left;
                windowY_ = ny - monitor_.bounds.top;
                // A statically baked frozen backdrop no longer lines up once
                // the window moves; drop cleanly to dense smoked glass.
                if (backdropBitmap_) {
                    backdropBitmap_.Reset();
                    Render();
                }
            }
            return 0;
        }
        if (drag_ == DragKind::Control) {
            UpdateControlDrag(pt);
            return 0;
        }
        const int hit = HitTest(pt);
        if (hit != hovered_) {
            SetHover(hit);
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        if (!visible_ || dismissing_ || drag_ != DragKind::None) {
            return 0;
        }
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) }; // screen coordinates
        ScreenToClient(hwnd_, &pt);
        const bool shift = (GET_KEYSTATE_WPARAM(wParam) & MK_SHIFT) != 0;
        HandleWheel(HitTest(pt), GET_WHEEL_DELTA_WPARAM(wParam), shift);
        return 0;
    }

    case kMsgHookEdit:
        if (editField_ < 0) {
            return 0;
        }
        switch (wParam) {
        case kEditChar: EditInsertText(std::wstring(1, static_cast<wchar_t>(lParam))); break;
        case kEditBackspace:
            if (editSelectAll_) {
                editBuffer_.clear();
                editSelectAll_ = false;
            } else if (!editBuffer_.empty()) {
                editBuffer_.pop_back();
            }
            break;
        case kEditDelete:
            if (editSelectAll_) {
                editBuffer_.clear();
                editSelectAll_ = false;
            }
            break;
        case kEditCommit: EndEdit(true); return 0;
        case kEditCancel: EndEdit(false); return 0;
        case kEditPaste: EditPaste(); break;
        case kEditSelectAll: editSelectAll_ = !editBuffer_.empty(); break;
        case kEditDeselect: editSelectAll_ = false; break;
        default: return 0;
        }
        if (visible_ && surface_) {
            Render();
        }
        return 0;

    case kMsgHookRecord:
        if (recordingSlot_ >= 0) {
            OnRecordedInput(wParam, lParam);
        }
        return 0;

    case kMsgHookOutside:
        EndEdit(true);
        EndRecording();
        if (dismissOnOutsideClick_ && visible_ && !dismissing_) {
            const auto onClosed = callbacks_.onClosed;
            Dismiss();
            if (onClosed) {
                onClosed();
            }
        }
        return 0;

    case kMsgOutsideDismiss:
        if (visible_ && !dismissing_) {
            const auto onClosed = callbacks_.onClosed;
            Dismiss();
            if (onClosed) {
                onClosed();
            }
        }
        return 0;

    case kMsgHookDrained:
        if (hookPhase_ == HookPhase::Draining && editField_ < 0 && recordingSlot_ < 0) {
            RemoveInputHooks();
        }
        return 0;

    case WM_MOUSELEAVE:
        trackingMouse_ = false;
        if (pressed_ < 0 && drag_ == DragKind::None) {
            SetHover(-1);
        }
        return 0;

    case WM_LBUTTONDOWN: {
        if (!visible_ || dismissing_) {
            return 0;
        }
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        const int hit = HitTest(pt);
        // Clicking anything else commits the typed value / cancels the recorder.
        if (recordingSlot_ >= 0 && hit != kCtlHotkeyBind0 + recordingSlot_) {
            EndRecording();
        }
        if (editField_ >= 0) {
            if (hit == editField_) {
                if (editSelectAll_) {
                    editSelectAll_ = false; // second click drops the selection, caret at the end
                    Render();
                }
                return 0;
            }
            EndEdit(true);
        }
        if (hit < 0 || !visible_ || dismissing_) {
            return 0;
        }
        if (recordingSlot_ >= 0) {
            return 0; // click on the pill that is already listening
        }
        if (hit == kCtlHeader) {
            RECT wr{};
            if (GetCursorPos(&dragCursorStart_) && GetWindowRect(hwnd_, &wr)) {
                drag_ = DragKind::Window;
                pressed_ = hit;
                dragWindowStart_ = POINT{ wr.left, wr.top };
                SetCapture(hwnd_);
            }
            return 0;
        }
        if (IsDragControl(hit)) {
            BeginControlDrag(hit, pt);
            return 0;
        }
        SetCapture(hwnd_);
        pressed_ = hit;
        hovered_ = hit;
        Render();
        return 0;
    }

    case WM_LBUTTONUP: {
        if (drag_ != DragKind::None) {
            EndDrag(true);
            return 0;
        }
        const int pressed = pressed_;
        const POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        const int hit = HitTest(pt);

        // Clear pressed before releasing capture so WM_CAPTURECHANGED is a no-op.
        pressed_ = -1;
        if (GetCapture() == hwnd_) {
            ReleaseCapture();
        }
        const bool changed = pressed >= 0 || hit != hovered_;
        hovered_ = hit;
        if (changed && visible_ && surface_) {
            Render();
        }
        if (pressed >= 0 && pressed == hit && !dismissing_) {
            ActivateControl(pressed);
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        if (drag_ != DragKind::None) {
            EndDrag(true);
        } else if (pressed_ >= 0) {
            pressed_ = -1;
            if (visible_ && surface_) {
                Render();
            }
        }
        return 0;

    case WM_TIMER:
        if (wParam == kExitTimerId) {
            KillTimer(hwnd_, kExitTimerId);
            FinishDismiss();
            return 0;
        }
        if (wParam == kDrainTimerId) {
            // A swallowed key / button is still held: stop waiting, unhook now.
            KillTimer(hwnd_, kDrainTimerId);
            if (editField_ < 0 && recordingSlot_ < 0) {
                RemoveInputHooks();
            }
            return 0;
        }
        break;

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
        // Content comes exclusively from explicit presents.
        ValidateRect(hwnd_, nullptr);
        return 0;

    case WM_DPICHANGED:
        // Sized in physical pixels by Show(); ignore the suggested rect.
        return 0;

    case WM_CLOSE:
        // Reused across activations; only Shutdown() destroys the window.
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd_, msg, wParam, lParam);
}

} // namespace wind
