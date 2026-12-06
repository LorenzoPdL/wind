#include "core/AppConfig.h"

#include "core/ComUtil.h"

#include <shlobj.h>

#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>

namespace wind {

namespace {

std::string_view Trim(std::string_view s) noexcept {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
        s.remove_prefix(1);
    }
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
        s.remove_suffix(1);
    }
    return s;
}

bool ParseBool(std::string_view v, bool& out) noexcept {
    if (v == "1" || v == "true" || v == "TRUE" || v == "yes") {
        out = true;
        return true;
    }
    if (v == "0" || v == "false" || v == "FALSE" || v == "no") {
        out = false;
        return true;
    }
    return false;
}

bool ParseFloat(std::string_view v, float& out) noexcept {
    std::string copy(v);
    char* end = nullptr;
    const float parsed = std::strtof(copy.c_str(), &end);
    if (end == copy.c_str() || !std::isfinite(parsed)) {
        return false;
    }
    out = parsed;
    return true;
}

bool ParseHexColor(std::string_view v, D2D1_COLOR_F& out) noexcept {
    if (!v.empty() && v.front() == '#') {
        v.remove_prefix(1);
    }
    if (v.size() != 6) {
        return false;
    }
    unsigned int rgb = 0;
    const auto res = std::from_chars(v.data(), v.data() + v.size(), rgb, 16);
    if (res.ec != std::errc{} || res.ptr != v.data() + v.size()) {
        return false;
    }
    const unsigned int r = (rgb >> 16) & 0xFFu;
    const unsigned int g = (rgb >> 8) & 0xFFu;
    const unsigned int b = rgb & 0xFFu;
    out = D2D1::ColorF(static_cast<float>(r) / 255.0f,
                       static_cast<float>(g) / 255.0f,
                       static_cast<float>(b) / 255.0f,
                       1.0f);
    return true;
}

std::string FormatHexColor(const D2D1_COLOR_F& c) {
    const auto byte = [](float v) -> unsigned int {
        return static_cast<unsigned int>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
    };
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", byte(c.r), byte(c.g), byte(c.b));
    return std::string(buf);
}

std::string FormatFloat(float v) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "%.4f", static_cast<double>(v));
    return std::string(buf);
}

std::string SerializeBinding(const InputBinding& b) {
    if (b.IsEmpty()) {
        return "none";
    }
    std::string out = (b.kind == BindingKind::MouseButton) ? "mouse:" : "key:";
    if ((b.modifiers & MOD_CONTROL) != 0) {
        out += "ctrl+";
    }
    if ((b.modifiers & MOD_ALT) != 0) {
        out += "alt+";
    }
    if ((b.modifiers & MOD_SHIFT) != 0) {
        out += "shift+";
    }
    if (b.kind == BindingKind::MouseButton) {
        switch (static_cast<MouseBindButton>(b.code)) {
        case MouseBindButton::XButton1:
            out += "xbutton1";
            break;
        case MouseBindButton::XButton2:
            out += "xbutton2";
            break;
        case MouseBindButton::Middle:
            out += "middle";
            break;
        case MouseBindButton::Right:
            out += "right";
            break;
        default:
            return "none";
        }
    } else {
        char buf[16]{};
        std::snprintf(buf, sizeof(buf), "0x%02X", b.code);
        out += buf;
    }
    return out;
}

bool ParseBinding(std::string_view v, InputBinding& out) noexcept {
    if (v == "none") {
        out = InputBinding::None();
        return true;
    }
    BindingKind kind = BindingKind::None;
    if (v.size() > 4 && v.substr(0, 4) == "key:") {
        kind = BindingKind::Key;
        v.remove_prefix(4);
    } else if (v.size() > 6 && v.substr(0, 6) == "mouse:") {
        kind = BindingKind::MouseButton;
        v.remove_prefix(6);
    } else {
        return false;
    }

    UINT mods = 0;
    while (true) {
        const size_t plus = v.find('+');
        if (plus == std::string_view::npos) {
            break;
        }
        const std::string_view tok = v.substr(0, plus);
        if (tok == "ctrl") {
            mods |= MOD_CONTROL;
        } else if (tok == "alt") {
            mods |= MOD_ALT;
        } else if (tok == "shift") {
            mods |= MOD_SHIFT;
        }
        v.remove_prefix(plus + 1);
    }

    if (kind == BindingKind::MouseButton) {
        MouseBindButton btn = MouseBindButton::None;
        if (v == "xbutton1") {
            btn = MouseBindButton::XButton1;
        } else if (v == "xbutton2") {
            btn = MouseBindButton::XButton2;
        } else if (v == "middle") {
            btn = MouseBindButton::Middle;
        } else if (v == "right") {
            btn = MouseBindButton::Right;
        } else {
            return false;
        }
        out = InputBinding::Mouse(btn, mods);
        return true;
    }

    if (v.size() > 2 && v[0] == '0' && (v[1] == 'x' || v[1] == 'X')) {
        v.remove_prefix(2);
    }
    unsigned int vk = 0;
    const auto res = std::from_chars(v.data(), v.data() + v.size(), vk, 16);
    if (res.ec != std::errc{} || res.ptr != v.data() + v.size() || vk == 0 || vk > 0xFE) {
        return false;
    }
    out = InputBinding::Key(vk, mods);
    return true;
}

