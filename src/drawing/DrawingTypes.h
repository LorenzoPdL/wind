#pragma once

#include <d2d1.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <vector>

namespace wind {

enum class ToolType {
    Pen = 0,
    Highlighter,
    Line,
    Arrow,
    Rectangle,
    Ellipse,
    Eraser,
    Lasso
};

inline constexpr size_t kToolTypeCount = 8;

enum class BrushSize {
    Small = 0,
    Medium,
    Large
};

inline constexpr size_t kColorPaletteCount = 6;

// Default Apple macOS Dark Vibrancy system palette (Red, Cyan, Yellow, Green, White, Orange).
inline constexpr std::array<D2D1_COLOR_F, kColorPaletteCount> kColorPalette = { {
    { 1.000f, 0.271f, 0.227f, 1.0f }, // 0: System Red    (#FF453A)
    { 0.392f, 0.824f, 1.000f, 1.0f }, // 1: System Cyan   (#64D2FF)
    { 1.000f, 0.839f, 0.039f, 1.0f }, // 2: System Yellow (#FFD60A)
    { 0.188f, 0.820f, 0.345f, 1.0f }, // 3: System Green  (#30D158)
    { 0.961f, 0.961f, 0.969f, 1.0f }, // 4: Apple White   (#F5F5F7)
    { 1.000f, 0.624f, 0.039f, 1.0f }, // 5: System Orange (#FF9F0A)
} };

inline constexpr float kHighlighterAlpha = 0.35f;

struct ToolState {
    ToolType tool = ToolType::Pen;
    int colorIndex = 0; // index into active palette
    BrushSize size = BrushSize::Medium;
    bool canUndo = false;
    bool canRedo = false;
    bool canClear = false;
    bool configOpen = false;
    size_t selectedCount = 0; // strokes held by the Lasso selection
    bool hasClipboard = false;  // the internal stroke clipboard has something to paste
};

struct Stroke {
    ToolType tool = ToolType::Pen;
    D2D1_COLOR_F color{ 1.000f, 0.271f, 0.227f, 1.0f };
    float width = 6.0f;       // physical pixels
    bool smoothed = true;     // quadratic Bezier vs raw polyline (freehand)
    bool filled = false;      // translucent shape fill (Rectangle / Ellipse)
    float fillAlpha = 0.22f;  // alpha for shape fill
    bool dashed = false;      // dashed stroke (Line / Arrow / Rectangle / Ellipse)
    float cornerRadius = 0.0f;// physical pixels for rounded Rectangle
    bool doubleArrow = false; // arrowheads on both ends (Arrow)
    std::vector<D2D1_POINT_2F> points;
    std::vector<float> pressures; // optional normalized 0..1 per-point Windows Ink pressure (empty = uniform width)
    // Padded physical-pixel bounds of everything this stroke renders. Cached by
    // StrokeEngine when the stroke is committed (empty = not computed yet), so
    // eraser hit tests and localized replays never rescan every point.
    D2D1_RECT_F bounds{};
};

inline D2D1_COLOR_F GetColorForTool(ToolType tool,
                                    int colorIndex,
                                    const std::array<D2D1_COLOR_F, kColorPaletteCount>& palette = kColorPalette,
                                    float highlighterAlpha = kHighlighterAlpha) noexcept {
    const int idx = std::clamp(colorIndex, 0, static_cast<int>(kColorPaletteCount) - 1);
    D2D1_COLOR_F c = palette[static_cast<size_t>(idx)];
    if (tool == ToolType::Highlighter) {
        c.a = std::clamp(highlighterAlpha, 0.10f, 0.85f);
    } else if (tool == ToolType::Eraser || tool == ToolType::Lasso) {
        c = D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f); // removes or selects ink, never deposits it
    } else {
        c.a = 1.0f;
    }
    return c;
}

inline float GetStrokeWidthPx(ToolType tool,
                              BrushSize size,
                              float dpiScale,
                              const std::array<float, 3>& penDips = { 3.0f, 6.0f, 11.0f },
                              const std::array<float, 3>& highlighterDips = { 16.0f, 26.0f, 40.0f },
                              const std::array<float, 3>& eraserDips = { 18.0f, 32.0f, 52.0f }) noexcept {
    const float scale = (dpiScale > 0.25f) ? dpiScale : 1.0f;
    const int s = std::clamp(static_cast<int>(size), 0, 2);

    switch (tool) {
    case ToolType::Highlighter:
        return highlighterDips[static_cast<size_t>(s)] * scale;
    case ToolType::Eraser:
        return eraserDips[static_cast<size_t>(s)] * scale;
    case ToolType::Lasso:
        return 0.0f; // selects existing strokes; has no brush footprint
    case ToolType::Pen:
    case ToolType::Line:
    case ToolType::Arrow:
    case ToolType::Rectangle:
    case ToolType::Ellipse:
    default:
        return penDips[static_cast<size_t>(s)] * scale;
    }
}

} // namespace wind