bool EnsureParentDirectory(const std::wstring& filePath) {
    const size_t slash = filePath.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash == 0) {
        return true;
    }
    const std::wstring dir = filePath.substr(0, slash);
    const int res = SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return res == ERROR_SUCCESS || res == ERROR_ALREADY_EXISTS || res == ERROR_FILE_EXISTS;
}

std::wstring FormatVirtualKeyName(UINT vk) {
    if (vk == VK_OEM_3) {
        return L"`";
    }
    if (vk >= '0' && vk <= '9') {
        return std::wstring(1, static_cast<wchar_t>(vk));
    }
    if (vk >= 'A' && vk <= 'Z') {
        return std::wstring(1, static_cast<wchar_t>(vk));
    }
    if (vk >= VK_F1 && vk <= VK_F24) {
        return L"F" + std::to_wstring(vk - VK_F1 + 1);
    }
    switch (vk) {
    case VK_SPACE: return L"Space";
    case VK_TAB: return L"Tab";
    case VK_RETURN: return L"Enter";
    case VK_BACK: return L"Backspace";
    case VK_DELETE: return L"Delete";
    case VK_INSERT: return L"Insert";
    case VK_HOME: return L"Home";
    case VK_END: return L"End";
    case VK_PRIOR: return L"PgUp";
    case VK_NEXT: return L"PgDn";
    case VK_UP: return L"Up";
    case VK_DOWN: return L"Down";
    case VK_LEFT: return L"Left";
    case VK_RIGHT: return L"Right";
    case VK_CAPITAL: return L"CapsLock";
    case VK_PAUSE: return L"Pause";
    case VK_SNAPSHOT: return L"PrtSc";
    case VK_OEM_MINUS: return L"-";
    case VK_OEM_PLUS: return L"=";
    case VK_OEM_4: return L"[";
    case VK_OEM_6: return L"]";
    case VK_OEM_5: return L"\\";
    case VK_OEM_1: return L";";
    case VK_OEM_7: return L"'";
    case VK_OEM_COMMA: return L",";
    case VK_OEM_PERIOD: return L".";
    case VK_OEM_2: return L"/";
    default: break;
    }

    const UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    if (scan != 0) {
        wchar_t name[64]{};
        const LONG lParam = static_cast<LONG>(scan << 16);
        if (GetKeyNameTextW(lParam, name, 64) > 0) {
            return std::wstring(name);
        }
    }
    wchar_t hex[16]{};
    swprintf_s(hex, L"Key 0x%02X", vk);
    return std::wstring(hex);
}

} // namespace

std::wstring FormatInputBinding(const InputBinding& binding) {
    if (binding.IsEmpty()) {
        return L"Unbound";
    }
    std::wstring out;
    if ((binding.modifiers & MOD_CONTROL) != 0) {
        out += L"Ctrl + ";
    }
    if ((binding.modifiers & MOD_ALT) != 0) {
        out += L"Alt + ";
    }
    if ((binding.modifiers & MOD_SHIFT) != 0) {
        out += L"Shift + ";
    }

    if (binding.kind == BindingKind::MouseButton) {
        switch (static_cast<MouseBindButton>(binding.code)) {
        case MouseBindButton::XButton1:
            out += L"Mouse 4";
            break;
        case MouseBindButton::XButton2:
            out += L"Mouse 5";
            break;
        case MouseBindButton::Middle:
            out += L"Middle Click";
            break;
        case MouseBindButton::Right:
            out += L"Right Click";
            break;
        default:
            return L"Unbound";
        }
    } else {
        out += FormatVirtualKeyName(binding.code);
    }
    return out;
}

std::wstring FormatActionBinding(const ActionBinding& binding) {
    const bool hasFirst = !binding.primary.IsEmpty();
    const bool hasSecond = !binding.secondary.IsEmpty();
    if (hasFirst && hasSecond) {
        return FormatInputBinding(binding.primary) + L" / " + FormatInputBinding(binding.secondary);
    }
    if (hasFirst) {
        return FormatInputBinding(binding.primary);
    }
    if (hasSecond) {
        return FormatInputBinding(binding.secondary);
    }
    return L"Unbound";
}

std::wstring GetDefaultConfigPath() {
    PWSTR appData = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, KF_FLAG_CREATE, nullptr, &appData)) ||
        appData == nullptr) {
        return {};
    }
    std::wstring path(appData);
    CoTaskMemFree(appData);
    path += L"\\WindFreezeDraw\\config.ini";
    return path;
}

bool LoadConfig(AppConfig& outConfig, const std::wstring& path) {
    const std::wstring resolved = path.empty() ? GetDefaultConfigPath() : path;
    if (resolved.empty()) {
        return false;
    }

    std::ifstream file(resolved, std::ios::in | std::ios::binary);
    if (!file.is_open()) {
        return false;
    }

    AppConfig cfg = AppConfig::Default();
    std::string line;
    while (std::getline(file, line)) {
        const std::string_view trimmed = Trim(line);
        if (trimmed.empty() || trimmed.front() == '#' || trimmed.front() == ';' || trimmed.front() == '[') {
            continue;
        }
        const size_t eq = trimmed.find('=');
        if (eq == std::string_view::npos) {
            continue;
        }
        const std::string_view key = Trim(trimmed.substr(0, eq));
        const std::string_view val = Trim(trimmed.substr(eq + 1));

        if (key == "smoothing_enabled") {
            ParseBool(val, cfg.smoothingEnabled);
        } else if (key == "smoothing_strength") {
            ParseFloat(val, cfg.smoothingStrength);
        } else if (key == "stylus_smoothing_enabled") {
            ParseBool(val, cfg.stylusSmoothingEnabled);
        } else if (key == "stylus_smoothing_strength") {
            ParseFloat(val, cfg.stylusSmoothingStrength);
        } else if (key == "drawing_sensitivity") {
            ParseFloat(val, cfg.drawingSensitivity);
        } else if (key == "sensitivity_always_while_frozen") {
            ParseBool(val, cfg.sensitivityAlwaysWhileFrozen);
        } else if (key == "eraser_whole_stroke") {
            ParseBool(val, cfg.eraserWholeStroke);
        } else if (key == "highlighter_opacity") {
            ParseFloat(val, cfg.highlighterOpacity);
        } else if (key == "pen_size_0") {
            ParseFloat(val, cfg.penSizesDip[0]);
        } else if (key == "pen_size_1") {
            ParseFloat(val, cfg.penSizesDip[1]);
        } else if (key == "pen_size_2") {
            ParseFloat(val, cfg.penSizesDip[2]);
        } else if (key == "highlighter_size_0") {
            ParseFloat(val, cfg.highlighterSizesDip[0]);
        } else if (key == "highlighter_size_1") {
            ParseFloat(val, cfg.highlighterSizesDip[1]);
        } else if (key == "highlighter_size_2") {
            ParseFloat(val, cfg.highlighterSizesDip[2]);
        } else if (key == "eraser_size_0") {
            ParseFloat(val, cfg.eraserSizesDip[0]);
        } else if (key == "eraser_size_1") {
            ParseFloat(val, cfg.eraserSizesDip[1]);
        } else if (key == "eraser_size_2") {
            ParseFloat(val, cfg.eraserSizesDip[2]);
        } else if (key == "shape_filled") {
            ParseBool(val, cfg.shapeFilled);
        } else if (key == "shape_fill_alpha") {
            ParseFloat(val, cfg.shapeFillAlpha);
        } else if (key == "shape_dashed") {
            ParseBool(val, cfg.shapeDashed);
        } else if (key == "rect_corner_radius") {
            ParseFloat(val, cfg.rectCornerRadiusDip);
        } else if (key == "arrow_double_headed") {
            ParseBool(val, cfg.arrowDoubleHeaded);
        } else if (key == "shape_snap_enabled") {
            ParseBool(val, cfg.shapeSnapEnabled);
        } else if (key == "shape_snap_radius") {
            ParseFloat(val, cfg.shapeSnapRadiusDip);
        } else if (key == "hotkey_toggle_freeze") {
            ParseBinding(val, cfg.hotkeyToggleFreeze.primary);
        } else if (key == "hotkey_toggle_freeze_2") {
            ParseBinding(val, cfg.hotkeyToggleFreeze.secondary);
        } else if (key == "hotkey_radial_menu") {
            ParseBinding(val, cfg.hotkeyRadialMenu.primary);
        } else if (key == "hotkey_radial_menu_2") {
            ParseBinding(val, cfg.hotkeyRadialMenu.secondary);
        } else if (key == "hotkey_undo") {
            ParseBinding(val, cfg.hotkeyUndo.primary);
        } else if (key == "hotkey_undo_2") {
            ParseBinding(val, cfg.hotkeyUndo.secondary);
        } else if (key == "hotkey_redo") {
            ParseBinding(val, cfg.hotkeyRedo.primary);
        } else if (key == "hotkey_redo_2") {
            ParseBinding(val, cfg.hotkeyRedo.secondary);
        } else if (key == "hotkey_clear") {
            ParseBinding(val, cfg.hotkeyClear.primary);
        } else if (key == "hotkey_clear_2") {
            ParseBinding(val, cfg.hotkeyClear.secondary);
        } else if (key == "hotkey_toggle_eraser") {
            ParseBinding(val, cfg.hotkeyToggleEraser.primary);
        } else if (key == "hotkey_toggle_eraser_2") {
            ParseBinding(val, cfg.hotkeyToggleEraser.secondary);
        } else if (key == "hotkey_toggle_config") {
            ParseBinding(val, cfg.hotkeyToggleConfig.primary);
        } else if (key == "hotkey_toggle_config_2") {
            ParseBinding(val, cfg.hotkeyToggleConfig.secondary);
        } else if (key == "show_bottom_glow") {
            ParseBool(val, cfg.showBottomGlow);
        } else if (key == "bottom_glow_intensity") {
            ParseFloat(val, cfg.bottomGlowIntensity);
        } else if (key == "remember_canvas_state") {
            ParseBool(val, cfg.rememberCanvasState);
        } else if (key == "pen_pressure_enabled") {
            ParseBool(val, cfg.penPressureEnabled);
        } else if (key == "show_ui_in_capture") {
            ParseBool(val, cfg.showUiInCapture);
        } else if (key.size() == 9 && key.substr(0, 8) == "palette_") {
            const char digit = key[8];
            if (digit >= '0' && digit < static_cast<char>('0' + kColorPaletteCount)) {
                ParseHexColor(val, cfg.palette[static_cast<size_t>(digit - '0')]);
            }
        }
    }

    cfg.Sanitize();
    outConfig = cfg;
    return true;
}

bool SaveConfig(const AppConfig& config, const std::wstring& path) {
    const std::wstring resolved = path.empty() ? GetDefaultConfigPath() : path;
    if (resolved.empty()) {
        return false;
    }
    if (!EnsureParentDirectory(resolved)) {
        DebugLog(L"AppConfig: failed to create config directory.");
        return false;
    }

    AppConfig clean = config;
    clean.Sanitize();

    std::ostringstream out;
    out << "# Wind Freeze Draw Configuration\n";
    out << "smoothing_enabled=" << (clean.smoothingEnabled ? "1" : "0") << "\n";
    out << "smoothing_strength=" << FormatFloat(clean.smoothingStrength) << "\n";
    out << "stylus_smoothing_enabled=" << (clean.stylusSmoothingEnabled ? "1" : "0") << "\n";
    out << "stylus_smoothing_strength=" << FormatFloat(clean.stylusSmoothingStrength) << "\n";
    out << "drawing_sensitivity=" << FormatFloat(clean.drawingSensitivity) << "\n";
    out << "sensitivity_always_while_frozen=" << (clean.sensitivityAlwaysWhileFrozen ? "1" : "0") << "\n";
    out << "eraser_whole_stroke=" << (clean.eraserWholeStroke ? "1" : "0") << "\n";
    out << "highlighter_opacity=" << FormatFloat(clean.highlighterOpacity) << "\n";
    for (size_t i = 0; i < 3; ++i) {
        out << "pen_size_" << i << "=" << FormatFloat(clean.penSizesDip[i]) << "\n";
    }
    for (size_t i = 0; i < 3; ++i) {
        out << "highlighter_size_" << i << "=" << FormatFloat(clean.highlighterSizesDip[i]) << "\n";
    }
    for (size_t i = 0; i < 3; ++i) {
        out << "eraser_size_" << i << "=" << FormatFloat(clean.eraserSizesDip[i]) << "\n";
    }
    out << "shape_filled=" << (clean.shapeFilled ? "1" : "0") << "\n";
    out << "shape_fill_alpha=" << FormatFloat(clean.shapeFillAlpha) << "\n";
    out << "shape_dashed=" << (clean.shapeDashed ? "1" : "0") << "\n";
    out << "rect_corner_radius=" << FormatFloat(clean.rectCornerRadiusDip) << "\n";
    out << "arrow_double_headed=" << (clean.arrowDoubleHeaded ? "1" : "0") << "\n";
    out << "shape_snap_enabled=" << (clean.shapeSnapEnabled ? "1" : "0") << "\n";
    out << "shape_snap_radius=" << FormatFloat(clean.shapeSnapRadiusDip) << "\n";
    out << "hotkey_toggle_freeze=" << SerializeBinding(clean.hotkeyToggleFreeze.primary) << "\n";
    out << "hotkey_toggle_freeze_2=" << SerializeBinding(clean.hotkeyToggleFreeze.secondary) << "\n";
    out << "hotkey_radial_menu=" << SerializeBinding(clean.hotkeyRadialMenu.primary) << "\n";
    out << "hotkey_radial_menu_2=" << SerializeBinding(clean.hotkeyRadialMenu.secondary) << "\n";
    out << "hotkey_undo=" << SerializeBinding(clean.hotkeyUndo.primary) << "\n";
    out << "hotkey_undo_2=" << SerializeBinding(clean.hotkeyUndo.secondary) << "\n";
    out << "hotkey_redo=" << SerializeBinding(clean.hotkeyRedo.primary) << "\n";
    out << "hotkey_redo_2=" << SerializeBinding(clean.hotkeyRedo.secondary) << "\n";
    out << "hotkey_clear=" << SerializeBinding(clean.hotkeyClear.primary) << "\n";
    out << "hotkey_clear_2=" << SerializeBinding(clean.hotkeyClear.secondary) << "\n";
    out << "hotkey_toggle_eraser=" << SerializeBinding(clean.hotkeyToggleEraser.primary) << "\n";
    out << "hotkey_toggle_eraser_2=" << SerializeBinding(clean.hotkeyToggleEraser.secondary) << "\n";
    out << "hotkey_toggle_config=" << SerializeBinding(clean.hotkeyToggleConfig.primary) << "\n";
    out << "hotkey_toggle_config_2=" << SerializeBinding(clean.hotkeyToggleConfig.secondary) << "\n";
    for (size_t i = 0; i < kColorPaletteCount; ++i) {
        out << "palette_" << i << "=" << FormatHexColor(clean.palette[i]) << "\n";
    }
    out << "show_bottom_glow=" << (clean.showBottomGlow ? "1" : "0") << "\n";
    out << "bottom_glow_intensity=" << FormatFloat(clean.bottomGlowIntensity) << "\n";
    out << "remember_canvas_state=" << (clean.rememberCanvasState ? "1" : "0") << "\n";
    out << "pen_pressure_enabled=" << (clean.penPressureEnabled ? "1" : "0") << "\n";
    out << "show_ui_in_capture=" << (clean.showUiInCapture ? "1" : "0") << "\n";

    const std::wstring tempPath = resolved + L".tmp";
    {
        std::ofstream file(tempPath, std::ios::out | std::ios::binary | std::ios::trunc);
        if (!file.is_open()) {
            DebugLog(L"AppConfig: failed to open temp config file for writing.");
            return false;
        }
        const std::string data = out.str();
        file.write(data.data(), static_cast<std::streamsize>(data.size()));
        if (!file.good()) {
            DebugLog(L"AppConfig: failed writing temp config file.");
            return false;
        }
    }

    if (!MoveFileExW(tempPath.c_str(), resolved.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tempPath.c_str());
        DebugLogHr(L"AppConfig: MoveFileExW", HRESULT_FROM_WIN32(GetLastError()));
        return false;
    }
    return true;
}

} // namespace wind
